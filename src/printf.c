/* printf.c - the printf builtin and backslash escapes shared with echo -e. */
#include "shell.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int digit(int c, int base)
{
    int d = isdigit(c) ? c - '0' : isxdigit(c) ? tolower(c) - 'a' + 10 : 99;
    return d < base ? d : -1;
}

/* Decode one escape after the backslash at *s. False when `\c` was found. */
static bool escape(const char **sp, Buf *out, bool zero)
{
    const char *s = *sp;
    static const char from[] = "abefnrtv\\", to[] = "\a\b\033\f\n\r\t\v\\";
    const char *f = *s ? strchr(from, *s) : NULL;
    bool good = true;
    if (f) {
        buf_addc(out, to[f - from]);
        s++;
    } else if (*s == 'E') {
        buf_addc(out, '\033');
        s++;
    } else if (!zero && (*s == '"' || *s == '\'')) {
        buf_addc(out, *s++);
    } else if (*s == 'c') {
        good = false;
        s++;
    } else if (*s == 'x' || *s == 'u' || *s == 'U') {
        int max = *s == 'x' ? 2 : *s == 'u' ? 4 : 8, n = 0;
        uint32_t v = 0;
        char kind = *s++;
        while (n < max && digit((unsigned char)*s, 16) >= 0)
            v = v * 16 + (uint32_t)digit((unsigned char)*s++, 16), n++;
        if (!n) {
            buf_addc(out, '\\');
            buf_addc(out, kind);
        } else if (kind == 'x') {
            buf_addc(out, (char)v);
        } else if (v <= 0x10FFFF) {
            char u[4];
            buf_add(out, u, (size_t)utf8_encode(v, u));
        }
    } else if (*s >= '0' && *s <= '7' && (!zero || *s == '0')) {
        int v = 0, max = zero ? 4 : 3;
        for (int i = 0; i < max && digit((unsigned char)*s, 8) >= 0; i++)
            v = v * 8 + digit((unsigned char)*s++, 8);
        buf_addc(out, (char)v);
    } else {
        buf_addc(out, '\\');
        if (*s)
            buf_addc(out, *s++);
    }
    *sp = s;
    return good;
}

/* Expand all escapes in s; *stop is set when \c ends the output. */
void unescape(const char *s, Buf *out, bool zero, bool *stop)
{
    while (*s) {
        if (*s != '\\') {
            buf_addc(out, *s++);
            continue;
        }
        s++;
        if (!escape(&s, out, zero)) {
            *stop = true;
            return;
        }
    }
}

typedef struct { Shell *sh; char **v; int n, i; int status; } Args;

static const char *next_arg(Args *a) { return a->i < a->n ? a->v[a->i++] : NULL; }

static long long int_arg(Args *a, bool uns)
{
    const char *s = next_arg(a);
    if (!s || !*s)
        return 0;
    if (*s == '\'' || *s == '"') {
        uint32_t c = 0;
        if (s[1])
            utf8_decode(s + 1, strlen(s + 1), &c);
        return c;
    }
    char *end;
    errno = 0;
    long long v = uns && *s != '-' ? (long long)strtoull(s, &end, 0) : strtoll(s, &end, 0);
    if (*end || end == s || errno) {
        sh_err(a->sh, "printf: %s: %s", s, errno == ERANGE ? "Numerical result out of range" : "invalid number");
        a->status = 1;
    }
    return v;
}

static double float_arg(Args *a)
{
    const char *s = next_arg(a);
    if (!s || !*s)
        return 0;
    char *end;
    double v = strtod(s, &end);
    if (*end) {
        sh_err(a->sh, "printf: %s: invalid number", s);
        a->status = 1;
    }
    return v;
}

