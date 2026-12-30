/*
 * parse.c - recursive-descent parser for the shell language.
 *
 * Characters go straight to a syntax tree. Command substitutions are parsed in
 * place by the same parser, so nesting, quoting and multi-line input fall out
 * naturally: whenever the text ends inside a construct the status is
 * PARSE_INCOMPLETE, which is what drives the interactive `>` prompt.
 */
#include "ast.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DEPTH 200

typedef enum { T_EOF, T_NL, T_WORD, T_OP } TokKind;

typedef struct {
    TokKind kind;
    char op[4];
    Word *word;
    const char *lit;        /* set when the word is one unquoted literal */
    size_t start, end;
    int fd;                 /* explicit fd of a redirection, or -1 */
} Tok;

typedef struct Heredoc {
    struct Heredoc *next;
    Redir *redir;
    char *delim;
    bool quoted, strip;
} Heredoc;

typedef struct {
    Buf src;
    size_t pos;
    Arena *arena;
    const ParseOpts *opts;
    ParseStatus status;
    char err[200];
    size_t err_pos;
    Tok tok;
    bool have;
    int depth;
    Heredoc *pending;
    struct { char name[64]; size_t remain; } alias[16];
    int nalias;
    bool confined;          /* src is temporarily cut short: no splicing */
} P;

static Node *parse_list(P *p, bool toplevel);
static Node *parse_command(P *p);
static bool lex_dollar(P *p, Part ***tail, bool quoted);
static bool lex_backtick(P *p, Part ***tail, bool quoted);

bool is_name(const char *s, size_t n)
{
    if (n == 0 || !(isalpha((unsigned char)s[0]) || s[0] == '_'))
        return false;
    for (size_t i = 1; i < n; i++)
        if (!(isalnum((unsigned char)s[i]) || s[i] == '_'))
            return false;
    return true;
}

/* ---- errors ----------------------------------------------------------- */

static bool ok(const P *p) { return p->status == PARSE_OK; }

static void fail(P *p, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void fail(P *p, const char *fmt, ...)
{
    if (!ok(p))
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->err, sizeof p->err, fmt, ap);
    va_end(ap);
    p->status = PARSE_ERROR;
    p->err_pos = p->pos;
}

static void incomplete(P *p, const char *what)
{
    if (!ok(p))
        return;
    p->status = PARSE_INCOMPLETE;
    p->err_pos = p->src.len;
    if (what)
        snprintf(p->err, sizeof p->err,
                 "syntax error: unexpected end of file while looking for `%s'", what);
    else
        snprintf(p->err, sizeof p->err, "syntax error: unexpected end of file");
}

static void unexpected(P *p, const Tok *t)
{
    if (t->kind == T_EOF) {
        incomplete(p, NULL);
        return;
    }
    int len = (int)(t->end - t->start);
    if (t->kind == T_NL)
        fail(p, "syntax error near unexpected token `newline'");
    else
        fail(p, "syntax error near unexpected token `%.*s'", len > 60 ? 60 : len,
             p->src.s + t->start);
    p->err_pos = t->start;
}

/* ---- characters ------------------------------------------------------- */

static int at(const P *p, size_t off)
{
    return p->pos + off < p->src.len ? (unsigned char)p->src.s[p->pos + off] : -1;
}

/* Skip backslash-newline pairs, which vanish outside single quotes. */
static void join_lines(P *p)
{
    while (at(p, 0) == '\\' && at(p, 1) == '\n') {
        p->pos += 2;
        if (p->pos >= p->src.len && p->opts->interactive)
            incomplete(p, NULL);
    }
}

static bool is_meta(int c)
{
    return c == -1 || c == ' ' || c == '\t' || c == '\n' || c == ';' || c == '&' ||
           c == '|' || c == '<' || c == '>' || c == '(' || c == ')';
}

/* ---- words ------------------------------------------------------------ */

static Part *new_part(P *p, Part ***tail, PartKind kind, bool quoted)
{
    Part *part = arena_alloc(p->arena, sizeof *part);
    part->kind = kind;
    part->quoted = quoted;
    **tail = part;
    *tail = &part->next;
    return part;
}

static void flush_lit(P *p, Part ***tail, Buf *b, bool quoted)
{
    if (b->len) {
        Part *part = new_part(p, tail, P_LIT, quoted);
        part->text = arena_strndup(p->arena, b->s, b->len);
    }
    b->len = 0;
}

static bool enter(P *p)
{
    if (++p->depth > MAX_DEPTH)
        fail(p, "syntax error: nesting too deep");
    return ok(p);
}

/* Body of "..." after the opening quote, up to and including the closing one. */
static void lex_dquote(P *p, Part ***tail)
{
    Buf b = {0};
    Part **start = *tail;
    if (enter(p)) {
        while (ok(p)) {
            int c = at(p, 0);
            if (c == -1) {
                incomplete(p, "\"");
                break;
            }
            if (c == '"') {
                p->pos++;
                break;
            }
            if (c == '\\') {
                int n = at(p, 1);
                if (n == '\n') {
                    if (p->opts->keep_quoted_newline)
                        buf_addc(&b, '\n');
                    p->pos += 2;
                } else if (n == '$' || n == '`' || n == '"' || n == '\\') {
                    buf_addc(&b, (char)n);
                    p->pos += 2;
                } else {
                    buf_addc(&b, '\\');
                    p->pos++;
                }
                continue;
            }
            if (c == '$' || c == '`') {
                flush_lit(p, tail, &b, true);
                if (!(c == '$' ? lex_dollar(p, tail, true) : lex_backtick(p, tail, true)) && ok(p)) {
                    buf_addc(&b, '$');
                    p->pos++;
                }
                continue;
            }
            buf_addc(&b, (char)c);
            p->pos++;
        }
    }
    flush_lit(p, tail, &b, true);
    if (start == *tail)     /* "" still produces an (empty) argument */
        new_part(p, tail, P_LIT, true)->text = arena_strndup(p->arena, "", 0);
    p->depth--;
    buf_free(&b);
}

