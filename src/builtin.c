/* builtin.c - commands that run inside the shell itself. */
#include "shell.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include "tab.h"

#define BI(name) static int name(Shell *sh, int argc, char **argv)
#define UNUSED (void)sh, (void)argc, (void)argv

static int put(Shell *sh, const Buf *b, const char *who)
{
    if (sh_write(sh, STDOUT_FILENO, buf_str(b), b->len))
        return 0;
    sh_err(sh, "%s: write error: %s", who, strerror(errno));
    return 1;
}

BI(bi_true) { UNUSED; return 0; }
BI(bi_false) { UNUSED; return 1; }

BI(bi_echo)
{
    bool nl = true, esc = false, stop = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] && !argv[i][1 + strspn(argv[i] + 1, "neE")]; i++)
        for (const char *p = argv[i] + 1; *p; p++) {
            if (*p == 'n')
                nl = false;
            else
                esc = *p == 'e';
        }
    Buf b = {0};
    for (int first = i; i < argc && !stop; i++) {
        if (i > first)
            buf_addc(&b, ' ');
        if (esc)
            unescape(argv[i], &b, true, &stop);
        else
            buf_adds(&b, argv[i]);
    }
    if (nl && !stop)
        buf_addc(&b, '\n');
    int st = put(sh, &b, "echo");
    buf_free(&b);
    return st;
}

/* ---- directories ------------------------------------------------------ */

/* Join base and path and resolve "." and ".." textually, like `cd` in bash. */
static char *logical_path(const char *base, const char *path)
{
    Buf in = {0}, out = {0};
    if (*path != '/') {
        buf_adds(&in, base);
        buf_addc(&in, '/');
    }
    buf_adds(&in, path);
    for (const char *p = in.s; *p;) {
        while (*p == '/')
            p++;
        size_t n = strcspn(p, "/");
        if (n == 2 && p[0] == '.' && p[1] == '.') {
            while (out.len && out.s[--out.len] != '/') { }
            if (out.s)
                out.s[out.len] = '\0';
        } else if (n && !(n == 1 && *p == '.')) {
            buf_addc(&out, '/');
            buf_add(&out, p, n);
        }
        p += n;
    }
    if (!out.len)
        buf_addc(&out, '/');
    buf_free(&in);
    return buf_steal(&out);
}

BI(bi_cd)
{
    int i = 1;
    bool physical = false;
    while (i < argc && (strcmp(argv[i], "-P") == 0 || strcmp(argv[i], "-L") == 0))
        physical = argv[i++][1] == 'P';
    if (i < argc && strcmp(argv[i], "--") == 0)
        i++;
    if (argc - i > 1) {
        sh_err(sh, "cd: too many arguments");
        return 1;
    }
    const char *to = i < argc ? argv[i] : var_get(sh, "HOME");
    bool show = false;
    if (!to) {
        sh_err(sh, "cd: HOME not set");
        return 1;
    }
    if (strcmp(to, "-") == 0) {
        to = var_get(sh, "OLDPWD");
        show = true;
        if (!to) {
            sh_err(sh, "cd: OLDPWD not set");
            return 1;
        }
    }
    if (!*to)
        return 0;
    const char *pwd = var_get(sh, "PWD");
    char *old = pwd ? xstrdup(pwd) : getcwd(NULL, 0);
    char *target = NULL;
    if (!physical && old && *old == '/')
        target = logical_path(old, to);
    if (!target || chdir(target) != 0) {
        free(target);
        target = NULL;
        if (chdir(to) != 0) {
            sh_err(sh, "cd: %s: %s", to, strerror(errno));
            free(old);
            return 1;
        }
    }
    if (!target)
        target = getcwd(NULL, 0);
    var_set(sh, "OLDPWD", old ? old : "");
    var_set(sh, "PWD", target ? target : "");
    var_export(sh, "OLDPWD", true);
    var_export(sh, "PWD", true);
    if (show && target)
        sh_printf(sh, STDOUT_FILENO, "%s\n", target);
    free(old);
    free(target);
    return 0;
}

