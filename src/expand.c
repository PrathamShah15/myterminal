/*
 * expand.c - word expansion: braces, tilde, parameters, command and arithmetic
 * substitution, field splitting, globbing and quote removal.
 *
 * Text is built next to a parallel "mask" with one byte per character: 1 means
 * quoted (always literal), 0 means it may still act as a pattern character.
 */
#include "shell.h"

#include <ctype.h>
#include <fnmatch.h>
#include <glob.h>
#include <pwd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    Shell *sh;
    bool split;             /* produce fields; otherwise one string */
    bool assignment;        /* tilde also after ':' */
    const char *ifs;
    Buf text, mask;
    bool exists;            /* current field is present even if empty */
    bool ws_closed;         /* IFS whitespace just ended a field */
    StrVec *out;
} X;

static void expand_parts(X *x, const Part *part, bool operand);

static bool failed(const X *x) { return x->sh->exp_error || x->sh->interrupted || x->sh->aborted; }

/* ---- patterns --------------------------------------------------------- */

static bool has_magic(const char *s, const char *mask, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (mask[i])
            continue;
        if (s[i] == '*' || s[i] == '?')
            return true;
        if (s[i] == '[')
            for (size_t j = i + 1; j < n; j++)
                if (s[j] == ']')
                    return true;
    }
    return false;
}

static char *make_pattern(const char *s, const char *mask, size_t n, bool regex)
{
    Buf b = {0};
    for (size_t i = 0; i < n; i++) {
        if (regex ? mask[i] && strchr("\\^$.[]|()*+?{}", s[i])
                  : (mask[i] && strchr("*?[]\\-!^", s[i])) || s[i] == '\\')
            buf_addc(&b, '\\');
        buf_addc(&b, s[i]);
    }
    return buf_steal(&b);
}

bool pattern_match(const char *pat, const char *s) { return fnmatch(pat, s, 0) == 0; }

/* ---- fields ----------------------------------------------------------- */

static void end_field(X *x)
{
    if (!x->exists && !x->text.len)
        return;
    size_t n = x->text.len;
    bool done = false;
    if (!x->sh->opt_noglob && n && has_magic(x->text.s, x->mask.s, n)) {
        char *pat = make_pattern(x->text.s, x->mask.s, n, false);
        glob_t g = {0};
        if (glob(pat, 0, NULL, &g) == 0) {
            for (size_t i = 0; i < g.gl_pathc; i++) {
                const char *path = g.gl_pathv[i];
                const char *base = strrchr(path, '/');
                base = base ? base + 1 : path;
                if (strcmp(base, ".") == 0 || strcmp(base, "..") == 0)
                    continue;
                sv_push(x->out, xstrdup(path));
                done = true;
            }
        }
        globfree(&g);
        free(pat);
    }
    if (!done)
        sv_push(x->out, xstrndup(buf_str(&x->text), n));
    x->text.len = x->mask.len = 0;
    x->exists = false;
}

static void add(X *x, const char *s, size_t n, bool quoted)
{
    if (quoted) {
        x->exists = true;
        x->ws_closed = false;
    }
    if (!n)
        return;
    x->ws_closed = false;
    buf_add(&x->text, s, n);
    buf_reserve(&x->mask, n);
    memset(x->mask.s + x->mask.len, quoted, n);
    x->mask.len += n;
    x->mask.s[x->mask.len] = '\0';
}

/* Append the result of an expansion, splitting it when unquoted. */
static void add_result(X *x, const char *s, bool quoted)
{
    if (quoted || !x->split) {
        add(x, s, strlen(s), quoted);
        return;
    }
    size_t start = 0, i = 0;
    for (; s[i]; i++) {
        if (!strchr(x->ifs, s[i]))
            continue;
        bool space = s[i] == ' ' || s[i] == '\t' || s[i] == '\n';
        add(x, s + start, i - start, false);
        start = i + 1;
        if (x->text.len || x->exists) {
            end_field(x);
            x->ws_closed = space;
        } else if (!space) {
            if (x->ws_closed) {     /* "a :" - part of the same delimiter */
                x->ws_closed = false;
            } else {
                x->exists = true;
                end_field(x);
            }
        }
    }
    add(x, s + start, i - start, false);
}