static void lex_squote(P *p, Part ***tail)
{
    size_t start = ++p->pos;
    const char *end = start <= p->src.len ? memchr(p->src.s + start, '\'', p->src.len - start) : NULL;
    if (!end) {
        incomplete(p, "'");
        return;
    }
    size_t n = (size_t)(end - (p->src.s + start));
    new_part(p, tail, P_LIT, true)->text = arena_strndup(p->arena, p->src.s + start, n);
    p->pos = start + n + 1;
}

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* $'...' with C escapes. */
static void lex_ansi_c(P *p, Part ***tail)
{
    Buf b = {0};
    p->pos += 2;
    for (;;) {
        int c = at(p, 0);
        if (c == -1) {
            incomplete(p, "'");
            break;
        }
        p->pos++;
        if (c == '\'')
            break;
        if (c != '\\') {
            buf_addc(&b, (char)c);
            continue;
        }
        c = at(p, 0);
        if (c == -1)
            continue;
        p->pos++;
        static const char from[] = "abefnrtvE\\'\"?", to[] = "\a\b\033\f\n\r\t\v\033\\'\"?";
        const char *f = strchr(from, c);
        if (f) {
            buf_addc(&b, to[f - from]);
        } else if (c >= '0' && c <= '7') {
            int v = c - '0';
            for (int i = 0; i < 2 && at(p, 0) >= '0' && at(p, 0) <= '7'; i++)
                v = v * 8 + (at(p, 0) - '0'), p->pos++;
            if (v & 0xFF)
                buf_addc(&b, (char)v);
        } else if (c == 'x' || c == 'u' || c == 'U') {
            int max = c == 'x' ? 2 : c == 'u' ? 4 : 8, n = 0;
            uint32_t v = 0;
            while (n < max && hex_digit(at(p, 0)) >= 0)
                v = v * 16 + (uint32_t)hex_digit(at(p, 0)), p->pos++, n++;
            if (!n) {
                buf_addc(&b, '\\');
                buf_addc(&b, (char)c);
            } else if (c == 'x') {
                if (v)
                    buf_addc(&b, (char)v);
            } else if (v && v <= 0x10FFFF) {
                char u[4];
                buf_add(&b, u, (size_t)utf8_encode(v, u));
            }
        } else {
            buf_addc(&b, '\\');
            buf_addc(&b, (char)c);
        }
    }
    new_part(p, tail, P_LIT, true)->text = arena_strndup(p->arena, buf_str(&b), b.len);
    buf_free(&b);
}

/*
 * Shared body of unquoted words and ${..} operands.
 *   stop:   characters that end the word when unquoted ("" = shell metachars)
 *   quoted: operand of an expansion that itself sits inside double quotes
 *   sq:     single quotes are special
 */
static void lex_parts(P *p, Part ***tail, const char *stop, bool quoted, bool sq)
{
    Buf b = {0};
    while (ok(p)) {
        join_lines(p);
        int c = at(p, 0);
        if (*stop ? (c != -1 && strchr(stop, c) != NULL) : is_meta(c))
            break;
        if (c == -1) {
            incomplete(p, "}");
            break;
        }
        if (c == '\\') {
            int n = at(p, 1);
            if (n == -1) {
                buf_addc(&b, '\\');
                p->pos++;
                continue;
            }
            if (quoted && !strchr("$`\"\\}", n)) {
                buf_addc(&b, '\\');
                p->pos++;
                continue;
            }
            flush_lit(p, tail, &b, quoted);
            char s[1] = {(char)n};
            new_part(p, tail, P_LIT, true)->text = arena_strndup(p->arena, s, 1);
            p->pos += 2;
            continue;
        }
        if (c == '\'' && sq) {
            flush_lit(p, tail, &b, quoted);
            lex_squote(p, tail);
            continue;
        }
        if (c == '"') {
            flush_lit(p, tail, &b, quoted);
            p->pos++;
            lex_dquote(p, tail);
            continue;
        }
        if (c == '$' && at(p, 1) == '\'' && sq) {
            flush_lit(p, tail, &b, quoted);
            lex_ansi_c(p, tail);
            continue;
        }
        if (c == '$' && at(p, 1) == '"' && !quoted) {
            p->pos++;
            continue;
        }
        if (c == '$' || c == '`') {
            flush_lit(p, tail, &b, quoted);
            if (!(c == '$' ? lex_dollar(p, tail, quoted) : lex_backtick(p, tail, quoted)) && ok(p)) {
                buf_addc(&b, '$');
                p->pos++;
            }
            continue;
        }
        buf_addc(&b, (char)c);
        p->pos++;
    }
    flush_lit(p, tail, &b, quoted);
    buf_free(&b);
}

/* Text where only $, ` and \ are special: here-doc bodies and arithmetic. */
static Word *lex_plain(P *p, size_t end, bool arith)
{
    Word *w = arena_alloc(p->arena, sizeof *w);
    Part **t = &w->parts, ***tail = &t;
    Buf b = {0};
    size_t saved = p->src.len;
    bool was_confined = p->confined;
    char cut = '\0';
    if (end < saved) {      /* confine nested lexing to this range */
        cut = p->src.s[end];
        p->src.s[end] = '\0';
        p->src.len = end;
        p->confined = true;
    }
    while (ok(p) && p->pos < end) {
        int c = at(p, 0), n = at(p, 1);
        if (c == '\\' && n == '\n') {
            p->pos += 2;
        } else if (c == '\\' && (n == '$' || n == '`' || n == '\\')) {
            buf_addc(&b, (char)n);
            p->pos += 2;
        } else if (c == '$' || c == '`') {
            flush_lit(p, tail, &b, true);
            if (!(c == '$' ? lex_dollar(p, tail, true) : lex_backtick(p, tail, true)) && ok(p)) {
                buf_addc(&b, '$');
                p->pos++;
            }
        } else {
            if (!(arith && c == '"'))
                buf_addc(&b, (char)c);
            p->pos++;
        }
    }
    flush_lit(p, tail, &b, true);
    if (end < saved) {
        p->src.s[end] = cut;
        p->src.len = saved;
        p->confined = was_confined;
        if (p->status == PARSE_INCOMPLETE) {    /* ended inside the range */
            p->status = PARSE_OK;
            fail(p, "syntax error: unterminated expansion");
        }
    }
    buf_free(&b);
    return w;
}

/*
 * Find the `))` closing an arithmetic expression that starts at `from`.
 * Returns 1 and its offset, 0 if a lone `)` closes it first (then `$((` was a
 * command substitution holding a subshell), -1 if the text ends.
 */
