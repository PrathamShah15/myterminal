/* shell.c - shell state: variables, functions, aliases and script loading. */
#include "shell.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "tab.h"

extern char **environ;

/* ---- variables -------------------------------------------------------- */

static unsigned slot(const char *s)
{
    unsigned h = 5381;
    while (*s)
        h = h * 33 + (unsigned char)*s++;
    return h % 64;
}

Var *var_find(Shell *sh, const char *name)
{
    for (Var *v = sh->vars[slot(name)]; v; v = v->next)
        if (strcmp(v->name, name) == 0)
            return v;
    return NULL;
}

static Var *var_make(Shell *sh, const char *name)
{
    Var *v = var_find(sh, name);
    if (v)
        return v;
    unsigned i = slot(name);
    v = xcalloc(1, sizeof *v);
    v->name = xstrdup(name);
    v->next = sh->vars[i];
    sh->vars[i] = v;
    return v;
}

const char *var_get(Shell *sh, const char *name)
{
    Var *v = var_find(sh, name);
    return v ? v->value : NULL;
}

bool var_set(Shell *sh, const char *name, const char *value)
{
    Var *v = var_make(sh, name);
    if (v->readonly) {
        sh_err(sh, "%s: readonly variable", name);
        return false;
    }
    char *old = v->value;
    v->value = xstrdup(value);      /* value may point into old */
    free(old);
    if (strcmp(name, "RANDOM") == 0)
        sh->rand_state = (unsigned)strtoul(value, NULL, 10);
    return true;
}

void var_export(Shell *sh, const char *name, bool on) { var_make(sh, name)->exported = on; }

static void var_drop(Shell *sh, const char *name)
{
    for (Var **p = &sh->vars[slot(name)]; *p; p = &(*p)->next) {
        if (strcmp((*p)->name, name) == 0) {
            Var *v = *p;
            *p = v->next;
            free(v->name);
            free(v->value);
            free(v);
            return;
        }
    }
}

bool var_unset(Shell *sh, const char *name)
{
    Var *v = var_find(sh, name);
    if (v && v->readonly) {
        sh_err(sh, "unset: %s: cannot unset: readonly variable", name);
        return false;
    }
    var_drop(sh, name);
    return true;
}

void frame_push(Shell *sh, Frame *f)
{
    *f = (Frame){.up = sh->frame};
    sh->frame = f;
}

void var_make_local(Shell *sh, const char *name)
{
    for (Var *s = sh->frame->shadowed; s; s = s->next)
        if (strcmp(s->name, name) == 0)
            return;
    Var *v = var_find(sh, name), *copy = xcalloc(1, sizeof *copy);
    copy->name = xstrdup(name);
    if (v) {
        copy->value = v->value;
        copy->exported = v->exported;
        copy->readonly = v->readonly;
        v->value = NULL;
        v->readonly = false;
    } else {
        copy->absent = true;
    }
    copy->next = sh->frame->shadowed;
    sh->frame->shadowed = copy;
}

void frame_pop(Shell *sh, Frame *f)
{
    for (Var *s = f->shadowed; s;) {
        Var *next = s->next;
        if (s->absent) {
            var_drop(sh, s->name);
        } else {
            Var *v = var_make(sh, s->name);
            free(v->value);
            v->value = s->value;
            v->exported = s->exported;
            v->readonly = s->readonly;
        }
        free(s->name);
        free(s);
        s = next;
    }
    sh->frame = f->up;
}

/* A script starts with only the exported variables, as after a real exec. */
void sh_keep_exported_only(Shell *sh)
{
    for (int i = 0; i < 64; i++)
        for (Var **p = &sh->vars[i]; *p;) {
            Var *v = *p;
            if (v->exported && v->value) {
                v->readonly = false;
                p = &v->next;
                continue;
            }
            *p = v->next;
            free(v->name);
            free(v->value);
            free(v);
        }
    while (sh->funcs)
        func_unset(sh, sh->funcs->name);
    while (sh->aliases)
        alias_unset(sh, sh->aliases->name);
    sh->opt_errexit = sh->opt_nounset = sh->opt_xtrace = sh->opt_pipefail = sh->opt_noglob = false;
    sh->func_depth = sh->source_depth = sh->loop_depth = sh->cond_depth = 0;
    sh->frame = NULL;
    sh->last_bg = 0;
    trap_reset_child(sh);
    sh->pid = getpid();
    sh->start_ms = now_ms();
    if (!var_get(sh, "PS4"))
        var_set(sh, "PS4", "+ ");
}

char **sh_envp(Shell *sh)
{
    StrVec e = {0};
    for (int i = 0; i < 64; i++)
        for (Var *v = sh->vars[i]; v; v = v->next)
            if (v->exported && v->value) {
                Buf b = {0};
                buf_printf(&b, "%s=%s", v->name, v->value);
                sv_push(&e, buf_steal(&b));
            }
    if (!e.v)
        e.v = xcalloc(1, sizeof *e.v);
    return e.v;
}