/* ---- tilde ------------------------------------------------------------ */

/* Expands ~ or ~user at s; returns bytes consumed, 0 if not a tilde prefix. */
static size_t tilde(X *x, const char *s, bool more_parts)
{
    size_t n = 1;
    while (s[n] && s[n] != '/' && !(x->assignment && s[n] == ':'))
        n++;
    if (!s[n] && more_parts)
        return 0;
    char *user = xstrndup(s + 1, n - 1);
    const char *home = NULL;
    char scratch[4096];
    struct passwd pw, *res = NULL;
    if (!*user)
        home = var_get(x->sh, "HOME");
    else if (strcmp(user, "+") == 0)
        home = var_get(x->sh, "PWD");
    else if (strcmp(user, "-") == 0)
        home = var_get(x->sh, "OLDPWD");
    if (!home && (!*user || isalpha((unsigned char)*user) || *user == '_')) {
        if (*user)
            getpwnam_r(user, &pw, scratch, sizeof scratch, &res);
        else
            getpwuid_r(getuid(), &pw, scratch, sizeof scratch, &res);
        home = res ? res->pw_dir : NULL;
    }
    free(user);
    if (!home)
        return 0;
    add(x, home, strlen(home), true);
    return n;
}

static void add_literal(X *x, const Part *p, bool first, bool operand)
{
    if (p->quoted) {
        add(x, p->text, strlen(p->text), true);
        return;
    }
    const char *s = p->text;
    if (first && *s == '~')
        s += tilde(x, s, p->next != NULL);
    if (x->assignment && !operand) {
        const char *seg;
        while ((seg = strstr(s, ":~"))) {
            add(x, s, (size_t)(seg - s) + 1, false);
            size_t n = tilde(x, seg + 1, p->next != NULL);
            s = seg + 1 + n;
            if (!n) {
                add(x, "~", 1, false);
                s++;
            }
        }
    }
    if (operand)
        add_result(x, s, false);
    else
        add(x, s, strlen(s), false);
}

/* ---- parameters ------------------------------------------------------- */

static size_t u8_len(const char *s)
{
    size_t n = 0;
    for (; *s; s++)
        n += ((unsigned char)*s & 0xC0) != 0x80;
    return n;
}

static size_t u8_offset(const char *s, size_t chars)
{
    size_t i = 0;
    while (s[i] && chars) {
        i++;
        while (((unsigned char)s[i] & 0xC0) == 0x80)
            i++;
        chars--;
    }
    return i;
}

/* Value of a scalar parameter as a fresh string, or NULL when unset. */
static char *param_value(Shell *sh, const char *name)
{
    char tmp[64];
    if (isdigit((unsigned char)name[0])) {
        long i = strtol(name, NULL, 10);
        if (i == 0)
            return xstrdup(sh->arg0);
        return i > 0 && i <= sh->nargs ? xstrdup(sh->args[i - 1]) : NULL;
    }
    switch (name[0]) {
    case '?': snprintf(tmp, sizeof tmp, "%d", sh->status); return xstrdup(tmp);
    case '$': snprintf(tmp, sizeof tmp, "%d", (int)sh->pid); return xstrdup(tmp);
    case '#': snprintf(tmp, sizeof tmp, "%d", sh->nargs); return xstrdup(tmp);
    case '!':
        if (!sh->last_bg)
            return NULL;
        snprintf(tmp, sizeof tmp, "%d", (int)sh->last_bg);
        return xstrdup(tmp);
    case '-':
        snprintf(tmp, sizeof tmp, "%s%s%s%s%s", sh->opt_errexit ? "e" : "", sh->opt_noglob ? "f" : "",
                 sh->rt ? "im" : "", sh->opt_nounset ? "u" : "", sh->opt_xtrace ? "x" : "");
        return xstrdup(tmp);
    default: break;
    }
    if (strcmp(name, "RANDOM") == 0) {
        sh->rand_state = sh->rand_state * 1103515245u + 12345u;
        snprintf(tmp, sizeof tmp, "%u", sh->rand_state >> 16 & 0x7FFF);
        return xstrdup(tmp);
    }
    if (strcmp(name, "SECONDS") == 0) {
        snprintf(tmp, sizeof tmp, "%lld", (long long)((now_ms() - sh->start_ms) / 1000));
        return xstrdup(tmp);
    }
    const char *v = var_get(sh, name);
    return v ? xstrdup(v) : NULL;
}