BI(bi_pwd)
{
    const char *pwd = var_get(sh, "PWD");
    struct stat a, b;
    if (!(argc > 1 && strcmp(argv[1], "-P") == 0) && pwd && *pwd == '/' && stat(pwd, &a) == 0 &&
        stat(".", &b) == 0 && a.st_ino == b.st_ino && a.st_dev == b.st_dev) {
        sh_printf(sh, STDOUT_FILENO, "%s\n", pwd);
        return 0;
    }
    char *cwd = getcwd(NULL, 0);
    if (!cwd) {
        sh_err(sh, "pwd: %s", strerror(errno));
        return 1;
    }
    sh_printf(sh, STDOUT_FILENO, "%s\n", cwd);
    free(cwd);
    return 0;
}

/* ---- control flow ----------------------------------------------------- */

static bool number(Shell *sh, const char *who, const char *s, long *out)
{
    char *end;
    errno = 0;
    *out = strtol(s, &end, 10);
    if (end != s && !*end && !errno)
        return true;
    sh_err(sh, "%s: %s: numeric argument required", who, s);
    return false;
}

BI(bi_exit)
{
    long n = sh->status;
    if (argc > 1 && !number(sh, "exit", argv[1], &n))
        n = 2;
    else if (argc > 2) {
        sh_err(sh, "exit: too many arguments");
        return 1;
    }
    if (sh->rt && jobs_stopped(sh) && !sh->rt->warned_jobs) {
        sh_printf(sh, STDERR_FILENO, "There are stopped jobs. Type exit again to end them.\n");
        sh->rt->warned_jobs = true;
        return 1;
    }
    sh->status = (int)(n & 0xFF);
    sh->exiting = true;
    return sh->status;
}

BI(bi_return)
{
    long n = sh->status;
    if (!sh->func_depth && !sh->source_depth) {
        sh_err(sh, "return: can only `return' from a function or sourced script");
        return 2;
    }
    if (argc > 1 && !number(sh, "return", argv[1], &n))
        n = 2;
    sh->status = (int)(n & 0xFF);
    sh->ret = true;
    return sh->status;
}

static int leave_loop(Shell *sh, int argc, char **argv, int *field)
{
    long n = 1;
    if (!sh->loop_depth) {
        sh_err(sh, "%s: only meaningful in a `for', `while', or `until' loop", argv[0]);
        return 0;
    }
    if (argc > 1 && !number(sh, argv[0], argv[1], &n))
        return 128;
    if (n < 1) {
        sh_err(sh, "%s: %ld: loop count out of range", argv[0], n);
        *field = 0;
        sh->brk = sh->loop_depth;
        return 1;
    }
    *field = n > sh->loop_depth ? sh->loop_depth : (int)n;
    return 0;
}

BI(bi_break) { return leave_loop(sh, argc, argv, &sh->brk); }
BI(bi_continue) { return leave_loop(sh, argc, argv, &sh->cont); }

BI(bi_eval)
{
    Buf b = {0};
    for (int i = 1; i < argc; i++) {
        if (i > 1)
            buf_addc(&b, ' ');
        buf_adds(&b, argv[i]);
    }
    int st = b.len ? sh_run_string(sh, b.s, "eval") : 0;
    buf_free(&b);
    return st;
}

BI(bi_source)
{
    if (argc < 2) {
        sh_err(sh, "%s: filename argument required", argv[0]);
        return 2;
    }
    if (sh->source_depth > 100) {
        sh_err(sh, "%s: %s: nested too deeply", argv[0], argv[1]);
        return 1;
    }
    /* extra arguments become $1.. for the duration of the file */
    char **args = sh->args;
    int nargs = sh->nargs;
    if (argc > 2) {
        sh->args = NULL;
        sh->nargs = 0;
        sh_set_args(sh, argv + 2, argc - 2);
    }
    char *path = xstrdup(argv[1]);
    if (!strchr(path, '/') && access(path, F_OK) != 0) {    /* then try $PATH */
        for (const char *p = var_get(sh, "PATH"); p && *p;) {
            size_t n = strcspn(p, ":");
            Buf b = {0};
            buf_add(&b, p, n);
            buf_printf(&b, "/%s", argv[1]);
            if (access(b.s, R_OK) == 0) {
                free(path);
                path = buf_steal(&b);
                break;
            }
            buf_free(&b);
            p = p[n] ? p + n + 1 : NULL;
        }
    }
    sh->source_depth++;
    int st = sh_run_file(sh, path, argv[1]);
    if (st == 127 && access(path, F_OK) != 0)
        st = 1;
    sh->source_depth--;
    if (sh->ret) {
        sh->ret = false;
        st = sh->status;
    }
    free(path);
    if (argc > 2) {
        sh_set_args(sh, NULL, 0);
        free(sh->args);
        sh->args = args;
        sh->nargs = nargs;
    }
    return st;
}

