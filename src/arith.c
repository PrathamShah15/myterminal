/* arith.c - $((...)): 64-bit wrapping integer arithmetic with C precedence. */
#include "shell.h"

#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    Shell *sh;
    const char *s;
    const char *start;
    int skip;               /* >0: parse without side effects */
    int depth;
    bool err;
} A;

static int64_t comma(A *a);
static bool eval_depth(Shell *sh, const char *expr, int64_t *out, int depth);

static void bad(A *a, const char *why)
{
    if (!a->err)
        sh_err(a->sh, "%s: %s (error token is \"%s\")", a->start, why, a->s);
    a->err = true;
}

static void ws(A *a)
{
    while (isspace((unsigned char)*a->s))
        a->s++;
}

static bool eat(A *a, const char *op)
{
    ws(a);
    size_t n = strlen(op);
    if (strncmp(a->s, op, n) != 0)
        return false;
    a->s += n;
    return true;
}

static int64_t var_value(A *a, const char *name)
{
    const char *v = var_get(a->sh, name);
    if (!v) {
        if (a->sh->opt_nounset && !a->skip) {
            sh_err(a->sh, "%s: unbound variable", name);
            a->err = true;
            a->sh->aborted = true;
        }
        return 0;
    }
    int64_t r = 0;
    if (!eval_depth(a->sh, v, &r, a->depth + 1))
        a->err = true;
    return r;
}

static void store(A *a, const char *name, int64_t v)
{
    if (a->skip || a->err)
        return;
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%lld", (long long)v);
    if (!var_set(a->sh, name, tmp))
        a->err = true;
}

static int64_t ipow(A *a, int64_t b, int64_t e)
{
    if (e < 0) {
        if (!a->skip)
            bad(a, "exponent less than 0");
        return 0;
    }
    uint64_t r = 1, x = (uint64_t)b;
    for (; e; e >>= 1, x *= x)
        if (e & 1)
            r *= x;
    return (int64_t)r;
}

static int64_t apply(A *a, const char *op, int64_t x, int64_t y)
{
    uint64_t ux = (uint64_t)x, uy = (uint64_t)y;
    switch (op[0]) {
    case '+': return (int64_t)(ux + uy);
    case '-': return (int64_t)(ux - uy);
    case '*': return op[1] == '*' ? ipow(a, x, y) : (int64_t)(ux * uy);
    case '/':
    case '%':
        if (y == 0) {
            if (!a->skip)
                bad(a, "division by 0");
            return 0;
        }
        if (y == -1)        /* INT64_MIN / -1 would trap */
            return op[0] == '/' ? (int64_t)(0 - ux) : 0;
        return op[0] == '/' ? x / y : x % y;
    case '&': return x & y;
    case '|': return x | y;
    case '^': return x ^ y;
    case '<':
        if (op[1] == '<')
            return (int64_t)(ux << (uy & 63));
        return op[1] == '=' ? x <= y : x < y;
    case '>':
        if (op[1] == '>')
            return x >> (uy & 63);
        return op[1] == '=' ? x >= y : x > y;
    case '=': return x == y;
    default: return x != y;
    }
}

static bool ident(A *a, char *name, size_t cap)
{
    ws(a);
    size_t n = 0;
    while (isalnum((unsigned char)a->s[n]) || a->s[n] == '_')
        n++;
    if (!is_name(a->s, n) || n >= cap)
        return false;
    memcpy(name, a->s, n);
    name[n] = '\0';
    a->s += n;
    return true;
}

static int64_t number(A *a)
{
    const char *p = a->s;
    uint64_t v = 0, base = 10;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        base = 16;
        p += 2;
    } else if (p[0] == '0') {
        base = 8;
    } else {
        const char *q = p;
        uint64_t b = 0;
        while (isdigit((unsigned char)*q) && b < 100)
            b = b * 10 + (uint64_t)(*q++ - '0');
        if (*q == '#') {
            if (b < 2 || b > 64) {
                bad(a, "invalid arithmetic base");
                return 0;
            }
            base = b;
            p = q + 1;
        }
    }
    for (;; p++) {
        int c = (unsigned char)*p;
        uint64_t d;
        if (isdigit(c))
            d = (uint64_t)(c - '0');
        else if (islower(c))
            d = (uint64_t)(c - 'a') + 10;
        else if (isupper(c))
            d = (uint64_t)(c - 'A') + (base <= 36 ? 10 : 36);
        else if (c == '@' && base == 64)
            d = 62;
        else if (c == '_' && base == 64)
            d = 63;
        else
            break;
        if (d >= base) {
            bad(a, "value too great for base");
            return 0;
        }
        v = v * base + d;
    }
    a->s = p;
    return (int64_t)v;
}