static int find_arith_end(P *p, size_t from, size_t *end)
{
    int depth = 0;
    char q = 0;
    for (size_t i = from; i < p->src.len; i++) {
        char c = p->src.s[i];
        if (c == '\\') {
            i++;
        } else if (q) {
            if (c == q)
                q = 0;
        } else if (c == '\'' || c == '"') {
            q = c;
        } else if (c == '(') {
            depth++;
        } else if (c == ')') {
            if (depth-- == 0) {
                if (i + 1 >= p->src.len)
                    return p->opts->interactive ? -1 : 0;
                *end = i;
                return p->src.s[i + 1] == ')';
            }
        }
    }
    return -1;
}

/* Parse "commands )" and leave pos just after the parenthesis. */
static Node *parse_paren_body(P *p)
{
    Heredoc *outer = p->pending;
    p->pending = NULL;
    p->have = false;
    Node *n = NULL;
    if (enter(p)) {
        n = parse_list(p, true);
        if (ok(p)) {
            if (p->tok.kind == T_EOF)
                incomplete(p, ")");
            else if (p->tok.kind != T_OP || strcmp(p->tok.op, ")") != 0)
                unexpected(p, &p->tok);
            else if (p->pending)
                fail(p, "syntax error: here-document inside `)' has no body");
            else
                p->pos = p->tok.end;
        }
    }
    p->depth--;
    p->have = false;
    p->pending = outer;
    return n;
}

static const struct { const char *s; ParamOp op; } param_ops[] = {
    {"##", PO_TRIM_PRE_LONG}, {"#", PO_TRIM_PRE}, {"%%", PO_TRIM_SUF_LONG}, {"%", PO_TRIM_SUF},
    {"//", PO_SUBST_ALL}, {"/#", PO_SUBST_PRE}, {"/%", PO_SUBST_SUF}, {"/", PO_SUBST},
    {"^^", PO_UPPER_ALL}, {"^", PO_UPPER}, {",,", PO_LOWER_ALL}, {",", PO_LOWER},
    {"-", PO_DEFAULT}, {"=", PO_ASSIGN}, {"?", PO_ERROR}, {"+", PO_ALT},
};

static size_t param_name_len(const P *p, size_t from)
{
    const char *s = p->src.s + from;
    size_t left = p->src.len - from, n = 0;
    if (left && isdigit((unsigned char)s[0])) {
        while (n < left && isdigit((unsigned char)s[n]))
            n++;
        return n;
    }
    if (left && s[0] && strchr("@*#?$!-", s[0]))
        return 1;
    while (n < left && (isalnum((unsigned char)s[n]) || s[n] == '_'))
        n++;
    return n;
}

static Word *lex_operand(P *p, const char *stop, bool quoted, bool sq)
{
    Word *w = arena_alloc(p->arena, sizeof *w);
    Part **t = &w->parts;
    if (*stop == '/' && at(p, 0) == '/') {      /* ${x////-}: the pattern is "/" */
        new_part(p, &t, P_LIT, true)->text = arena_strndup(p->arena, "/", 1);
        p->pos++;
    }
    lex_parts(p, &t, stop, quoted, sq);
    return w;
}

/* ${...}, pos on the `$`. */
static void lex_braced(P *p, Part ***tail, bool quoted)
{
    size_t start = p->pos;
    Part *part = new_part(p, tail, P_PARAM, quoted);
    p->pos += 2;
    if (!enter(p))
        return;
    if (at(p, 0) == '#') {
        size_t n = param_name_len(p, p->pos + 1);
        if (n && at(p, 1 + n) == '}') {     /* ${#name} */
            part->op = PO_LENGTH;
            part->text = arena_strndup(p->arena, p->src.s + p->pos + 1, n);
            p->pos += n + 2;
            p->depth--;
            return;
        }
    }
    size_t n = p->pos <= p->src.len ? param_name_len(p, p->pos) : 0;
    if (n) {
        part->text = arena_strndup(p->arena, p->src.s + p->pos, n);
        p->pos += n;
        int c = at(p, 0);
        if (c == '}') {
            p->pos++;
            p->depth--;
            return;
        }
        if (c == ':' && at(p, 1) != -1 && strchr("-=?+", at(p, 1))) {
            part->colon = true;
            p->pos++;
        } else if (c == ':') {
            p->pos++;
            part->op = PO_SUBSTR;
            part->arg = lex_operand(p, ":}", true, false);
            if (at(p, 0) == ':') {
                p->pos++;
                part->arg2 = lex_operand(p, "}", true, false);
            }
        }
        for (size_t i = 0; part->op == PO_NONE && i < COUNT_OF(param_ops); i++) {
            size_t k = strlen(param_ops[i].s);
            if (p->src.len - p->pos < k || memcmp(p->src.s + p->pos, param_ops[i].s, k) != 0)
                continue;
            ParamOp op = part->op = param_ops[i].op;
            p->pos += k;
            if (op == PO_DEFAULT || op == PO_ASSIGN || op == PO_ERROR || op == PO_ALT) {
                part->arg = lex_operand(p, "}", quoted, !quoted);
            } else if (op >= PO_SUBST && op <= PO_SUBST_SUF) {
                part->arg = lex_operand(p, "/}", false, true);
                if (at(p, 0) == '/') {
                    p->pos++;
                    part->arg2 = lex_operand(p, "}", false, true);
                }
            } else {
                part->arg = lex_operand(p, "}", false, true);
            }
        }
        if (part->op != PO_NONE && ok(p) && at(p, 0) == '}') {
            p->pos++;
            p->depth--;
            return;
        }
    }
    p->depth--;
    if (p->pos >= p->src.len) {
        incomplete(p, "}");
    } else {
        size_t e = start;
        while (e < p->src.len && p->src.s[e] != '}' && p->src.s[e] != '\n' && e - start < 60)
            e++;
        fail(p, "%.*s}: bad substitution", (int)(e - start), p->src.s + start);
    }
}