/* ---- variables -------------------------------------------------------- */

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static int list_vars(Shell *sh, const char *prefix, bool exported, bool readonly)
{
    StrVec v = {0};
    for (int i = 0; i < 64; i++)
        for (Var *x = sh->vars[i]; x; x = x->next) {
            if ((exported && !x->exported) || (readonly && !x->readonly) || (!x->value && !exported))
                continue;
            Buf b = {0};
            buf_printf(&b, "%s%s", prefix, x->name);
            if (x->value) {
                char *q = shell_quote(x->value);
                buf_printf(&b, "=%s", q);
                free(q);
            }
            buf_addc(&b, '\n');
            sv_push(&v, buf_steal(&b));
        }
    if (v.n)
        qsort(v.v, v.n, sizeof *v.v, cmp_str);
    Buf all = {0};
    for (size_t i = 0; i < v.n; i++)
        buf_adds(&all, v.v[i]);
    int st = put(sh, &all, "set");
    buf_free(&all);
    sv_free(&v);
    return st;
}

/* export, readonly and local differ only in what they do to each name. */
static int declare(Shell *sh, int argc, char **argv)
{
    char kind = argv[0][0];
    bool off = false;
    int i = 1, st = 0;
    if (kind == 'l' && !sh->func_depth) {
        sh_err(sh, "local: can only be used in a function");
        return 1;
    }
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (kind == 'e' && strcmp(argv[i], "-n") == 0) {
            off = true;
        } else if (strcmp(argv[i], "-p") != 0) {
            sh_err(sh, "%s: %s: invalid option", argv[0], argv[i]);
            return 2;
        }
    }
    if (i >= argc)
        return kind == 'l' ? 0 : list_vars(sh, kind == 'e' ? "export " : "readonly ", kind == 'e', kind == 'r');
    for (; i < argc; i++) {
        const char *eq = strchr(argv[i], '=');
        size_t n = eq ? (size_t)(eq - argv[i]) : strlen(argv[i]);
        bool append = eq && n && argv[i][n - 1] == '+';
        char *name = xstrndup(argv[i], n - append);
        if (!is_name(name, n - append)) {
            sh_err(sh, "%s: `%s': not a valid identifier", argv[0], argv[i]);
            st = 1;
            free(name);
            continue;
        }
        if (kind == 'l')
            var_make_local(sh, name);
        if (eq) {
            const char *old = append ? var_get(sh, name) : NULL;
            Buf b = {0};
            buf_adds(&b, old ? old : "");
            buf_adds(&b, eq + 1);
            if (!var_set(sh, name, b.s))
                st = 1;
            buf_free(&b);
        }
        if (kind == 'e')
            var_export(sh, name, !off);
        if (kind == 'r') {
            Var *v = var_find(sh, name);
            if (!v) {
                var_export(sh, name, false);
                v = var_find(sh, name);
            }
            v->readonly = true;
        }
        free(name);
    }
    return st;
}

BI(bi_unset)
{
    int i = 1, st = 0;
    char mode = 0;
    if (i < argc && (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "-f") == 0))
        mode = argv[i++][1];
    for (; i < argc; i++) {
        if (mode != 'f' && var_find(sh, argv[i])) {
            if (!var_unset(sh, argv[i]))
                st = 1;
        } else if (mode != 'v') {
            func_unset(sh, argv[i]);
        }
    }
    return st;
}

static bool *option(Shell *sh, const char *name)
{
    static const struct { const char *longname; char c; } map[] = {
        {"errexit", 'e'}, {"nounset", 'u'}, {"xtrace", 'x'}, {"noglob", 'f'}, {"pipefail", 'p'},
    };
    char c = name[1] ? 0 : *name;
    for (size_t i = 0; i < COUNT_OF(map); i++)
        if (strcmp(map[i].longname, name) == 0)
            c = map[i].c;
    switch (c) {
    case 'e': return &sh->opt_errexit;
    case 'u': return &sh->opt_nounset;
    case 'x': return &sh->opt_xtrace;
    case 'f': return &sh->opt_noglob;
    case 'p': return name[1] ? &sh->opt_pipefail : NULL;
    default: return NULL;
    }
}

