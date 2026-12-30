#include "edit.h"

#include <ctype.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "shell.h"          /* builtin_name() */

/* ---- editing ---------------------------------------------------------- */

void ed_free(Editor *e)
{
    buf_free(&e->text);
    free(e->killed);
    free(e->stash);
    *e = (Editor){0};
}

void ed_clear(Editor *e)
{
    e->text.len = 0;
    if (e->text.s)
        e->text.s[0] = '\0';
    e->cur = 0;
    e->browsing = false;
    free(e->stash);
    e->stash = NULL;
}

void ed_set(Editor *e, const char *s)
{
    e->text.len = 0;
    buf_adds(&e->text, s);
    e->cur = e->text.len;
}

static void remove_range(Editor *e, size_t from, size_t to)
{
    memmove(e->text.s + from, e->text.s + to, e->text.len - to + 1);
    e->text.len -= to - from;
    e->cur = from;
}

void ed_insert(Editor *e, const char *s, size_t n)
{
    buf_reserve(&e->text, n);
    memmove(e->text.s + e->cur + n, e->text.s + e->cur, e->text.len - e->cur);
    memcpy(e->text.s + e->cur, s, n);
    e->text.len += n;
    e->text.s[e->text.len] = '\0';
    e->cur += n;
}

/* Start of the character before p, including its combining marks. */
static size_t prev_char(const Editor *e, size_t p)
{
    const char *s = e->text.s;
    while (p > 0) {
        do {
            p--;
        } while (p > 0 && ((unsigned char)s[p] & 0xC0) == 0x80);
        uint32_t c;
        utf8_decode(s + p, e->text.len - p, &c);
        if (c < 0x80 || char_width(c) > 0)
            break;
    }
    return p;
}

static size_t next_char(const Editor *e, size_t p)
{
    const char *s = e->text.s;
    uint32_t c;
    if (p < e->text.len)
        p += (size_t)utf8_decode(s + p, e->text.len - p, &c);
    while (p < e->text.len) {
        int n = utf8_decode(s + p, e->text.len - p, &c);
        if (c < 0x80 || char_width(c) > 0)
            break;
        p += (size_t)n;
    }
    return p;
}

void ed_left(Editor *e) { e->cur = prev_char(e, e->cur); }
void ed_right(Editor *e) { e->cur = next_char(e, e->cur); }

static bool word_char(char c) { return isalnum((unsigned char)c) || c == '_' || ((unsigned char)c & 0x80); }

void ed_word_left(Editor *e)
{
    while (e->cur > 0 && !word_char(e->text.s[e->cur - 1]))
        e->cur--;
    while (e->cur > 0 && word_char(e->text.s[e->cur - 1]))
        e->cur--;
}

void ed_word_right(Editor *e)
{
    while (e->cur < e->text.len && !word_char(e->text.s[e->cur]))
        e->cur++;
    while (e->cur < e->text.len && word_char(e->text.s[e->cur]))
        e->cur++;
}

void ed_backspace(Editor *e)
{
    if (e->cur)
        remove_range(e, prev_char(e, e->cur), e->cur);
}

void ed_delete(Editor *e)
{
    if (e->cur < e->text.len)
        remove_range(e, e->cur, next_char(e, e->cur));
}

static void kill_range(Editor *e, size_t from, size_t to)
{
    if (from == to)
        return;
    free(e->killed);
    e->killed = xstrndup(e->text.s + from, to - from);
    remove_range(e, from, to);
}

void ed_kill_start(Editor *e) { kill_range(e, 0, e->cur); }
void ed_kill_end(Editor *e) { kill_range(e, e->cur, e->text.len); }

void ed_kill_word(Editor *e)            /* blank-separated, like bash's Ctrl+W */
{
    size_t p = e->cur;
    while (p > 0 && isspace((unsigned char)e->text.s[p - 1]))
        p--;
    while (p > 0 && !isspace((unsigned char)e->text.s[p - 1]))
        p--;
    kill_range(e, p, e->cur);
}

void ed_yank(Editor *e)
{
    if (e->killed)
        ed_insert(e, e->killed, strlen(e->killed));
}

void ed_history(Editor *e, History *h, int dir)
{
    uint64_t first, next;
    hist_range(h, &first, &next);
    if (!e->browsing) {
        if (dir > 0 || first == next)
            return;
        free(e->stash);
        e->stash = xstrdup(buf_str(&e->text));
        e->browsing = true;
        e->hist_pos = next;
    }
    if (dir < 0) {
        if (e->hist_pos <= first)
            return;
        e->hist_pos--;
    } else if (++e->hist_pos >= next) {
        ed_set(e, e->stash);
        e->browsing = false;
        return;
    }
    char *s = hist_get(h, e->hist_pos);
    if (s)
        ed_set(e, s);
    free(s);
}

/* ---- completion ------------------------------------------------------- */

#define SPECIAL " \t\n\\'\"`$&|;<>()*?[]{}#~!"

typedef struct {
    size_t start;           /* offset of the word */
    size_t base;            /* offset just after its last '/' */
    char quote;             /* open quote at the cursor, or 0 */
    char *dir, *prefix;     /* unquoted */
    bool command;           /* in command position */
} WordAt;