static char *trim(const char *s, const char *pat, ParamOp op)
{
    size_t n = strlen(s);
    bool suffix = op == PO_TRIM_SUF || op == PO_TRIM_SUF_LONG;
    bool longest = op == PO_TRIM_PRE_LONG || op == PO_TRIM_SUF_LONG;
    char *work = xstrdup(s);
    char *res = NULL;
    for (size_t k = 0; k <= n && !res; k++) {
        /* k = bytes removed, visited in the order that prefers the right match */
        size_t cut = longest ? n - k : k;
        size_t at = suffix ? n - cut : cut;
        if (((unsigned char)s[at] & 0xC0) == 0x80)
            continue;
        if (suffix) {
            if (pattern_match(pat, s + at))
                res = xstrndup(s, at);
        } else {
            char c = work[at];
            work[at] = '\0';
            if (pattern_match(pat, work))
                res = xstrdup(s + at);
            work[at] = c;
        }
    }
    free(work);
    return res ? res : xstrdup(s);
}

/* Longest match of pat at s; returns its length or -1. */
static ssize_t match_here(char *s, const char *pat, const char *plain, bool to_end)
{
    size_t n = strlen(s);
    if (plain) {
        size_t k = strlen(plain);
        return strncmp(s, plain, k) == 0 && (!to_end || k == n) ? (ssize_t)k : -1;
    }
    for (size_t k = n;; k--) {
        if (((unsigned char)s[k] & 0xC0) != 0x80) {
            char c = s[k];
            s[k] = '\0';
            bool hit = pattern_match(pat, s);
            s[k] = c;
            if (hit)
                return (ssize_t)k;
        }
        if (k == 0 || to_end)
            return -1;
    }
}

static char *substitute(const char *src, const char *pat, const char *rep, ParamOp op)
{
    if (!*pat && op != PO_SUBST_PRE && op != PO_SUBST_SUF)
        return xstrdup(src);
    char *s = xstrdup(src);
    char *plain = strpbrk(pat, "*?[\\") ? NULL : xstrdup(pat);
    Buf b = {0};
    size_t i = 0, n = strlen(s);
    while (i <= n) {
        ssize_t k = -1;
        if (!(op == PO_SUBST_PRE && i > 0) && ((unsigned char)s[i] & 0xC0) != 0x80)
            k = match_here(s + i, pat, plain, op == PO_SUBST_SUF);
        if (k > 0 || (k == 0 && (op == PO_SUBST_PRE || op == PO_SUBST_SUF))) {
            buf_adds(&b, rep);
            i += (size_t)k;
            if (op != PO_SUBST_ALL) {
                buf_adds(&b, s + i);
                break;
            }
            if (i >= n)
                break;
            continue;
        }
        if (i < n)
            buf_addc(&b, s[i]);
        i++;
    }
    free(s);
    free(plain);
    return buf_steal(&b);
}

static char *change_case(const char *s, ParamOp op)
{
    char *r = xstrdup(s);
    for (char *p = r; *p; p++) {
        if (op == PO_UPPER || op == PO_UPPER_ALL)
            *p = (char)toupper((unsigned char)*p);
        else
            *p = (char)tolower((unsigned char)*p);
        if (op == PO_UPPER || op == PO_LOWER)
            break;
    }
    return r;
}

static bool arith_word(Shell *sh, const Word *w, int64_t *v)
{
    char *e = expand_string(sh, w, false);
    bool good = !sh->exp_error && arith_eval(sh, e, v);
    if (!good) {
        sh->exp_error = sh->aborted = true;
        sh->status = 1;
    }
    free(e);
    return good;
}

/* ${x:off:len} on a string of `total` characters (or a list of items). */
static bool slice_range(Shell *sh, const Part *p, int64_t total, int64_t *off, int64_t *end)
{
    if (!arith_word(sh, p->arg, off))
        return false;
    if (*off < 0)
        *off += total;
    *end = total;
    if (*off < 0 || *off > total) {
        *off = *end = 0;
        return true;
    }
    if (p->arg2) {
        int64_t len;
        if (!arith_word(sh, p->arg2, &len))
            return false;
        if (len < 0) {
            *end = total + len;
            if (*end < *off) {
                sh_err(sh, "%lld: substring expression < 0", (long long)len);
                sh->exp_error = true;
                return false;
            }
        } else if (len < total - *off) {
            *end = *off + len;
        }
    }
    return true;
}