BI(bi_set)
{
    if (argc == 1)
        return list_vars(sh, "", false, false);
    int i = 1;
    for (; i < argc && (argv[i][0] == '-' || argv[i][0] == '+') && argv[i][1]; i++) {
        bool on = argv[i][0] == '-';
        if (strcmp(argv[i], "--") == 0) {
            sh_set_args(sh, argv + i + 1, argc - i - 1);
            return 0;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            char one[2] = {*p, '\0'};
            const char *name = one;
            if (*p == 'o') {
                if (i + 1 >= argc) {
                    static const char *const all[] = {"errexit", "noglob", "nounset", "pipefail", "xtrace"};
                    for (size_t k = 0; k < COUNT_OF(all); k++)
                        sh_printf(sh, STDOUT_FILENO, "%-15s\t%s\n", all[k], *option(sh, all[k]) ? "on" : "off");
                    return 0;
                }
                name = argv[++i];
            }
            bool *o = option(sh, name);
            if (!o) {
                sh_err(sh, "set: %s: invalid option", name);
                return 2;
            }
            *o = on;
            if (name != one)
                break;
        }
    }
    if (i < argc)
        sh_set_args(sh, argv + i, argc - i);
    return 0;
}

BI(bi_shift)
{
    long n = 1;
    if (argc > 1 && !number(sh, "shift", argv[1], &n))
        return 1;
    if (n < 0 || n > sh->nargs)
        return 1;
    StrVec rest = {0};
    for (int i = (int)n; i < sh->nargs; i++)
        sv_push(&rest, xstrdup(sh->args[i]));
    sh_set_args(sh, rest.v, (int)rest.n);
    sv_free(&rest);
    return 0;
}

/* ---- read ------------------------------------------------------------- */

/* One line from fd 0, a byte at a time so nothing beyond it is consumed. */
static int read_line(Shell *sh, Buf *out, bool silent, char delim)
{
    if (sh->rt && sh->rt->term[STDIN_FILENO])
        return tab_read_line(sh, out, silent, delim);
    struct termios old;
    bool restore = silent && tcgetattr(STDIN_FILENO, &old) == 0;
    if (restore) {
        struct termios t = old;
        t.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(STDIN_FILENO, TCSADRAIN, &t);
    }
    int st = 1;
    for (;;) {
        char c;
        while (sh->rt) {                /* a tab waits with an ear to the GUI */
            struct pollfd p = {.fd = STDIN_FILENO, .events = POLLIN};
            if (poll(&p, 1, 0) != 0)
                break;
            tab_pump(sh, -1, &p, 1);
            if (sh_unwinding(sh))
                return 130;
        }
        ssize_t r = read(STDIN_FILENO, &c, 1);
        if (r < 0 && errno == EINTR && !sh_poll(sh))
            continue;
        if (r <= 0) {
            if (r < 0)
                sh_err(sh, "read: %s", strerror(errno));
            break;
        }
        if (c == delim) {
            st = 0;
            break;
        }
        if (c)
            buf_addc(out, c);
    }
    if (restore)
        tcsetattr(STDIN_FILENO, TCSADRAIN, &old);
    return st;
}

BI(bi_read)
{
    bool raw = false, silent = false;
    char delim = '\n';
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            if (*p == 'r') {
                raw = true;
            } else if (*p == 's') {
                silent = true;
            } else if (*p == 'p' || *p == 'd') {
                const char *val = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : "";
                if (*p == 'd')
                    delim = *val;
                else if (sh_isatty(sh, STDIN_FILENO))
                    sh_write(sh, STDERR_FILENO, val, strlen(val));
                break;
            } else {
                sh_err(sh, "read: -%c: unsupported option", *p);
                return 2;
            }
        }
    }
    for (int k = i; k < argc; k++)
        if (!is_name(argv[k], strlen(argv[k]))) {
            sh_err(sh, "read: `%s': not a valid identifier", argv[k]);
            return 1;
        }
    Buf text = {0}, mask = {0};
    int st;
    for (;;) {
        Buf line = {0};
        st = read_line(sh, &line, silent, delim);
        bool more = false;
        for (size_t k = 0; k < line.len; k++) {
            bool esc = !raw && line.s[k] == '\\';
            if (esc && k + 1 == line.len) {
                more = st == 0;         /* backslash-newline: keep reading */
                break;
            }
            if (esc)
                k++;
            buf_addc(&text, line.s[k]);
            buf_addc(&mask, esc);
        }
        buf_free(&line);
        if (!more)
            break;
    }
    if (sh->interrupted) {
        st = 130;
    } else if (i >= argc) {
        var_set(sh, "REPLY", buf_str(&text));
    } else {
        StrVec v = {0};
        const char *ifs = var_get(sh, "IFS");
        ifs_split_read(ifs ? ifs : " \t\n", buf_str(&text), buf_str(&mask), argc - i, &v);
        for (int k = i; k < argc; k++)
            if (!var_set(sh, argv[k], (size_t)(k - i) < v.n ? v.v[k - i] : ""))
                st = 1;
        sv_free(&v);
    }
    buf_free(&text);
    buf_free(&mask);
    return st;
}