void sh_set_args(Shell *sh, char *const *argv, int argc)
{
    StrVec v = {0};
    for (int i = 0; i < argc; i++)
        sv_push(&v, xstrdup(argv[i]));
    if (!v.v)
        v.v = xcalloc(1, sizeof *v.v);
    for (int i = 0; i < sh->nargs; i++)
        free(sh->args[i]);
    free(sh->args);
    sh->args = v.v;
    sh->nargs = argc;
}

/* ---- functions and aliases -------------------------------------------- */

Func *func_find(Shell *sh, const char *name)
{
    for (Func *f = sh->funcs; f; f = f->next)
        if (strcmp(f->name, name) == 0)
            return f;
    return NULL;
}

void func_set(Shell *sh, const char *name, Node *body, Arena *arena)
{
    char *copy = xstrdup(name);     /* name may live in the old definition */
    arena_ref(arena);
    func_unset(sh, copy);
    Func *f = xcalloc(1, sizeof *f);
    f->name = copy;
    f->body = body;
    f->arena = arena;
    f->next = sh->funcs;
    sh->funcs = f;
}

bool func_unset(Shell *sh, const char *name)
{
    for (Func **p = &sh->funcs; *p; p = &(*p)->next) {
        if (strcmp((*p)->name, name) == 0) {
            Func *f = *p;
            *p = f->next;
            arena_unref(f->arena);
            free(f->name);
            free(f);
            return true;
        }
    }
    return false;
}

Alias *alias_find(Shell *sh, const char *name)
{
    for (Alias *a = sh->aliases; a; a = a->next)
        if (strcmp(a->name, name) == 0)
            return a;
    return NULL;
}

void alias_set(Shell *sh, const char *name, const char *value)
{
    Alias *a = alias_find(sh, name);
    if (!a) {
        Alias **p = &sh->aliases;
        while (*p && strcmp((*p)->name, name) < 0)
            p = &(*p)->next;
        a = xcalloc(1, sizeof *a);
        a->name = xstrdup(name);
        a->next = *p;
        *p = a;
    }
    free(a->value);
    a->value = xstrdup(value);
}

bool alias_unset(Shell *sh, const char *name)
{
    for (Alias **p = &sh->aliases; *p; p = &(*p)->next) {
        if (strcmp((*p)->name, name) == 0) {
            Alias *a = *p;
            *p = a->next;
            free(a->name);
            free(a->value);
            free(a);
            return true;
        }
    }
    return false;
}

/* ---- life cycle ------------------------------------------------------- */

void sh_init(Shell *sh, const char *arg0, History *hist)
{
    memset(sh, 0, sizeof *sh);
    sh->arg0 = xstrdup(arg0);
    sh->args = xcalloc(1, sizeof *sh->args);
    sh->pid = getpid();
    sh->start_ms = now_ms();
    sh->rand_state = (unsigned)sh->pid ^ (unsigned)sh->start_ms;
    sh->hist = hist;
    config_init(&sh->cfg);
    for (char **e = environ; *e; e++) {
        const char *eq = strchr(*e, '=');
        if (!eq || !is_name(*e, (size_t)(eq - *e)))
            continue;
        char *name = xstrndup(*e, (size_t)(eq - *e));
        var_set(sh, name, eq + 1);
        var_export(sh, name, true);
        free(name);
    }
    const char *lvl = var_get(sh, "SHLVL");
    char num[16];
    snprintf(num, sizeof num, "%d", lvl ? (int)(strtol(lvl, NULL, 10) + 1) : 1);
    var_set(sh, "SHLVL", num);
    var_export(sh, "SHLVL", true);
    if (!var_get(sh, "PATH")) {
        var_set(sh, "PATH", "/usr/local/bin:/usr/bin:/bin");
        var_export(sh, "PATH", true);
    }
    char *cwd = getcwd(NULL, 0);
    if (cwd) {
        /* keep an inherited logical path if it still names this directory */
        const char *pwd = var_get(sh, "PWD");
        struct stat a, b;
        if (!(pwd && *pwd == '/' && stat(pwd, &a) == 0 && stat(".", &b) == 0 &&
              a.st_ino == b.st_ino && a.st_dev == b.st_dev))
            var_set(sh, "PWD", cwd);
        var_export(sh, "PWD", true);
        free(cwd);
    }
    var_set(sh, "IFS", " \t\n");
    var_export(sh, "IFS", false);
    var_set(sh, "PS4", "+ ");
    char host[256];
    const struct { const char *name; long v; } ids[] = {
        {"UID", (long)getuid()}, {"EUID", (long)geteuid()}, {"PPID", (long)getppid()},
    };
    for (size_t i = 0; i < COUNT_OF(ids); i++) {
        snprintf(host, sizeof host, "%ld", ids[i].v);
        var_set(sh, ids[i].name, host);
        var_export(sh, ids[i].name, false);
    }
    if (gethostname(host, sizeof host) == 0) {
        host[sizeof host - 1] = '\0';
        var_set(sh, "HOSTNAME", host);
    }
}