/* Returns false when the `$` is just a literal dollar sign. */
static bool lex_dollar(P *p, Part ***tail, bool quoted)
{
    int c = at(p, 1);
    if (c == '{') {
        lex_braced(p, tail, quoted);
        return true;
    }
    if (c == '(') {
        if (at(p, 2) == '(') {
            size_t end = 0;
            int r = find_arith_end(p, p->pos + 3, &end);
            if (r < 0) {
                incomplete(p, "))");
                return true;
            }
            if (r > 0) {
                if (enter(p)) {
                    Part *part = new_part(p, tail, P_ARITH, quoted);
                    p->pos += 3;
                    part->arg = lex_plain(p, end, true);
                    p->pos = end + 2;
                }
                p->depth--;
                return true;
            }
        }
        Part *part = new_part(p, tail, P_CMD, quoted);
        p->pos += 2;
        Tok saved = p->tok;
        bool have = p->have;
        part->cmd = parse_paren_body(p);
        p->tok = saved;
        p->have = have;
        return true;
    }
    size_t n = p->pos + 1 < p->src.len ? param_name_len(p, p->pos + 1) : 0;
    if (!n)
        return false;
    if (isdigit(c))         /* $12 is ${1}2 */
        n = 1;
    Part *part = new_part(p, tail, P_PARAM, quoted);
    part->text = arena_strndup(p->arena, p->src.s + p->pos + 1, n);
    p->pos += 1 + n;
    return true;
}

static bool lex_backtick(P *p, Part ***tail, bool quoted)
{
    Buf inner = {0};
    size_t i = p->pos + 1;
    for (; i < p->src.len && p->src.s[i] != '`'; i++) {
        char c = p->src.s[i];
        if (c == '\\' && i + 1 < p->src.len) {
            char n = p->src.s[i + 1];
            if (n == '`' || n == '\\' || n == '$' || (quoted && n == '"')) {
                buf_addc(&inner, n);
                i++;
                continue;
            }
        }
        buf_addc(&inner, c);
    }
    if (i >= p->src.len) {
        incomplete(p, "`");
        buf_free(&inner);
        return true;
    }
    p->pos = i + 1;
    if (!enter(p)) {
        buf_free(&inner);
        return true;
    }
    Part *part = new_part(p, tail, P_CMD, quoted);
    ParseOpts opts = *p->opts;
    opts.interactive = false;
    P sub = {.src = inner, .arena = p->arena, .opts = &opts, .depth = p->depth};
    buf_reserve(&sub.src, 1);
    part->cmd = parse_list(&sub, true);
    if (ok(&sub) && sub.tok.kind != T_EOF)
        unexpected(&sub, &sub.tok);
    if (!ok(&sub))
        fail(p, "%s", sub.err);
    p->depth--;
    buf_free(&sub.src);
    return true;
}

/* ---- tokens ----------------------------------------------------------- */

static void read_heredocs(P *p)
{
    /* pos is just past the newline that ends the command line */
    while (p->pending && ok(p)) {
        Heredoc *h = p->pending;
        Buf body = {0};
        bool found = false;
        while (p->pos < p->src.len) {
            const char *line = p->src.s + p->pos;
            const char *nl = memchr(line, '\n', p->src.len - p->pos);
            size_t len = nl ? (size_t)(nl - line) : p->src.len - p->pos;
            p->pos += len + (nl ? 1 : 0);
            if (h->strip)
                while (len && *line == '\t')
                    line++, len--;
            if (len == strlen(h->delim) && memcmp(line, h->delim, len) == 0) {
                found = true;
                break;
            }
            buf_add(&body, line, len);
            buf_addc(&body, '\n');
        }
        if (!found && p->opts->interactive) {
            incomplete(p, h->delim);
            buf_free(&body);
            return;
        }
        if (h->quoted) {
            Word *w = arena_alloc(p->arena, sizeof *w);
            w->parts = arena_alloc(p->arena, sizeof *w->parts);
            w->parts->quoted = true;
            w->parts->text = arena_strndup(p->arena, buf_str(&body), body.len);
            h->redir->target = w;
        } else {
            P sub = {.src = body, .arena = p->arena, .opts = p->opts, .depth = p->depth};
            buf_reserve(&sub.src, 1);
            h->redir->target = lex_plain(&sub, sub.src.len, false);
            body = sub.src;
            if (sub.status != PARSE_OK)
                fail(p, "%s", sub.err);
        }
        buf_free(&body);
        p->pending = h->next;
    }
}

static void next_token(P *p)
{
    Tok *t = &p->tok;
    *t = (Tok){.fd = -1};
    p->have = true;
    for (;;) {
        join_lines(p);
        int c = at(p, 0);
        if (c == ' ' || c == '\t' || c == '\r') {
            p->pos++;
        } else if (c == '#') {
            while (at(p, 0) != -1 && at(p, 0) != '\n')
                p->pos++;
        } else {
            break;
        }
    }
    t->start = p->pos;
    int c = at(p, 0);
    if (c == -1 || !ok(p)) {
        t->kind = T_EOF;
        t->end = p->pos;
        return;
    }
    if (c == '\n') {
        t->kind = T_NL;
        p->pos++;
        read_heredocs(p);
        t->end = p->pos;
        return;
    }
    if (isdigit(c) && (at(p, 1) == '<' || at(p, 1) == '>')) {
        t->fd = c - '0';
        p->pos++;
    }
    static const char *const ops[] = {
        "<<-", "<<<", "&>>", "&&", "||", ";;", "|&", "<<", ">>", ">&", "<&", "<>", ">|", "&>",
        ";", "&", "|", "(", ")", "<", ">",
    };
    for (size_t i = 0; i < COUNT_OF(ops); i++) {
        size_t n = strlen(ops[i]);
        if (p->src.len - p->pos >= n && memcmp(p->src.s + p->pos, ops[i], n) == 0) {
            t->kind = T_OP;
            memcpy(t->op, ops[i], n + 1);
            p->pos += n;
            t->end = p->pos;
            return;
        }
    }
    t->kind = T_WORD;
    Word *w = arena_alloc(p->arena, sizeof *w);
    Part **tail = &w->parts;
    size_t before = p->pos;
    Tok saved = *t;         /* nested substitutions reuse p->tok */
    lex_parts(p, &tail, "", false, true);
    p->tok = saved;
    p->have = true;
    if (ok(p) && p->pos == before)
        fail(p, "syntax error near unexpected character `%c'", c);
    t->word = w;
    t->end = p->pos;
    if (w->parts && !w->parts->next && w->parts->kind == P_LIT && !w->parts->quoted)
        t->lit = w->parts->text;
}