static void expand_param(X *x, const Part *p)
{
    Shell *sh = x->sh;
    bool list = strcmp(p->text, "@") == 0 || strcmp(p->text, "*") == 0;
    StrVec v = {0};
    if (list) {
        for (int i = 0; i < sh->nargs; i++)
            sv_push(&v, xstrdup(sh->args[i]));
    } else {
        char *s = param_value(sh, p->text);
        if (s)
            sv_push(&v, s);
    }
    bool set = v.n > 0;
    bool use = set && !(p->colon && !(v.n > 1 || *v.v[0]));
    char tmp[32];

    switch (p->op) {
    case PO_LENGTH:
        if (!set && !list && sh->opt_nounset)
            goto unbound;
        snprintf(tmp, sizeof tmp, "%zu", list ? v.n : set ? u8_len(v.v[0]) : 0);
        add_result(x, tmp, p->quoted);
        goto out;
    case PO_DEFAULT:
        if (!use) {
            if (p->quoted)
                x->exists = true;
            expand_parts(x, p->arg->parts, true);
            goto out;
        }
        break;
    case PO_ALT:
        if (use)
            expand_parts(x, p->arg->parts, true);
        if (p->quoted)
            x->exists = true;
        goto out;
    case PO_ASSIGN:
        if (!use) {
            if (list || !is_name(p->text, strlen(p->text))) {
                sh_err(sh, "$%s: cannot assign in this way", p->text);
                sh->exp_error = true;
                goto out;
            }
            char *val = expand_string(sh, p->arg, false);
            if (!sh->exp_error && !var_set(sh, p->text, val))
                sh->exp_error = true;
            sv_free(&v);
            sv_push(&v, val);
        }
        break;
    case PO_ERROR:
        if (!use) {
            char *msg = expand_string(sh, p->arg, false);
            sh_err(sh, "%s: %s", p->text,
                   *msg ? msg : p->colon ? "parameter null or not set" : "parameter not set");
            free(msg);
            sh->exp_error = sh->aborted = true;
            sh->status = 1;
            goto out;
        }
        break;
    default:
        if (!set && !list && sh->opt_nounset)
            goto unbound;
        break;
    }

    if (p->op == PO_SUBSTR) {
        int64_t from, to;
        if (list) {
            StrVec w = {0};         /* $0 counts as item 0 */
            sv_push(&w, xstrdup(sh->arg0));
            for (size_t i = 0; i < v.n; i++)
                sv_push(&w, xstrdup(v.v[i]));
            sv_free(&v);
            if (slice_range(sh, p, (int64_t)w.n, &from, &to))
                for (int64_t i = from; i < to; i++)
                    sv_push(&v, xstrdup(w.v[i]));
            sv_free(&w);
        } else if (set && slice_range(sh, p, (int64_t)u8_len(v.v[0]), &from, &to)) {
            char *s = v.v[0];
            size_t a = u8_offset(s, (size_t)from), b = u8_offset(s, (size_t)to);
            v.v[0] = xstrndup(s + a, b - a);
            free(s);
        }
    } else if (p->op >= PO_TRIM_PRE && p->op <= PO_SUBST_SUF) {
        char *pat = expand_pattern(sh, p->arg, false);
        char *rep = p->op >= PO_SUBST && p->arg2 ? expand_string(sh, p->arg2, false) : xstrdup("");
        for (size_t i = 0; i < v.n && !failed(x); i++) {
            char *s = v.v[i];
            v.v[i] = p->op >= PO_SUBST ? substitute(s, pat, rep, p->op) : trim(s, pat, p->op);
            free(s);
        }
        free(pat);
        free(rep);
    } else if (p->op >= PO_UPPER) {
        for (size_t i = 0; i < v.n; i++) {
            char *s = v.v[i];
            v.v[i] = change_case(s, p->op);
            free(s);
        }
    }
    if (failed(x))
        goto out;

    if (!list) {
        add_result(x, v.n ? v.v[0] : "", p->quoted);
    } else if (x->split && !(p->quoted && *p->text == '*')) {
        for (size_t i = 0; i < v.n; i++) {  /* each parameter is its own field */
            if (i)
                end_field(x);
            add_result(x, v.v[i], p->quoted);
        }
    } else {
        char sep[2] = {*p->text == '@' ? ' ' : *x->ifs, '\0'};
        if (p->quoted)
            x->exists = true;
        for (size_t i = 0; i < v.n; i++) {
            if (i)
                add(x, sep, strlen(sep), p->quoted);
            add(x, v.v[i], strlen(v.v[i]), p->quoted);
        }
    }
out:
    sv_free(&v);
    return;
unbound:
    sh_err(sh, "%s: unbound variable", p->text);
    sh->exp_error = sh->aborted = true;
    sh->status = 1;
    sv_free(&v);
}