void sh_free(Shell *sh)
{
    for (int i = 0; i < 64; i++)
        while (sh->vars[i])
            var_drop(sh, sh->vars[i]->name);
    while (sh->funcs)
        func_unset(sh, sh->funcs->name);
    while (sh->aliases)
        alias_unset(sh, sh->aliases->name);
    for (int i = 0; i < sh->nargs; i++)
        free(sh->args[i]);
    free(sh->args);
    free(sh->arg0);
    free(sh->kids);
    for (int i = 0; i < 32; i++)
        free(sh->traps[i]);
    config_free(&sh->cfg);
}

/* ---- output ----------------------------------------------------------- */

bool sh_isatty(Shell *sh, int fd)
{
    if (sh->rt && fd >= 0 && fd < 10 && sh->rt->term[fd])
        return true;
    return isatty(fd) == 1;
}

bool sh_write(Shell *sh, int fd, const char *data, size_t n)
{
    if (sh->rt && fd >= 0 && fd < 10 && sh->rt->term[fd]) {
        /* no PTY in between: do the newline translation here */
        Buf b = {0};
        size_t start = 0;
        for (size_t i = 0; i < n; i++)
            if (data[i] == '\n') {
                buf_add(&b, data + start, i - start);
                buf_add(&b, "\r\n", 2);
                start = i + 1;
            }
        buf_add(&b, data + start, n - start);
        tab_output(sh, b.s, b.len);
        buf_free(&b);
        return true;
    }
    if (!sh->rt)
        return write_all(fd, data, n);
    /*
     * A tab must keep answering the GUI, so it never blocks in write(): wait
     * with tab_pump() until the descriptor (a FIFO, say) takes more. A pipe
     * that polls as writable has room for at least PIPE_BUF bytes.
     */
    while (n) {
        struct pollfd p = {.fd = fd, .events = POLLOUT};
        if (poll(&p, 1, 0) == 0) {
            tab_pump(sh, -1, &p, 1);
            if (sh_unwinding(sh)) {
                errno = EINTR;
                return false;
            }
            continue;
        }
        size_t k = n < PIPE_BUF ? n : PIPE_BUF;
        if (!write_all(fd, data, k))
            return false;
        data += k;
        n -= k;
    }
    return true;
}

void sh_printf(Shell *sh, int fd, const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char *s = xmalloc((size_t)n + 1);
    vsnprintf(s, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    sh_write(sh, fd, s, (size_t)n);
    free(s);
}

void sh_err(Shell *sh, const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    Buf b = {0};
    buf_adds(&b, "myterminal: ");
    buf_reserve(&b, (size_t)n + 1);
    vsnprintf(b.s + b.len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    b.len += (size_t)n;
    buf_addc(&b, '\n');
    sh_write(sh, STDERR_FILENO, b.s, b.len);
    buf_free(&b);
}

/* ---- running source text ---------------------------------------------- */

static const char *alias_lookup(void *ctx, const char *name)
{
    Alias *a = alias_find(ctx, name);
    return a ? a->value : NULL;
}

ParseOpts sh_parse_opts(Shell *sh, bool interactive)
{
    return (ParseOpts){
        .interactive = interactive,
        .keep_quoted_newline = sh->cfg.keep_quoted_newline,
        .alias = sh->rt ? alias_lookup : NULL,      /* interactive shells only */
        .alias_ctx = sh,
    };
}

int sh_run_string(Shell *sh, const char *src, const char *name)
{
    ParseOpts opts = sh_parse_opts(sh, false);
    ParseResult r;
    sh_parse(src, &opts, &r);
    if (r.status != PARSE_OK) {
        /* the whole text is parsed first: nothing runs after a syntax error */
        sh_err(sh, "%s: line %d: %s", name, r.line, r.err);
        arena_unref(r.arena);
        return sh->status = 2;
    }
    if (!r.node) {
        arena_unref(r.arena);
        return sh->status = 0;
    }
    Arena *saved = sh->arena;
    sh->arena = r.arena;
    int st = exec_node(sh, r.node);
    sh->arena = saved;
    arena_unref(r.arena);
    return st;
}

int sh_run_file(Shell *sh, const char *path, const char *shown)
{
    struct stat st = {0};
    Buf src = {0};
    bool exists = stat(path, &st) == 0;
    if (exists && S_ISDIR(st.st_mode)) {
        sh_err(sh, "%s: Is a directory", shown);
        return sh->status = 126;
    }
    if (sh->rt && exists && !S_ISREG(st.st_mode)) {     /* reading could block the tab */
        sh_err(sh, "%s: not a regular file", shown);
        return sh->status = 126;
    }
    if (!read_file(path, &src)) {
        int e = errno;
        sh_err(sh, "%s: %s", shown, strerror(e));
        buf_free(&src);
        return sh->status = e == ENOENT ? 127 : 126;
    }
    if (memchr(buf_str(&src), '\0', src.len)) {
        sh_err(sh, "%s: cannot execute binary file", shown);
        buf_free(&src);
        return sh->status = 126;
    }
    int r = sh_run_string(sh, buf_str(&src), shown);
    buf_free(&src);
    return r;
}