/* Format string text once; false when output must stop. */
static bool one_pass(Args *a, const char *f, Buf *out)
{
    while (*f) {
        if (*f == '\\') {
            f++;
            if (!escape(&f, out, false))
                return false;
            continue;
        }
        if (*f != '%') {
            buf_addc(out, *f++);
            continue;
        }
        if (f[1] == '%') {
            buf_addc(out, '%');
            f += 2;
            continue;
        }
        const char *start = f++;
        char spec[64];
        size_t n = 0;
        spec[n++] = '%';
        while (*f && strchr("-+ #0", *f) && n < 10)
            spec[n++] = *f++;
        int width = -1, prec = -1;
        if (*f == '*') {
            width = (int)int_arg(a, false);
            f++;
            if (width < 0) {
                spec[n++] = '-';
                width = -width;
            }
        } else if (isdigit((unsigned char)*f)) {
            width = (int)strtol(f, (char **)&f, 10);
        }
        if (*f == '.') {
            f++;
            if (*f == '*') {
                prec = (int)int_arg(a, false);
                f++;
            } else {
                prec = (int)strtol(f, (char **)&f, 10);
                if (prec < 0)
                    prec = 0;
            }
        }
        if (width > 1000000 || prec > 1000000) {
            sh_err(a->sh, "printf: field too wide");
            a->status = 1;
            return false;
        }
        if (width >= 0)
            n += (size_t)snprintf(spec + n, sizeof spec - n, "%d", width);
        if (prec >= 0)
            n += (size_t)snprintf(spec + n, sizeof spec - n, ".%d", prec);
        while (*f && strchr("hlLqjzt", *f) && f[1] && *f != 'q')
            f++;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
        switch (*f) {
        case 'd':
        case 'i':
            strcpy(spec + n, "lld");
            buf_printf(out, spec, int_arg(a, false));
            break;
        case 'u':
        case 'x':
        case 'X':
        case 'o':
            strcpy(spec + n, "ll");
            spec[n + 2] = *f;
            spec[n + 3] = '\0';
            buf_printf(out, spec, (unsigned long long)int_arg(a, true));
            break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
            spec[n] = *f;
            spec[n + 1] = '\0';
            buf_printf(out, spec, float_arg(a));
            break;
        case 'c': {
            const char *s = next_arg(a);
            char one[2] = {s ? *s : '\0', '\0'};
            strcpy(spec + n, "s");
            buf_printf(out, spec, one);
            break;
        }
        case 's': {
            const char *s = next_arg(a);
            strcpy(spec + n, "s");
            buf_printf(out, spec, s ? s : "");
            break;
        }
        case 'b':
        case 'q': {
            const char *s = next_arg(a);
            Buf t = {0};
            bool stop = false;
            if (*f == 'b') {
                unescape(s ? s : "", &t, true, &stop);
            } else {
                char *q = shell_quote(s ? s : "");
                buf_adds(&t, q);
                free(q);
            }
            if (width < 0 && prec < 0) {
                buf_add(out, buf_str(&t), t.len);   /* may contain NUL */
            } else {
                strcpy(spec + n, "s");
                buf_printf(out, spec, buf_str(&t));
            }
            buf_free(&t);
            if (stop)
                return false;
            break;
        }
        default:
            sh_err(a->sh, *f ? "printf: `%c': invalid format character" : "printf: missing format character", *f);
            buf_add(out, start, 0);
            a->status = 1;
            return false;
        }
#pragma GCC diagnostic pop
        f++;
    }
    return true;
}

int bi_printf(Shell *sh, int argc, char **argv)
{
    int i = 1;
    const char *var = NULL;
    if (argc > 2 && strcmp(argv[1], "-v") == 0) {
        var = argv[2];
        i = 3;
    }
    if (i < argc && strcmp(argv[i], "--") == 0)
        i++;
    if (i >= argc || (var && !is_name(var, strlen(var)))) {
        sh_err(sh, "printf: usage: printf [-v var] format [arguments]");
        return 2;
    }
    Args a = {.sh = sh, .v = argv + i + 1, .n = argc - i - 1};
    Buf out = {0};
    int before;
    do {                        /* the format is reused while arguments remain */
        before = a.i;
        if (!one_pass(&a, argv[i], &out))
            break;
    } while (a.i < a.n && a.i > before && !sh_poll(sh));
    if (var) {
        if (!var_set(sh, var, buf_str(&out)))
            a.status = 1;
    } else if (!sh_write(sh, STDOUT_FILENO, buf_str(&out), out.len)) {
        sh_err(sh, "printf: write error: %s", strerror(errno));
        a.status = 1;
    }
    buf_free(&out);
    return a.status;
}