static void expand_parts(X *x, const Part *part, bool operand)
{
    bool first = true;
    for (; part && !failed(x); part = part->next, first = false) {
        switch (part->kind) {
        case P_LIT:
            add_literal(x, part, first, operand);
            break;
        case P_PARAM:
            expand_param(x, part);
            break;
        case P_ARITH: {
            int64_t v = 0;
            char tmp[32];
            if (arith_word(x->sh, part->arg, &v)) {
                snprintf(tmp, sizeof tmp, "%lld", (long long)v);
                add_result(x, tmp, part->quoted);
            }
            break;
        }
        case P_CMD: {
            char *s = exec_capture(x->sh, part->cmd);
            if (!failed(x))
                add_result(x, s, part->quoted);
            free(s);
            break;
        }
        }
    }
}

/* ---- brace expansion -------------------------------------------------- */

typedef struct { const Part *part; char c; } Elem;  /* c is set for unquoted text */

static Word *elems_to_word(Arena *a, const Elem *e, size_t n)
{
    Word *w = arena_alloc(a, sizeof *w);
    Part **tail = &w->parts;
    for (size_t i = 0; i < n;) {
        Part *p = arena_alloc(a, sizeof *p);
        if (e[i].part) {
            *p = *e[i++].part;
            p->next = NULL;
        } else {
            size_t j = i;
            while (j < n && !e[j].part)
                j++;
            p->text = arena_alloc(a, j - i + 1);
            for (size_t k = i; k < j; k++)
                p->text[k - i] = e[k].c;
            i = j;
        }
        *tail = p;
        tail = &p->next;
    }
    return w;
}

static bool range_item(const char *s, long *v, int *width)
{
    char *end;
    *v = strtol(s, &end, 10);
    const char *d = s + (*s == '-' || *s == '+');
    *width = d[0] == '0' && d[1] ? (int)strlen(s) : 0;
    return isdigit((unsigned char)*d) && !*end && labs(*v) < 1000000000L;
}

/* Alternatives of {a..b[..step]} appended to `out`; false if not a range. */
static bool brace_range(const char *body, StrVec *out)
{
    char a[32], b[32], step_s[32] = "1";
    const char *p = strstr(body, "..");
    if (!p || (size_t)(p - body) >= sizeof a)
        return false;
    snprintf(a, sizeof a, "%.*s", (int)(p - body), body);
    const char *q = strstr(p + 2, "..");
    size_t bl = q ? (size_t)(q - p - 2) : strlen(p + 2);
    if (bl >= sizeof b || (q && strlen(q + 2) >= sizeof step_s))
        return false;
    snprintf(b, sizeof b, "%.*s", (int)bl, p + 2);
    if (q)
        snprintf(step_s, sizeof step_s, "%s", q + 2);
    long x, y, step;
    int wa, wb, ws_;
    if (!range_item(step_s, &step, &ws_))
        return false;
    step = labs(step);
    if (!step)
        step = 1;
    bool letters = isalpha((unsigned char)a[0]) && !a[1] && isalpha((unsigned char)b[0]) && !b[1];
    if (letters) {
        x = a[0];
        y = b[0];
        wa = wb = 0;
    } else if (!range_item(a, &x, &wa) || !range_item(b, &y, &wb)) {
        return false;
    }
    if (labs(y - x) / step > 200000)
        return false;
    int w = wa > wb ? wa : wb;
    for (long v = x; x <= y ? v <= y : v >= y; v += x <= y ? step : -step) {
        char tmp[40];
        if (letters)
            snprintf(tmp, sizeof tmp, "%c", (char)v);
        else
            snprintf(tmp, sizeof tmp, "%0*ld", w, v);
        sv_push(out, xstrdup(tmp));
    }
    return true;
}