static Tok *peek(P *p)
{
    if (!p->have)
        next_token(p);
    return &p->tok;
}

static void take(P *p) { p->have = false; }

static bool peek_op(P *p, const char *op)
{
    Tok *t = peek(p);
    return ok(p) && t->kind == T_OP && strcmp(t->op, op) == 0;
}

static bool peek_kw(P *p, const char *kw)
{
    Tok *t = peek(p);
    return ok(p) && t->kind == T_WORD && t->lit && strcmp(t->lit, kw) == 0;
}

static void expect_kw(P *p, const char *kw)
{
    if (peek_kw(p, kw)) {
        take(p);
    } else if (ok(p)) {
        if (peek(p)->kind == T_EOF)
            incomplete(p, kw);
        else
            unexpected(p, peek(p));
    }
}

static void skip_newlines(P *p)
{
    while (ok(p) && peek(p)->kind == T_NL)
        take(p);
}

/* ---- grammar ---------------------------------------------------------- */

static Node *new_node(P *p, NodeKind kind)
{
    Node *n = arena_alloc(p->arena, sizeof *n);
    n->kind = kind;
    return n;
}

static char *slice(P *p, size_t from, size_t to)
{
    while (from < to && isspace((unsigned char)p->src.s[from]))
        from++;
    while (to > from && isspace((unsigned char)p->src.s[to - 1]))
        to--;
    return arena_strndup(p->arena, p->src.s + from, to - from);
}

/* Offset where the last consumed token ended. */
static size_t here(P *p) { return p->have ? p->tok.start : p->pos; }

static bool is_redir(const Tok *t)
{
    return t->kind == T_OP && (t->op[0] == '<' || t->op[0] == '>' ||
                               (t->op[0] == '&' && t->op[1] == '>'));
}

static bool word_is_quoted(const Word *w)
{
    for (const Part *q = w->parts; q; q = q->next)
        if (q->quoted)
            return true;
    return false;
}

static char *word_flat(P *p, const Word *w)
{
    Buf b = {0};
    for (const Part *q = w->parts; q; q = q->next) {
        if (q->kind == P_PARAM)
            buf_addc(&b, '$');
        if (q->text)
            buf_adds(&b, q->text);
    }
    char *s = arena_strndup(p->arena, buf_str(&b), b.len);
    buf_free(&b);
    return s;
}

static void parse_redir(P *p, Redir ***tail)
{
    static const struct { const char *s; RedirOp op; int fd; } map[] = {
        {"<", R_IN, 0}, {">", R_OUT, 1}, {">|", R_OUT, 1}, {">>", R_APPEND, 1}, {"<>", R_RDWR, 0},
        {"<&", R_DUP, 0}, {">&", R_DUP, 1}, {"&>", R_OUTERR, 1}, {"&>>", R_APPERR, 1},
        {"<<", R_HEREDOC, 0}, {"<<-", R_HEREDOC, 0}, {"<<<", R_HERESTR, 0},
    };
    Tok t = *peek(p);
    Redir *r = arena_alloc(p->arena, sizeof *r);
    for (size_t i = 0; i < COUNT_OF(map); i++) {
        if (strcmp(map[i].s, t.op) == 0) {
            r->op = map[i].op;
            r->fd = t.fd >= 0 ? t.fd : map[i].fd;
        }
    }
    take(p);
    Tok *w = peek(p);
    if (!ok(p))
        return;
    if (w->kind != T_WORD) {
        if (w->kind == T_EOF)
            fail(p, "syntax error near unexpected token `newline'");
        else
            unexpected(p, w);
        return;
    }
    if (r->op == R_HEREDOC) {
        Heredoc *h = arena_alloc(p->arena, sizeof *h), **q = &p->pending;
        h->redir = r;
        h->strip = strcmp(t.op, "<<-") == 0;
        h->quoted = word_is_quoted(w->word);
        h->delim = word_flat(p, w->word);
        while (*q)
            q = &(*q)->next;
        *q = h;
    } else {
        r->target = w->word;
    }
    take(p);
    **tail = r;
    *tail = &r->next;
}

static void parse_redirs(P *p, Node *n)
{
    Redir **tail = &n->redirs;
    while (*tail)
        tail = &(*tail)->next;
    while (ok(p) && is_redir(peek(p)))
        parse_redir(p, &tail);
}

/* Split NAME=value / NAME+=value off an assignment word. */
static Assign *as_assign(P *p, Word *w)
{
    Part *f = w->parts;
    if (!f || f->kind != P_LIT || f->quoted)
        return NULL;
    char *eq = strchr(f->text, '=');
    if (!eq)
        return NULL;
    size_t n = (size_t)(eq - f->text);
    bool append = n > 0 && f->text[n - 1] == '+';
    if (!is_name(f->text, n - append))
        return NULL;
    Assign *a = arena_alloc(p->arena, sizeof *a);
    a->name = arena_strndup(p->arena, f->text, n - append);
    a->append = append;
    a->value = arena_alloc(p->arena, sizeof *a->value);
    if (eq[1]) {
        Part *rest = arena_alloc(p->arena, sizeof *rest);
        *rest = *f;
        rest->text = eq + 1;
        a->value->parts = rest;
    } else {
        a->value->parts = f->next;
    }
    return a;
}

/* Replace an alias in command position by splicing its text into the source. */
static bool try_alias(P *p)
{
    Tok *t = peek(p);
    if (!ok(p) || !p->opts->alias || p->confined || t->kind != T_WORD || !t->lit)
        return false;
    size_t remain = p->src.len - t->end;
    while (p->nalias && remain < p->alias[p->nalias - 1].remain)
        p->nalias--;
    for (int i = 0; i < p->nalias; i++)
        if (strcmp(p->alias[i].name, t->lit) == 0)
            return false;
    const char *val = p->opts->alias(p->opts->alias_ctx, t->lit);
    if (!val || p->nalias >= (int)COUNT_OF(p->alias) ||
        strlen(t->lit) >= sizeof p->alias[0].name)
        return false;
    strcpy(p->alias[p->nalias].name, t->lit);
    p->alias[p->nalias++].remain = remain;
    Buf b = {0};
    buf_add(&b, p->src.s, t->start);
    buf_adds(&b, val);
    buf_add(&b, p->src.s + t->end, remain);
    buf_free(&p->src);
    p->src = b;
    p->pos = t->start;
    p->have = false;
    return true;
}

