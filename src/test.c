/* test.c - the test / [ builtin and [[ ... ]] expressions. */
#include "shell.h"

#include <errno.h>
#include <regex.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool to_int(Shell *sh, const char *s, int64_t *v, bool *error)
{
    char *end;
    errno = 0;
    *v = strtoll(s, &end, 10);
    while (*end == ' ' || *end == '\t')
        end++;
    if (end == s || *end || errno) {
        sh_err(sh, "[: %s: integer expression expected", s);
        *error = true;
        return false;
    }
    return true;
}

static bool newer(const char *a, const char *b)
{
    struct stat x, y;
    if (stat(a, &x) != 0)
        return false;
    if (stat(b, &y) != 0)
        return true;
    return x.st_mtim.tv_sec != y.st_mtim.tv_sec ? x.st_mtim.tv_sec > y.st_mtim.tv_sec
                                                : x.st_mtim.tv_nsec > y.st_mtim.tv_nsec;
}

static bool is_unary(const char *s)
{
    return s[0] == '-' && s[1] && !s[2] && strchr("abcdefghknprstuwxzLSOGv", s[1]);
}

static bool unary(Shell *sh, const char *op, const char *arg)
{
    struct stat st;
    switch (op[1]) {
    case 'n': return *arg != '\0';
    case 'z': return *arg == '\0';
    case 't': return sh_isatty(sh, atoi(arg));
    case 'v': return var_get(sh, arg) != NULL;
    case 'r': return access(arg, R_OK) == 0;
    case 'w': return access(arg, W_OK) == 0;
    case 'x': return access(arg, X_OK) == 0;
    case 'h':
    case 'L': return lstat(arg, &st) == 0 && S_ISLNK(st.st_mode);
    default: break;
    }
    if (stat(arg, &st) != 0)
        return false;
    switch (op[1]) {
    case 'a':
    case 'e': return true;
    case 'f': return S_ISREG(st.st_mode);
    case 'd': return S_ISDIR(st.st_mode);
    case 'b': return S_ISBLK(st.st_mode);
    case 'c': return S_ISCHR(st.st_mode);
    case 'p': return S_ISFIFO(st.st_mode);
    case 'S': return S_ISSOCK(st.st_mode);
    case 's': return st.st_size > 0;
    case 'g': return st.st_mode & S_ISGID;
    case 'u': return st.st_mode & S_ISUID;
    case 'k': return st.st_mode & S_ISVTX;
    case 'O': return st.st_uid == geteuid();
    case 'G': return st.st_gid == getegid();
    default: return false;
    }
}

static bool is_binary(const char *s)
{
    static const char *const ops[] = {"=", "==", "!=", "<", ">", "-eq", "-ne", "-lt", "-le", "-gt",
                                      "-ge", "-nt", "-ot", "-ef"};
    for (size_t i = 0; i < COUNT_OF(ops); i++)
        if (strcmp(ops[i], s) == 0)
            return true;
    return false;
}

bool test_binary(Shell *sh, const char *a, const char *op, const char *b, bool *error)
{
    if (op[0] == '=')
        return strcmp(a, b) == 0;
    if (op[0] == '!')
        return strcmp(a, b) != 0;
    if (op[0] == '<')
        return strcmp(a, b) < 0;
    if (op[0] == '>')
        return strcmp(a, b) > 0;
    if (strcmp(op, "-nt") == 0)
        return newer(a, b);
    if (strcmp(op, "-ot") == 0)
        return newer(b, a);
    if (strcmp(op, "-ef") == 0) {
        struct stat x, y;
        return stat(a, &x) == 0 && stat(b, &y) == 0 && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
    }
    int64_t x, y;
    if (!to_int(sh, a, &x, error) || !to_int(sh, b, &y, error))
        return false;
    switch (op[1] << 8 | op[2]) {
    case 'e' << 8 | 'q': return x == y;
    case 'n' << 8 | 'e': return x != y;
    case 'l' << 8 | 't': return x < y;
    case 'l' << 8 | 'e': return x <= y;
    case 'g' << 8 | 't': return x > y;
    default: return x >= y;
    }
}

/* ---- test and [ ------------------------------------------------------- */

typedef struct { Shell *sh; char **v; int n, i; bool error; } T;

static bool t_or(T *t);

static void t_fail(T *t, const char *what, const char *arg)
{
    if (!t->error)
        sh_err(t->sh, "[: %s%s", arg, what);
    t->error = true;
}