static void brace_expand(Arena *a, const Elem *e, size_t n, Word ***tail, int depth)
{
    for (size_t i = 0; i < n && depth < 32; i++) {
        if (e[i].part || e[i].c != '{')
            continue;
        size_t commas = 0, close = 0;
        int d = 0;
        for (size_t j = i + 1; j < n && !close; j++) {
            if (e[j].part)
                continue;
            if (e[j].c == '{') d++;
            else if (e[j].c == '}' && d-- == 0) close = j;
            else if (e[j].c == ',' && d == 0) commas++;
        }
        if (!close)
            continue;
        StrVec range = {0};
        if (!commas) {
            Buf body = {0};
            bool plain = true;
            for (size_t j = i + 1; j < close; j++) {
                plain = plain && !e[j].part;
                buf_addc(&body, e[j].part ? 0 : e[j].c);
            }
            bool isrange = plain && brace_range(buf_str(&body), &range);
            buf_free(&body);
            if (!isrange)
                continue;
        }
        size_t start = i + 1, k = 0;
        d = 0;
        for (size_t j = i + 1; commas ? j <= close : k < range.n; j++) {
            size_t alt = commas ? j - start : strlen(range.v[k]);
            if (commas) {
                if (e[j].part)
                    continue;
                bool stop = j == close || (e[j].c == ',' && d == 0);
                d += (e[j].c == '{') - (e[j].c == '}');
                if (!stop)
                    continue;
            }
            size_t m = i + alt + (n - close - 1);
            Elem *ne = xmalloc((m + 1) * sizeof *ne);
            memcpy(ne, e, i * sizeof *ne);
            for (size_t t = 0; t < alt; t++)
                ne[i + t] = commas ? e[start + t] : (Elem){.c = range.v[k][t]};
            memcpy(ne + i + alt, e + close + 1, (n - close - 1) * sizeof *ne);
            brace_expand(a, ne, m, tail, depth + 1);
            free(ne);
            start = j + 1;
            k++;
        }
        sv_free(&range);
        return;
    }
    Word *w = elems_to_word(a, e, n);
    **tail = w;
    *tail = &w->next;
}

static bool has_brace(const Word *w)
{
    for (const Part *p = w->parts; p; p = p->next)
        if (p->kind == P_LIT && !p->quoted && strchr(p->text, '{'))
            return true;
    return false;
}

static Word *brace_words(Arena *a, const Word *w)
{
    Elem *e = NULL;
    size_t n = 0, cap = 0;
    for (const Part *p = w->parts; p; p = p->next) {
        size_t len = p->kind == P_LIT && !p->quoted ? strlen(p->text) : 1;
        if (n + len > cap)
            e = xrealloc(e, (cap = (n + len) * 2) * sizeof *e);
        for (size_t i = 0; i < len; i++)
            e[n++] = p->kind == P_LIT && !p->quoted ? (Elem){.c = p->text[i]} : (Elem){.part = p};
    }
    Word *head = NULL, **tail = &head;
    brace_expand(a, e, n, &tail, 0);
    free(e);
    return head;
}

/* ---- public interface ------------------------------------------------- */

static X new_x(Shell *sh, bool split, bool assignment, StrVec *out)
{
    const char *ifs = var_get(sh, "IFS");
    return (X){.sh = sh, .split = split, .assignment = assignment, .out = out,
               .ifs = ifs ? ifs : " \t\n"};
}

static void finish(X *x)
{
    buf_free(&x->text);
    buf_free(&x->mask);
}

/* NAME=value arguments of export & co. behave like assignments. */
static bool looks_like_assignment(const Word *w)
{
    const Part *p = w->parts;
    if (!p || p->kind != P_LIT || p->quoted)
        return false;
    const char *eq = strchr(p->text, '=');
    return eq && is_name(p->text, (size_t)(eq - p->text));
}