static Node *parse_simple(P *p)
{
    Node *n = new_node(p, N_SIMPLE);
    Assign **at_ = &n->assigns;
    Word **wt = &n->words;
    Redir **rt = &n->redirs;
    size_t start = here(p);
    while (ok(p)) {
        if (!n->words)
            while (try_alias(p)) { }
        Tok *t = peek(p);
        if (!ok(p))
            break;
        if (is_redir(t)) {
            parse_redir(p, &rt);
            continue;
        }
        if (t->kind != T_WORD)
            break;
        Assign *a = n->words ? NULL : as_assign(p, t->word);
        if (a) {
            *at_ = a;
            at_ = &a->next;
            take(p);
            if (!a->value->parts && at(p, 0) == '(')
                fail(p, "syntax error: arrays are not supported");
            continue;
        }
        *wt = t->word;
        wt = &t->word->next;
        const char *lit = t->lit;
        take(p);
        if (n->words && !n->words->next && lit && !n->assigns && !n->redirs && peek_op(p, "(")) {
            take(p);
            if (!peek_op(p, ")")) {
                unexpected(p, peek(p));
                break;
            }
            take(p);
            skip_newlines(p);
            Node *f = new_node(p, N_FUNC);
            f->name = arena_strndup(p->arena, lit, strlen(lit));
            f->a = parse_command(p);
            if (ok(p) && f->a->kind == N_SIMPLE)
                fail(p, "syntax error: function body must be a compound command");
            return f;
        }
    }
    if (ok(p) && !n->words && !n->assigns && !n->redirs)
        unexpected(p, peek(p));
    n->text = slice(p, start, here(p) < start ? start : here(p));
    return n;
}

static Node *parse_if(P *p)
{
    Node *n = new_node(p, N_IF);
    n->a = parse_list(p, false);
    expect_kw(p, "then");
    n->b = parse_list(p, false);
    if (peek_kw(p, "elif")) {
        take(p);
        if (enter(p))
            n->c = parse_if(p);
        p->depth--;
        return n;
    }
    if (peek_kw(p, "else")) {
        take(p);
        n->c = parse_list(p, false);
    }
    expect_kw(p, "fi");
    return n;
}

static Node *parse_do_group(P *p)
{
    skip_newlines(p);
    if (peek_kw(p, "{")) {
        take(p);
        Node *body = parse_list(p, false);
        expect_kw(p, "}");
        return body;
    }
    expect_kw(p, "do");
    Node *body = parse_list(p, false);
    expect_kw(p, "done");
    return body;
}

static Word *arith_word(P *p, size_t from, size_t to)
{
    p->pos = from;
    return lex_plain(p, to, true);
}

/* `((` has been recognised at tok.start; returns the end of the expression. */
static bool arith_span(P *p, size_t *from, size_t *to)
{
    *from = p->tok.start + 2;
    int r = find_arith_end(p, *from, to);
    if (r < 0)
        incomplete(p, "))");
    return r > 0;
}

static Node *parse_for(P *p)
{
    if (peek_op(p, "(") && p->src.s[p->tok.end] == '(') {
        size_t from, to;
        if (!arith_span(p, &from, &to)) {
            fail(p, "syntax error in for ((...))");
            return NULL;
        }
        Node *n = new_node(p, N_CFOR);
        size_t s = from;
        for (int i = 0; i < 3 && ok(p); i++) {
            size_t e = s;
            while (e < to && p->src.s[e] != ';')
                e++;
            if ((i < 2) != (e < to)) {
                fail(p, "syntax error: expected `;' in for ((...))");
                return NULL;
            }
            n->expr[i] = arith_word(p, s, e);
            s = e + 1;
        }
        p->pos = to + 2;
        take(p);
        if (peek_op(p, ";"))
            take(p);
        n->a = parse_do_group(p);
        return n;
    }
    Tok *t = peek(p);
    if (!ok(p))
        return NULL;
    if (t->kind != T_WORD || !t->lit || !is_name(t->lit, strlen(t->lit))) {
        if (t->kind == T_WORD)
            fail(p, "`%.*s': not a valid identifier", (int)(t->end - t->start), p->src.s + t->start);
        else
            unexpected(p, t);
        return NULL;
    }
    Node *n = new_node(p, N_FOR);
    n->name = arena_strndup(p->arena, t->lit, strlen(t->lit));
    take(p);
    skip_newlines(p);
    if (peek_kw(p, "in")) {
        take(p);
        n->has_in = true;
        Word **tail = &n->words;
        while (ok(p) && peek(p)->kind == T_WORD) {
            *tail = p->tok.word;
            tail = &p->tok.word->next;
            take(p);
        }
        if (peek_op(p, ";"))
            take(p);
        else if (ok(p) && peek(p)->kind != T_NL)
            unexpected(p, peek(p));
    } else if (peek_op(p, ";")) {
        take(p);
    }
    n->a = parse_do_group(p);
    return n;
}

static Node *parse_case(P *p)
{
    Node *n = new_node(p, N_CASE);
    Tok *t = peek(p);
    if (!ok(p))
        return n;
    if (t->kind != T_WORD) {
        unexpected(p, t);
        return n;
    }
    n->words = t->word;
    take(p);
    skip_newlines(p);
    expect_kw(p, "in");
    skip_newlines(p);
    CaseItem **tail = &n->items;
    while (ok(p) && !peek_kw(p, "esac")) {
        CaseItem *it = arena_alloc(p->arena, sizeof *it);
        if (peek_op(p, "("))
            take(p);
        Word **wt = &it->patterns;
        for (;;) {
            t = peek(p);
            if (!ok(p))
                return n;
            if (t->kind != T_WORD) {
                unexpected(p, t);
                return n;
            }
            *wt = t->word;
            wt = &t->word->next;
            take(p);
            if (!peek_op(p, "|"))
                break;
            take(p);
        }
        if (!peek_op(p, ")")) {
            unexpected(p, peek(p));
            return n;
        }
        take(p);
        it->body = parse_list(p, true);
        *tail = it;
        tail = &it->next;
        if (peek_op(p, ";;"))
            take(p);
        else
            break;
        skip_newlines(p);
    }
    expect_kw(p, "esac");
    return n;
}