static WordAt find_word(const char *s, size_t cur)
{
    WordAt w = {.command = true};
    bool in_word = false;
    Buf val = {0};
    size_t val_base = 0;
    for (size_t i = 0; i < cur; i++) {
        char c = s[i];
        if (!w.quote && strchr(" \t\n;&|<>()`", c)) {
            if (in_word)
                w.command = false;      /* a word was completed before this */
            if (strchr(";&|(`\n", c))
                w.command = true;
            else if (c == '<' || c == '>')
                w.command = false;
            in_word = false;
            continue;
        }
        if (!in_word) {
            in_word = true;
            w.start = w.base = i;
            val.len = val_base = 0;
        }
        if (w.quote) {
            if (c == w.quote) {
                w.quote = 0;
                continue;
            }
            if (w.quote == '"' && c == '\\' && i + 1 < cur && strchr("\"\\$`", s[i + 1]))
                c = s[++i];
        } else if (c == '\'' || c == '"') {
            w.quote = c;
            continue;
        } else if (c == '\\' && i + 1 < cur) {
            c = s[++i];
        }
        buf_addc(&val, c);
        if (c == '/') {
            w.base = i + 1;
            val_base = val.len;
        }
    }
    if (!in_word) {
        w.start = w.base = cur;
        val.len = val_base = 0;
    }
    w.dir = xstrndup(buf_str(&val), val_base);
    w.prefix = xstrndup(buf_str(&val) + val_base, val.len - val_base);
    buf_free(&val);
    return w;
}

static char *quote_name(const char *name, char quote)
{
    Buf b = {0};
    for (const char *p = name; *p; p++) {
        if (quote == '"' ? strchr("\"\\$`", *p) != NULL : !quote && strchr(SPECIAL, *p) != NULL)
            buf_addc(&b, '\\');
        buf_addc(&b, *p);
    }
    return buf_steal(&b);
}

static int by_name(const void *a, const void *b)
{
    int c = strcoll(*(char *const *)a, *(char *const *)b);
    return c ? c : strcmp(*(char *const *)a, *(char *const *)b);
}

/* Names in `dir` that start with `prefix`; directories get a trailing '/'. */
static void scan_dir(const char *dir, const char *prefix, bool programs, StrVec *out)
{
    DIR *d = opendir(dir);
    if (!d)
        return;
    size_t n = strlen(prefix);
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *name = e->d_name;
        if (strncmp(name, prefix, n) != 0 || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
            (*name == '.' && *prefix != '.'))
            continue;
        struct stat st;
        bool is_dir = fstatat(dirfd(d), name, &st, 0) == 0 && S_ISDIR(st.st_mode);
        if (programs && (is_dir || faccessat(dirfd(d), name, X_OK, 0) != 0))
            continue;
        Buf b = {0};
        buf_adds(&b, name);
        if (is_dir)
            buf_addc(&b, '/');
        sv_push(out, buf_steal(&b));
    }
    closedir(d);
}

static void sort_unique(StrVec *v)
{
    if (!v->n)
        return;
    qsort(v->v, v->n, sizeof *v->v, by_name);
    size_t k = 1;
    for (size_t i = 1; i < v->n; i++) {
        if (strcmp(v->v[i], v->v[k - 1]) == 0)
            free(v->v[i]);
        else
            v->v[k++] = v->v[i];
    }
    v->n = k;
    v->v[k] = NULL;
}

void complete(const char *text, size_t cur, const char *cwd, const char *home,
              const char *path, Completion *out)
{
    *out = (Completion){0};
    WordAt w = find_word(text, cur);
    out->start = w.start;
    Buf dir = {0};
    const char *rel = w.dir;
    if (rel[0] == '~' && rel[1] == '/' && home && text[w.start] == '~') {
        buf_adds(&dir, home);
        rel++;
    } else if (*rel != '/') {
        buf_adds(&dir, cwd);
        buf_addc(&dir, '/');
    }
    buf_adds(&dir, rel);
    scan_dir(dir.s, w.prefix, false, &out->show);
    buf_free(&dir);
    if (!out->show.n && w.command && !*w.dir && *w.prefix) {
        for (size_t i = 0; builtin_name(i); i++)
            if (strncmp(builtin_name(i), w.prefix, strlen(w.prefix)) == 0)
                sv_push(&out->show, xstrdup(builtin_name(i)));
        for (const char *p = path; p && *p;) {
            size_t n = strcspn(p, ":");
            char *one = xstrndup(p, n);
            if (n)
                scan_dir(one, w.prefix, true, &out->show);
            free(one);
            p += n + (p[n] == ':');
        }
    }
    sort_unique(&out->show);
    if (out->show.n) {
        size_t common = strlen(out->show.v[0]);
        for (size_t i = 1; i < out->show.n; i++) {
            size_t k = 0;
            while (k < common && out->show.v[i][k] == out->show.v[0][k])
                k++;
            common = k;
        }
        while (common && ((unsigned char)out->show.v[0][common] & 0xC0) == 0x80)
            common--;           /* do not cut a character in half */
        for (size_t i = 0; i <= out->show.n; i++) {
            char *name = i < out->show.n ? xstrdup(out->show.v[i]) : xstrndup(out->show.v[0], common);
            char *q = quote_name(name, w.quote);
            Buf b = {0};
            buf_add(&b, text + w.start, w.base - w.start);     /* directory as typed */
            /* an opening quote right before the name is part of the word */
            if (w.quote && w.base == w.start)
                buf_addc(&b, w.quote);
            buf_adds(&b, q);
            if (i < out->show.n) {
                if (name[strlen(name) - 1] != '/') {
                    if (w.quote)
                        buf_addc(&b, w.quote);
                    buf_addc(&b, ' ');
                }
                sv_push(&out->insert, buf_steal(&b));
            } else {
                out->common = buf_steal(&b);
            }
            free(q);
            free(name);
        }
    }
    free(w.dir);
    free(w.prefix);
}

void completion_free(Completion *c)
{
    sv_free(&c->show);
    sv_free(&c->insert);
    free(c->common);
    *c = (Completion){0};
}