static bool t_primary(T *t)
{
    int left = t->n - t->i;
    if (left <= 0) {
        t_fail(t, "argument expected", "");
        return false;
    }
    char **v = t->v + t->i;
    /* a binary operator in second place wins, so [ "-f" = "-f" ] works */
    if (left >= 3 && is_binary(v[1])) {
        t->i += 3;
        return test_binary(t->sh, v[0], v[1], v[2], &t->error);
    }
    if (left >= 2 && strcmp(v[0], "!") == 0) {
        t->i++;
        return !t_primary(t);
    }
    if (left >= 3 && strcmp(v[0], "(") == 0) {
        t->i++;
        bool r = t_or(t);
        if (t->i >= t->n || strcmp(t->v[t->i], ")") != 0)
            t_fail(t, "`)' expected", "");
        else
            t->i++;
        return r;
    }
    if (left >= 2 && is_unary(v[0])) {
        t->i += 2;
        return unary(t->sh, v[0], v[1]);
    }
    if (left == 2 && v[0][0] == '-') {
        t_fail(t, ": unary operator expected", v[0]);
        return false;
    }
    if (left == 3 && strcmp(v[1], "-a") && strcmp(v[1], "-o") && strcmp(v[1], ")")) {
        t_fail(t, ": binary operator expected", v[1]);
        return false;
    }
    t->i++;
    return *v[0] != '\0';
}

static bool t_and(T *t)
{
    bool r = t_primary(t);
    while (!t->error && t->i < t->n && strcmp(t->v[t->i], "-a") == 0) {
        t->i++;
        r = t_primary(t) && r;
    }
    return r;
}

static bool t_or(T *t)
{
    bool r = t_and(t);
    while (!t->error && t->i < t->n && strcmp(t->v[t->i], "-o") == 0) {
        t->i++;
        r = t_and(t) || r;
    }
    return r;
}

int bi_test(Shell *sh, int argc, char **argv)
{
    int n = argc - 1;
    if (strcmp(argv[0], "[") == 0) {
        if (n < 1 || strcmp(argv[n], "]") != 0) {
            sh_err(sh, "[: missing `]'");
            return 2;
        }
        n--;
    }
    if (n == 0)
        return 1;
    if (n == 1)
        return *argv[1] ? 0 : 1;
    T t = {.sh = sh, .v = argv + 1, .n = n};
    bool r = t_or(&t);
    if (!t.error && t.i < t.n)
        t_fail(&t, "too many arguments", "");
    return t.error ? 2 : !r;
}

/* ---- [[ ... ]] -------------------------------------------------------- */

bool eval_cond(Shell *sh, const Cond *c, bool *error)
{
    if (*error || sh->exp_error || sh->interrupted)
        return false;
    switch (c->kind) {
    case C_AND: return eval_cond(sh, c->l, error) && eval_cond(sh, c->r, error);
    case C_OR: return eval_cond(sh, c->l, error) || (!*error && eval_cond(sh, c->r, error));
    case C_NOT: return !eval_cond(sh, c->l, error) && !*error;
    case C_UNARY: {
        char *a = expand_string(sh, c->a, false);
        bool r = unary(sh, c->op, a);
        free(a);
        return r;
    }
    case C_BINARY: break;
    }
    char *a = expand_string(sh, c->a, false);
    bool r = false;
    if (strcmp(c->op, "=~") == 0) {
        char *pat = expand_pattern(sh, c->b, true);
        regex_t re;
        if (regcomp(&re, pat, REG_EXTENDED | REG_NOSUB) != 0) {
            *error = true;
        } else {
            r = regexec(&re, a, 0, NULL, 0) == 0;
            regfree(&re);
        }
        free(pat);
    } else if (c->op[0] == '=' || c->op[0] == '!') {
        char *pat = expand_pattern(sh, c->b, false);
        r = pattern_match(pat, a) == (c->op[0] == '=');
        free(pat);
    } else {
        char *b = expand_string(sh, c->b, false);
        if (c->op[0] == '-' && c->op[2] != 't' && strcmp(c->op, "-ef") != 0) {
            int64_t x, y;           /* -eq -ne -le -ge take expressions */
            if (arith_eval(sh, a, &x) && arith_eval(sh, b, &y))
                r = c->op[1] == 'e' ? x == y : c->op[1] == 'n' ? x != y : c->op[1] == 'l' ? x <= y : x >= y;
            else
                *error = true;
        } else if (strcmp(c->op, "-lt") == 0 || strcmp(c->op, "-gt") == 0) {
            int64_t x, y;
            if (arith_eval(sh, a, &x) && arith_eval(sh, b, &y))
                r = c->op[1] == 'l' ? x < y : x > y;
            else
                *error = true;
        } else {
            r = test_binary(sh, a, c->op, b, error);
        }
        free(b);
    }
    free(a);
    return r;
}