/* ---- [[ ... ]] -------------------------------------------------------- */

static Cond *cond_or(P *p);

static Cond *new_cond(P *p, int kind, Cond *l, Cond *r)
{
    Cond *c = arena_alloc(p->arena, sizeof *c);
    c->kind = kind;
    c->l = l;
    c->r = r;
    return c;
}

/* Right operand of =~ : a raw word in which ( ) | < > are ordinary. */
static Word *cond_regex(P *p)
{
    while (at(p, 0) == ' ' || at(p, 0) == '\t')
        p->pos++;
    Word *w = arena_alloc(p->arena, sizeof *w);
    Part **tail = &w->parts;
    int depth = 0;
    for (;;) {
        lex_parts(p, &tail, " \t\n()", false, true);
        int c = at(p, 0);
        if (!ok(p) || (c != '(' && c != ')') || (c == ')' && depth == 0))
            break;
        depth += c == '(' ? 1 : -1;
        Buf b = {0};
        buf_addc(&b, (char)c);
        flush_lit(p, &(Part **){tail}, &b, false);
        while (*tail)
            tail = &(*tail)->next;
        buf_free(&b);
        p->pos++;
    }
    p->have = false;
    if (ok(p) && !w->parts)
        fail(p, "syntax error in conditional expression");
    return w;
}

static Cond *cond_primary(P *p)
{
    skip_newlines(p);
    Cond *c = NULL;
    if (!enter(p)) {
        p->depth--;
        return NULL;
    }
    if (peek_op(p, "(")) {
        take(p);
        c = cond_or(p);
        skip_newlines(p);
        if (peek_op(p, ")"))
            take(p);
        else
            unexpected(p, peek(p));
        p->depth--;
        return c;
    }
    if (peek_kw(p, "!")) {
        take(p);
        c = new_cond(p, C_NOT, cond_primary(p), NULL);
        p->depth--;
        return c;
    }
    p->depth--;
    Tok *t = peek(p);
    if (!ok(p))
        return NULL;
    if (t->kind != T_WORD || peek_kw(p, "]]")) {
        unexpected(p, t);
        return NULL;
    }
    Word *w = t->word;
    const char *lit = t->lit;
    take(p);
    t = peek(p);
    if (!ok(p))
        return NULL;
    if (lit && lit[0] == '-' && lit[1] && !lit[2] && strchr("abcdefghknprstuwxzLSOGNv", lit[1]) &&
        t->kind == T_WORD && !peek_kw(p, "]]")) {
        c = new_cond(p, C_UNARY, NULL, NULL);
        c->op = arena_strndup(p->arena, lit, 2);
        c->a = t->word;
        take(p);
        return c;
    }
    c = new_cond(p, C_BINARY, NULL, NULL);
    c->a = w;
    const char *op = NULL;
    static const char *const bin[] = {"=", "==", "!=", "=~", "-eq", "-ne", "-lt", "-le",
                                      "-gt", "-ge", "-nt", "-ot", "-ef"};
    if (t->kind == T_OP && (!strcmp(t->op, "<") || !strcmp(t->op, ">")) && t->fd < 0)
        op = t->op;
    for (size_t i = 0; t->lit && i < COUNT_OF(bin); i++)
        if (strcmp(bin[i], t->lit) == 0)
            op = bin[i];
    if (!op) {              /* lone word: true when non-empty */
        c->kind = C_UNARY;
        c->op = "-n";
        return c;
    }
    c->op = arena_strndup(p->arena, op, strlen(op));
    take(p);
    if (strcmp(op, "=~") == 0) {
        c->b = cond_regex(p);
        return c;
    }
    t = peek(p);
    if (ok(p) && t->kind != T_WORD)
        unexpected(p, t);
    if (ok(p)) {
        c->b = t->word;
        take(p);
    }
    return c;
}

static Cond *cond_and(P *p)
{
    Cond *l = cond_primary(p);
    for (;;) {
        skip_newlines(p);
        if (!peek_op(p, "&&"))
            return l;
        take(p);
        l = new_cond(p, C_AND, l, cond_primary(p));
    }
}

static Cond *cond_or(P *p)
{
    Cond *l = cond_and(p);
    while (peek_op(p, "||")) {
        take(p);
        l = new_cond(p, C_OR, l, cond_and(p));
    }
    return l;
}

/* ---- commands --------------------------------------------------------- */

static Node *parse_command_inner(P *p)
{
    Node *n = NULL;
    while (try_alias(p)) { }
    Tok *t = peek(p);
    if (!ok(p))
        return NULL;
    size_t start = t->start;
    if (t->kind == T_OP && strcmp(t->op, "(") == 0) {
        size_t from, to = 0;
        if (at(p, 0) == '(' && arith_span(p, &from, &to)) {
            n = new_node(p, N_ARITH);
            n->expr[0] = arith_word(p, from, to);
            p->pos = to + 2;
            take(p);
        } else if (ok(p)) {
            p->pos = t->end;
            n = new_node(p, N_SUBSHELL);
            n->a = parse_paren_body(p);
            if (ok(p) && !n->a)
                fail(p, "syntax error near unexpected token `)'");
        }
    } else if (t->kind == T_WORD && t->lit) {
        const char *k = t->lit;
        if (strcmp(k, "{") == 0) {
            take(p);
            n = new_node(p, N_BRACE);
            n->a = parse_list(p, false);
            expect_kw(p, "}");
        } else if (strcmp(k, "if") == 0) {
            take(p);
            n = parse_if(p);
        } else if (strcmp(k, "while") == 0 || strcmp(k, "until") == 0) {
            n = new_node(p, *k == 'w' ? N_WHILE : N_UNTIL);
            take(p);
            n->a = parse_list(p, false);
            n->b = parse_do_group(p);
        } else if (strcmp(k, "for") == 0) {
            take(p);
            n = parse_for(p);
        } else if (strcmp(k, "case") == 0) {
            take(p);
            n = parse_case(p);
        } else if (strcmp(k, "[[") == 0) {
            take(p);
            n = new_node(p, N_COND);
            n->cond = cond_or(p);
            skip_newlines(p);
            expect_kw(p, "]]");
        } else if (strcmp(k, "function") == 0) {
            take(p);
            n = new_node(p, N_FUNC);
            t = peek(p);
            if (ok(p) && (t->kind != T_WORD || !t->lit))
                unexpected(p, t);
            if (ok(p)) {
                n->name = arena_strndup(p->arena, t->lit, strlen(t->lit));
                take(p);
                if (peek_op(p, "(")) {
                    take(p);
                    if (peek_op(p, ")"))
                        take(p);
                    else
                        unexpected(p, peek(p));
                }
                skip_newlines(p);
                n->a = parse_command(p);
                if (ok(p) && n->a->kind == N_SIMPLE)
                    fail(p, "syntax error: function body must be a compound command");
            }
        }
    }
    if (n && ok(p)) {
        if (n->kind != N_FUNC)
            parse_redirs(p, n);
        n->text = slice(p, start, here(p) < start ? start : here(p));
    } else if (!n && ok(p)) {
        n = parse_simple(p);
    }
    return n;
}