bool expand_words(Shell *sh, const Word *list, StrVec *out)
{
    bool decl = false;
    sh->exp_error = false;
    for (const Word *w = list; w; w = w->next) {
        if (decl && looks_like_assignment(w)) {
            char *raw = NULL;
            /* expand the value part only, so that ~ after '=' works */
            const Part *p = w->parts;
            size_t n = (size_t)(strchr(p->text, '=') - p->text) + 1;
            Part rest = *p;
            rest.text = p->text + n;
            Word val = {.parts = *rest.text ? &rest : p->next};
            raw = expand_string(sh, &val, true);
            Buf b = {0};
            buf_add(&b, p->text, n);
            buf_adds(&b, raw);
            free(raw);
            sv_push(out, buf_steal(&b));
        } else {
            Arena *a = NULL;
            const Word *e = w, *stop = w->next;
            if (has_brace(w)) {
                a = arena_new();
                e = brace_words(a, w);
                stop = NULL;
            }
            for (; e != stop; e = e->next) {
                X x = new_x(sh, true, false, out);
                expand_parts(&x, e->parts, false);
                if (!failed(&x))
                    end_field(&x);
                finish(&x);
                if (sh->exp_error || sh->interrupted || sh->aborted)
                    break;
            }
            arena_unref(a);
        }
        if (sh->exp_error || sh->interrupted || sh->aborted)
            return false;
        if (w == list && out->n == 1) {
            static const char *const names[] = {"export", "readonly", "local", "declare", "typeset", "alias"};
            for (size_t i = 0; i < COUNT_OF(names); i++)
                decl = decl || strcmp(out->v[0], names[i]) == 0;
        }
    }
    return true;
}

char *expand_string(Shell *sh, const Word *w, bool assignment)
{
    X x = new_x(sh, false, assignment, NULL);
    expand_parts(&x, w->parts, false);
    char *s = xstrdup(buf_str(&x.text));
    finish(&x);
    return s;
}

char *expand_pattern(Shell *sh, const Word *w, bool regex)
{
    X x = new_x(sh, false, false, NULL);
    expand_parts(&x, w->parts, false);
    char *s = make_pattern(buf_str(&x.text), buf_str(&x.mask), x.text.len, regex);
    finish(&x);
    return s;
}

char *expand_masked(Shell *sh, const Word *list, char **mask)
{
    X x = new_x(sh, false, false, NULL);
    for (const Word *w = list; w; w = w->next) {
        if (w != list)
            add(&x, " ", 1, false);
        expand_parts(&x, w->parts, false);
    }
    size_t n = x.text.len;
    char *s = xstrndup(buf_str(&x.text), n);
    *mask = xmalloc(n + 1);
    if (n)
        memcpy(*mask, x.mask.s, n);
    (*mask)[n] = 0;
    finish(&x);
    return s;
}

/* Field splitting for `read`: at most `max` fields, the last keeps the rest. */
bool ifs_split_read(const char *ifs, const char *line, const char *mask, int max, StrVec *out)
{
#define SEP(i) (!mask[i] && strchr(ifs, line[i]))
#define SPACE(i) (SEP(i) && isspace((unsigned char)line[i]))
    size_t n = strlen(line), i = 0;
    while (i < n && SPACE(i))
        i++;
    while (n > i && SPACE(n - 1))
        n--;
    while (i < n) {
        if ((int)out->n == max - 1) {
            /* one trailing non-space delimiter is dropped if it is the only one */
            size_t e = i;
            while (e < n && !SEP(e))
                e++;
            size_t r = e;
            while (r < n && SPACE(r))
                r++;
            if (r < n && SEP(r))
                r++;
            while (r < n && SPACE(r))
                r++;
            sv_push(out, xstrndup(line + i, r == n ? e - i : n - i));
            return true;
        }
        size_t e = i;
        while (e < n && !SEP(e))
            e++;
        sv_push(out, xstrndup(line + i, e - i));
        i = e;
        while (i < n && SPACE(i))
            i++;
        if (i < n && SEP(i))
            i++;
        while (i < n && SPACE(i))
            i++;
    }
    return true;
#undef SEP
#undef SPACE
}