/* ---- names ------------------------------------------------------------ */

BI(bi_alias)
{
    int st = 0;
    if (argc == 1)
        for (Alias *a = sh->aliases; a; a = a->next)
            sh_printf(sh, STDOUT_FILENO, "alias %s='%s'\n", a->name, a->value);
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (eq && eq > argv[i]) {
            char *name = xstrndup(argv[i], (size_t)(eq - argv[i]));
            alias_set(sh, name, eq + 1);
            free(name);
            continue;
        }
        Alias *a = alias_find(sh, argv[i]);
        if (a) {
            sh_printf(sh, STDOUT_FILENO, "alias %s='%s'\n", a->name, a->value);
        } else {
            sh_err(sh, "alias: %s: not found", argv[i]);
            st = 1;
        }
    }
    return st;
}

BI(bi_unalias)
{
    int st = 0;
    if (argc > 1 && strcmp(argv[1], "-a") == 0) {
        while (sh->aliases)
            alias_unset(sh, sh->aliases->name);
        return 0;
    }
    for (int i = 1; i < argc; i++)
        if (!alias_unset(sh, argv[i])) {
            sh_err(sh, "unalias: %s: not found", argv[i]);
            st = 1;
        }
    return st;
}

static bool is_builtin_name(const char *s)
{
    for (size_t i = 0; builtin_name(i); i++)
        if (strcmp(builtin_name(i), s) == 0)
            return true;
    return false;
}

static bool is_keyword(const char *s)
{
    static const char *const kw[] = {"if", "then", "elif", "else", "fi", "for", "while", "until", "do",
                                     "done", "case", "esac", "in", "function", "{", "}", "!", "[[", "]]", "time"};
    for (size_t i = 0; i < COUNT_OF(kw); i++)
        if (strcmp(kw[i], s) == 0)
            return true;
    return false;
}

static bool describe(Shell *sh, const char *name, bool brief)
{
    Alias *a = alias_find(sh, name);
    char *path;
    const char *kind = is_keyword(name) ? "keyword" : func_find(sh, name) ? "function"
                       : is_builtin_name(name) ? "builtin" : NULL;
    if (a) {
        sh_printf(sh, STDOUT_FILENO, brief ? "alias %s='%s'\n" : "%s is aliased to `%s'\n", name, a->value);
    } else if (kind) {
        if (brief)
            sh_printf(sh, STDOUT_FILENO, "%s\n", name);
        else
            sh_printf(sh, STDOUT_FILENO, "%s is a %s%s\n", name,
                      *kind == 'f' ? "" : "shell ", kind);
    } else if ((path = find_command(sh, name))) {
        if (brief)
            sh_printf(sh, STDOUT_FILENO, "%s\n", path);
        else
            sh_printf(sh, STDOUT_FILENO, "%s is %s\n", name, path);
        free(path);
    } else {
        return false;
    }
    return true;
}

BI(bi_type)
{
    int st = 0;
    for (int i = 1; i < argc; i++)
        if (!describe(sh, argv[i], false)) {
            sh_err(sh, "type: %s: not found", argv[i]);
            st = 1;
        }
    return st;
}

BI(bi_command)
{
    if (argc > 1 && (strcmp(argv[1], "-v") == 0 || strcmp(argv[1], "-V") == 0)) {
        int st = argc > 2 ? 0 : 1;
        for (int i = 2; i < argc; i++)
            if (!describe(sh, argv[i], argv[1][1] == 'v'))
                st = 1;
        return st;
    }
    return argc > 1 ? exec_call(sh, argv + 1, argc - 1) : 0;
}