static Node *parse_command(P *p)
{
    Node *n = NULL;
    if (enter(p))
        n = parse_command_inner(p);
    p->depth--;
    if (!n)
        n = new_node(p, N_SIMPLE);
    return n;
}

static Node *parse_pipeline(P *p)
{
    while (try_alias(p)) { }
    size_t start = peek(p)->start;
    bool negate = false, timed = false;
    for (;;) {
        if (peek_kw(p, "!"))
            negate = !negate;
        else if (!timed && peek_kw(p, "time"))
            timed = true;
        else
            break;
        take(p);
    }
    if (timed && ok(p) && (peek(p)->kind == T_NL || peek(p)->kind == T_EOF || peek_op(p, ";"))) {
        Node *n = new_node(p, N_PIPE);      /* bare `time` */
        n->timed = true;
        return n;
    }
    Node *first = parse_command(p);
    if (!ok(p) || (!negate && !timed && !peek_op(p, "|") && !peek_op(p, "|&")))
        return first;
    Node *pipe = new_node(p, N_PIPE);
    pipe->negate = negate;
    pipe->timed = timed;
    pipe->a = first;
    pipe->count = 1;
    Node *last = first;
    while (peek_op(p, "|") || peek_op(p, "|&")) {
        if (p->tok.op[1] == '&') {
            Redir *r = arena_alloc(p->arena, sizeof *r), **q = &last->redirs;
            r->op = R_DUP;
            r->fd = 2;
            r->target = arena_alloc(p->arena, sizeof *r->target);
            r->target->parts = arena_alloc(p->arena, sizeof *r->target->parts);
            r->target->parts->text = arena_strndup(p->arena, "1", 1);
            while (*q)
                q = &(*q)->next;
            *q = r;
        }
        take(p);
        skip_newlines(p);
        last->next = parse_command(p);
        if (!ok(p))
            return pipe;
        last = last->next;
        pipe->count++;
    }
    pipe->text = slice(p, start, here(p) < start ? start : here(p));
    return pipe;
}

static Node *parse_and_or(P *p)
{
    size_t start = peek(p)->start;
    Node *l = parse_pipeline(p);
    while (peek_op(p, "&&") || peek_op(p, "||")) {
        Node *n = new_node(p, p->tok.op[0] == '&' ? N_AND : N_OR);
        take(p);
        skip_newlines(p);
        n->a = l;
        n->b = parse_pipeline(p);
        n->text = slice(p, start, here(p) < start ? start : here(p));
        l = n;
    }
    return l;
}

static bool at_list_end(P *p)
{
    static const char *const closers[] = {"then", "do", "done", "fi", "elif", "else", "esac", "}"};
    Tok *t = peek(p);
    if (!ok(p) || t->kind == T_EOF)
        return true;
    if (t->kind == T_OP)
        return strcmp(t->op, ")") == 0 || strcmp(t->op, ";;") == 0;
    for (size_t i = 0; t->lit && i < COUNT_OF(closers); i++)
        if (strcmp(t->lit, closers[i]) == 0)
            return true;
    return false;
}

/* Commands up to a closing token, which is left for the caller to check. */
static Node *parse_list(P *p, bool may_be_empty)
{
    Node *head = NULL, **tail = &head;
    int count = 0;
    for (;;) {
        skip_newlines(p);
        if (at_list_end(p))
            break;
        Node *n = parse_and_or(p);
        if (!ok(p))
            return NULL;
        if (peek_op(p, "&")) {
            Node *bg = new_node(p, N_BG);
            bg->a = n;
            bg->text = n->text;
            n = bg;
            take(p);
        } else if (peek_op(p, ";")) {
            take(p);
        } else if (ok(p) && p->tok.kind != T_NL && !at_list_end(p)) {
            unexpected(p, &p->tok);
        }
        if (!ok(p))
            return NULL;
        *tail = n;
        tail = &n->next;
        count++;
    }
    if (!ok(p))
        return NULL;
    if (!count) {
        if (!may_be_empty)
            unexpected(p, peek(p));
        return NULL;
    }
    if (count == 1)
        return head;
    Node *seq = new_node(p, N_SEQ);
    seq->a = head;
    seq->text = head->text;
    return seq;
}

void sh_parse(const char *src, const ParseOpts *opts, ParseResult *out)
{
    P p = {.arena = arena_new(), .opts = opts};
    buf_adds(&p.src, src);
    memset(out, 0, sizeof *out);
    out->node = parse_list(&p, true);
    if (ok(&p) && p.tok.kind != T_EOF)
        unexpected(&p, &p.tok);
    if (ok(&p) && p.pending) {      /* `cat <<EOF` with no line after it */
        if (opts->interactive) {
            incomplete(&p, p.pending->delim);
        } else {
            read_heredocs(&p);
        }
    }
    out->status = p.status;
    out->arena = p.arena;
    if (p.status != PARSE_OK) {
        out->node = NULL;
        out->line = 1;
        for (size_t i = 0; i < p.err_pos && i < p.src.len; i++)
            out->line += p.src.s[i] == '\n';
        memcpy(out->err, p.err, sizeof out->err);
    }
    buf_free(&p.src);
}