static int64_t unary(A *a)
{
    ws(a);
    if (++a->depth > 200) {
        bad(a, "expression recursion level exceeded");
        a->depth--;
        return 0;
    }
    int64_t r = 0;
    char name[256];
    if (a->s[0] == '+' && a->s[1] == '+') {
        const char *save = a->s;
        a->s += 2;
        if (ident(a, name, sizeof name))
            store(a, name, r = (int64_t)((uint64_t)var_value(a, name) + 1));
        else
            a->s = save + 1, r = unary(a);
    } else if (a->s[0] == '-' && a->s[1] == '-') {
        const char *save = a->s;
        a->s += 2;
        if (ident(a, name, sizeof name))
            store(a, name, r = (int64_t)((uint64_t)var_value(a, name) - 1));
        else
            a->s = save + 1, r = (int64_t)(0 - (uint64_t)unary(a));
    } else if (*a->s == '+') {
        a->s++;
        r = unary(a);
    } else if (*a->s == '-') {
        a->s++;
        r = (int64_t)(0 - (uint64_t)unary(a));
    } else if (*a->s == '!') {
        a->s++;
        r = !unary(a);
    } else if (*a->s == '~') {
        a->s++;
        r = ~unary(a);
    } else if (*a->s == '(') {
        a->s++;
        r = comma(a);
        if (!eat(a, ")"))
            bad(a, "missing `)'");
    } else if (isdigit((unsigned char)*a->s)) {
        r = number(a);
    } else if (ident(a, name, sizeof name)) {
        r = a->skip ? 0 : var_value(a, name);
        ws(a);
        if (a->s[0] == '+' && a->s[1] == '+') {
            a->s += 2;
            store(a, name, (int64_t)((uint64_t)r + 1));
        } else if (a->s[0] == '-' && a->s[1] == '-') {
            a->s += 2;
            store(a, name, (int64_t)((uint64_t)r - 1));
        }
    } else {
        bad(a, "syntax error: operand expected");
    }
    a->depth--;
    return r;
}

static const struct { const char *op; int prec; } binops[] = {
    {"**", 11}, {"<<", 8}, {">>", 8}, {"<=", 7}, {">=", 7}, {"==", 6}, {"!=", 6},
    {"&&", 2}, {"||", 1}, {"*", 10}, {"/", 10}, {"%", 10}, {"+", 9}, {"-", 9},
    {"<", 7}, {">", 7}, {"&", 5}, {"^", 4}, {"|", 3},
};

static int64_t binary(A *a, int min)
{
    int64_t l = unary(a);
    while (!a->err) {
        ws(a);
        const char *op = NULL;
        int prec = 0;
        for (size_t i = 0; i < COUNT_OF(binops) && !op; i++)
            if (strncmp(a->s, binops[i].op, strlen(binops[i].op)) == 0) {
                op = binops[i].op;
                prec = binops[i].prec;
            }
        if (!op || prec < min)
            break;
        size_t n = strlen(op);
        if (a->s[n] == '=' && strchr("*/%+-<>&^|", op[0]) && op[n - 1] != '=' &&
            strcmp(op, "&&") && strcmp(op, "||") && !(n == 1 && (*op == '<' || *op == '>')))
            break;          /* compound assignment, invalid here */
        a->s += n;
        if (prec == 2 || prec == 1) {
            bool skip = prec == 2 ? !l : l != 0;
            a->skip += skip;
            int64_t r = binary(a, prec + 1);
            a->skip -= skip;
            l = prec == 2 ? (l && r) : (l || r);
        } else {
            int64_t r = binary(a, prec == 11 ? prec : prec + 1);
            if (!a->err)
                l = apply(a, op, l, r);
        }
    }
    return l;
}

static int64_t assign(A *a)
{
    ws(a);
    if (++a->depth > 200) {
        bad(a, "expression recursion level exceeded");
        a->depth--;
        return 0;
    }
    const char *save = a->s;
    char name[256];
    int64_t r;
    if (ident(a, name, sizeof name)) {
        ws(a);
        static const char *const ops[] = {"<<=", ">>=", "+=", "-=", "*=", "/=", "%=", "&=", "^=", "|="};
        for (size_t i = 0; i < COUNT_OF(ops); i++) {
            if (eat(a, ops[i])) {
                int64_t v = assign(a);
                r = a->skip ? 0 : apply(a, ops[i], var_value(a, name), v);
                store(a, name, r);
                a->depth--;
                return r;
            }
        }
        if (a->s[0] == '=' && a->s[1] != '=') {
            a->s++;
            r = assign(a);
            store(a, name, r);
            a->depth--;
            return r;
        }
        a->s = save;
    }
    r = binary(a, 1);
    if (!a->err && eat(a, "?")) {
        a->skip += r == 0;
        int64_t x = comma(a);
        a->skip -= r == 0;
        if (!eat(a, ":")) {
            bad(a, "`:' expected for conditional expression");
        } else {
            a->skip += r != 0;
            int64_t y = assign(a);
            a->skip -= r != 0;
            r = r ? x : y;
        }
    }
    a->depth--;
    return r;
}

static int64_t comma(A *a)
{
    int64_t r = assign(a);
    while (!a->err && eat(a, ","))
        r = assign(a);
    return r;
}

static bool eval_depth(Shell *sh, const char *expr, int64_t *out, int depth)
{
    A a = {.sh = sh, .s = expr, .start = expr, .depth = depth};
    *out = 0;
    ws(&a);
    if (!*a.s)
        return true;
    if (depth > 200) {
        bad(&a, "expression recursion level exceeded");
        return false;
    }
    int64_t r = comma(&a);
    ws(&a);
    if (!a.err && *a.s)
        bad(&a, "syntax error in expression");
    *out = r;
    return !a.err;
}

bool arith_eval(Shell *sh, const char *expr, int64_t *out)
{
    return eval_depth(sh, expr, out, 0);
}