BI(bi_builtin)
{
    if (argc < 2)
        return 0;
    BuiltinFn f = builtin_find(argv[1]);
    if (!f) {
        sh_err(sh, "builtin: %s: not a shell builtin", argv[1]);
        return 1;
    }
    return f(sh, argc - 1, argv + 1);
}

/* ---- history, configuration, help ------------------------------------- */

BI(bi_history)
{
    if (argc > 1 && strcmp(argv[1], "-c") == 0) {
        hist_clear(sh->hist);
        return 0;
    }
    long want = HIST_SHOW;
    if (argc > 1 && !number(sh, "history", argv[1], &want))
        return 1;
    if (want < 0 || want > HIST_MAX)
        want = HIST_MAX;
    uint64_t first, next;
    hist_range(sh->hist, &first, &next);
    if (next - first > (uint64_t)want)
        first = next - (uint64_t)want;
    Buf b = {0};
    for (uint64_t s = first; s < next; s++) {
        char *cmd = hist_get(sh->hist, s);
        if (cmd)
            buf_printf(&b, "%5llu  %s\n", (unsigned long long)s + 1, cmd);
        free(cmd);
    }
    int st = put(sh, &b, "history");
    buf_free(&b);
    return st;
}

BI(bi_clear)
{
    UNUSED;
    static const char seq[] = "\033[H\033[2J\033[3J";
    return !sh_write(sh, STDOUT_FILENO, seq, sizeof seq - 1);
}

BI(bi_umask)
{
    if (argc == 1) {
        mode_t m = umask(0);
        umask(m);
        sh_printf(sh, STDOUT_FILENO, "%04o\n", (unsigned)m);
        return 0;
    }
    char *end;
    long m = strtol(argv[1], &end, 8);
    if (*end || end == argv[1] || m < 0 || m > 0777) {
        sh_err(sh, "umask: %s: octal number expected", argv[1]);
        return 1;
    }
    umask((mode_t)m);
    return 0;
}

static int request_reload(Shell *sh)
{
    if (!sh->rt) {
        sh_err(sh, "reload: only available at the prompt of a tab");
        return 1;
    }
    msg_send(sh->rt->out, M_CONFIG, NULL, 0);
    return 0;
}

BI(bi_reload) { UNUSED; return request_reload(sh); }

BI(bi_hotkeys)
{
    char *path = config_path();
    Config cfg = {0};
    Buf report = {0};
    config_load(&cfg, path, &report);
    int st = 0;
    if (argc == 1) {
        Buf b = {0};
        for (int i = 0; i < ACT_COUNT; i++) {
            char k[64];
            key_format(cfg.keys[i], k, sizeof k);
            buf_printf(&b, "%-16s %-16s %s\n", action_name(i), k, action_help(i));
        }
        buf_printf(&b, "\nChange one with: hotkeys set ACTION KEY    (stored in %s)\n", path);
        st = put(sh, &b, "hotkeys");
        buf_free(&b);
    } else if ((argc == 4 && strcmp(argv[1], "set") == 0) || (argc == 3 && strcmp(argv[1], "reset") == 0)) {
        int a = action_find(argv[2]);
        KeyCombo k = {0};
        const char *why = NULL;
        st = 1;
        if (a < 0) {
            sh_err(sh, "hotkeys: unknown action `%s'", argv[2]);
            goto out;
        }
        k = action_default(a);
        if (argc == 4 && !key_parse(argv[3], &k, &why)) {
            sh_err(sh, "hotkeys: %s: %s", argv[3], why);
            goto out;
        }
        for (int i = 0; i < ACT_COUNT; i++)
            if (i != a && cfg.keys[i].key == k.key && cfg.keys[i].mods == k.mods) {
                char shown[64];
                key_format(k, shown, sizeof shown);
                sh_err(sh, "hotkeys: %s is already used for %s; nothing changed", shown, action_name(i));
                goto out;
            }
        if (!config_save_binding(path, action_name(a), argc == 4 ? argv[3] : NULL)) {
            sh_err(sh, "hotkeys: %s: %s", path, strerror(errno));
            goto out;
        }
        st = sh->rt ? request_reload(sh) : 0;
    } else {
        sh_err(sh, "usage: hotkeys [set ACTION KEY | reset ACTION]");
        st = 2;
    }
out:
    config_free(&cfg);
    buf_free(&report);
    free(path);
    return st;
}

BI(bi_help)
{
    UNUSED;
    Buf b = {0};
    buf_adds(&b, "MyTerminal builtins:\n ");
    size_t col = 1;
    for (size_t i = 0; builtin_name(i); i++) {
        const char *n = builtin_name(i);
        if (col + strlen(n) + 1 > 76) {
            buf_adds(&b, "\n ");
            col = 1;
        }
        buf_printf(&b, " %s", n);
        col += strlen(n) + 1;
    }
    buf_adds(&b, "\n\nTabs:     Ctrl+Shift+T opens, Ctrl+Shift+W closes, Alt+1..9 selects\n"
                 "Editing:  type `hotkeys' for every key and how to change it\n"
                 "Watching: multiWatch [\"date\", \"ls | wc -l\"]   (Ctrl+C stops)\n"
                 "Settings: ~/.myterminalrc, applied with `reload'\n");
    int st = put(sh, &b, "help");
    buf_free(&b);
    return st;
}

BI(bi_trap)
{
    int i = 1, st = 0;
    if (i < argc && strcmp(argv[i], "--") == 0)
        i++;
    if (i >= argc || strcmp(argv[i], "-p") == 0) {
        for (int s = 0; s < 32; s++)
            if (sh->traps[s]) {
                char *q = shell_quote(sh->traps[s]);
                sh_printf(sh, STDOUT_FILENO, "trap -- %s%s%s %s%s\n", *q == '\'' ? "" : "'", q, *q == '\'' ? "" : "'",
                          s ? "SIG" : "", s ? sigabbrev_np(s) : "EXIT");
                free(q);
            }
        return 0;
    }
    /* a lone signal name or a leading number means "back to the default" */
    const char *action = argv[i];
    if (i + 1 == argc || isdigit((unsigned char)*action))
        action = NULL;
    else
        i++;
    if (action && strcmp(action, "-") == 0)
        action = NULL;
    for (; i < argc; i++) {
        int s = strcasecmp(argv[i], "EXIT") == 0 ? 0 : signal_number(argv[i]);
        if (s < 0 || s > 31) {
            sh_err(sh, "trap: %s: invalid signal specification", argv[i]);
            st = 1;
        } else if (s && sh->rt) {
            sh_err(sh, "trap: at the prompt only EXIT can be trapped");
            st = 1;
        } else {
            trap_set(sh, s, action);
        }
    }
    return st;
}

/* ---- table ------------------------------------------------------------ */

static const struct { const char *name; BuiltinFn fn; } table[] = {
    {":", bi_true}, {".", bi_source}, {"[", bi_test}, {"alias", bi_alias}, {"bg", bi_bg},
    {"break", bi_break}, {"builtin", bi_builtin}, {"cd", bi_cd}, {"clear", bi_clear},
    {"command", bi_command}, {"continue", bi_continue}, {"echo", bi_echo}, {"eval", bi_eval},
    {"exec", NULL}, {"exit", bi_exit}, {"export", declare}, {"false", bi_false}, {"fg", bi_fg},
    {"help", bi_help}, {"history", bi_history}, {"hotkeys", bi_hotkeys}, {"jobs", bi_jobs},
    {"kill", bi_kill}, {"local", declare}, {"multiWatch", NULL}, {"printf", bi_printf},
    {"pwd", bi_pwd}, {"read", bi_read}, {"readonly", declare}, {"reload", bi_reload},
    {"return", bi_return}, {"set", bi_set}, {"shift", bi_shift}, {"source", bi_source},
    {"test", bi_test}, {"trap", bi_trap}, {"true", bi_true}, {"type", bi_type}, {"umask", bi_umask},
    {"unalias", bi_unalias}, {"unset", bi_unset}, {"wait", bi_wait},
};

BuiltinFn builtin_find(const char *name)
{
    for (size_t i = 0; i < COUNT_OF(table); i++)
        if (strcmp(table[i].name, name) == 0)
            return table[i].fn;     /* NULL: exec and multiWatch are syntax-level */
    return NULL;
}

const char *builtin_name(size_t i) { return i < COUNT_OF(table) ? table[i].name : NULL; }
