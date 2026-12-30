#include "config.h"

#include <X11/keysym.h>     /* key constants only: no X11 calls are made here */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

static const struct { const char *name, *key, *help; } actions[ACT_COUNT] = {
    [ACT_COPY] = {"copy", "ctrl+shift+c", "copy the selection"},
    [ACT_PASTE] = {"paste", "ctrl+shift+v", "paste the clipboard"},
    [ACT_NEW_TAB] = {"new-tab", "ctrl+shift+t", "open a tab"},
    [ACT_CLOSE_TAB] = {"close-tab", "ctrl+shift+w", "close the tab"},
    [ACT_NEXT_TAB] = {"next-tab", "ctrl+pagedown", "switch to the next tab"},
    [ACT_PREV_TAB] = {"prev-tab", "ctrl+pageup", "switch to the previous tab"},
    [ACT_SCROLL_UP] = {"scroll-up", "shift+pageup", "scroll back one page"},
    [ACT_SCROLL_DOWN] = {"scroll-down", "shift+pagedown", "scroll forward one page"},
    [ACT_FONT_BIGGER] = {"font-bigger", "ctrl+plus", "increase the font size"},
    [ACT_FONT_SMALLER] = {"font-smaller", "ctrl+minus", "decrease the font size"},
    [ACT_FONT_RESET] = {"font-reset", "ctrl+0", "restore the font size"},
    [ACT_INTERRUPT] = {"interrupt", "ctrl+c", "interrupt the command (SIGINT)"},
    [ACT_SUSPEND] = {"suspend", "ctrl+z", "suspend the command (SIGTSTP)"},
    [ACT_QUIT] = {"quit", "ctrl+backslash", "quit the command (SIGQUIT)"},
    [ACT_LEFT] = {"cursor-left", "left", "move left"},
    [ACT_RIGHT] = {"cursor-right", "right", "move right"},
    [ACT_LINE_START] = {"line-start", "ctrl+a", "move to the start of the line"},
    [ACT_LINE_END] = {"line-end", "ctrl+e", "move to the end of the line"},
    [ACT_WORD_LEFT] = {"word-left", "ctrl+left", "move one word left"},
    [ACT_WORD_RIGHT] = {"word-right", "ctrl+right", "move one word right"},
    [ACT_HIST_PREV] = {"history-prev", "up", "previous command"},
    [ACT_HIST_NEXT] = {"history-next", "down", "next command"},
    [ACT_KILL_START] = {"kill-to-start", "ctrl+u", "delete to the start of the line"},
    [ACT_KILL_END] = {"kill-to-end", "ctrl+k", "delete to the end of the line"},
    [ACT_DELETE_WORD] = {"delete-word", "ctrl+w", "delete the previous word"},
    [ACT_YANK] = {"yank", "ctrl+y", "insert the text deleted last"},
    [ACT_CLEAR] = {"clear-screen", "ctrl+l", "clear the screen"},
    [ACT_EOF] = {"eof", "ctrl+d", "close the tab / send end-of-file"},
    [ACT_SEARCH] = {"search-history", "ctrl+r", "search the history"},
    [ACT_COMPLETE] = {"complete", "tab", "complete a file name"},
};

static const struct { const char *name; unsigned long sym; } keynames[] = {
    {"left", XK_Left}, {"right", XK_Right}, {"up", XK_Up}, {"down", XK_Down},
    {"home", XK_Home}, {"end", XK_End}, {"pageup", XK_Prior}, {"pagedown", XK_Next},
    {"insert", XK_Insert}, {"delete", XK_Delete}, {"backspace", XK_BackSpace},
    {"tab", XK_Tab}, {"enter", XK_Return}, {"return", XK_Return}, {"escape", XK_Escape},
    {"space", XK_space}, {"plus", XK_plus}, {"minus", XK_minus}, {"backslash", XK_backslash},
    {"f1", XK_F1}, {"f2", XK_F2}, {"f3", XK_F3}, {"f4", XK_F4}, {"f5", XK_F5}, {"f6", XK_F6},
    {"f7", XK_F7}, {"f8", XK_F8}, {"f9", XK_F9}, {"f10", XK_F10}, {"f11", XK_F11}, {"f12", XK_F12},
};

const char *action_name(Action a) { return actions[a].name; }
const char *action_help(Action a) { return actions[a].help; }

int action_find(const char *name)
{
    for (int i = 0; i < ACT_COUNT; i++)
        if (strcasecmp(actions[i].name, name) == 0)
            return i;
    return -1;
}

KeyCombo action_default(Action a)
{
    KeyCombo k = {0};
    key_parse(actions[a].key, &k, NULL);
    return k;
}

/* ---- keys ------------------------------------------------------------- */

/*
 * Letters are stored in lower case and keep Shift as a modifier. For other
 * printable keys Shift is already part of the symbol ('+' is Shift and '='),
 * so it is dropped.
 */
KeyCombo key_normalize(unsigned mods, unsigned long sym)
{
    if (sym >= XK_A && sym <= XK_Z)
        sym += XK_a - XK_A;
    else if (sym == XK_ISO_Left_Tab)
        sym = XK_Tab;
    else if (sym == XK_KP_Enter)
        sym = XK_Return;
    else if (sym == XK_KP_Add)
        sym = XK_plus;
    else if (sym == XK_KP_Subtract)
        sym = XK_minus;
    if (sym > XK_space && sym < 0x7F && !(sym >= XK_a && sym <= XK_z))
        mods &= ~MOD_SHIFT;
    return (KeyCombo){mods, sym};
}

bool key_parse(const char *spec, KeyCombo *out, const char **why)
{
    const char *dummy;
    if (!why)
        why = &dummy;
    unsigned mods = 0;
    char part[32];
    const char *p = spec;
    for (;;) {
        size_t n = strcspn(p, "+");
        if (n == 0 || n >= sizeof part) {
            *why = "invalid key name";
            return false;
        }
        memcpy(part, p, n);
        part[n] = '\0';
        p += n;
        if (!*p)
            break;
        p++;
        if (strcasecmp(part, "ctrl") == 0 || strcasecmp(part, "control") == 0)
            mods |= MOD_CTRL;
        else if (strcasecmp(part, "alt") == 0)
            mods |= MOD_ALT;
        else if (strcasecmp(part, "shift") == 0)
            mods |= MOD_SHIFT;
        else {
            *why = "unknown modifier";
            return false;
        }
    }
    unsigned long sym = 0;
    if (!part[1] && isgraph((unsigned char)part[0]))
        sym = (unsigned char)part[0];
    for (size_t i = 0; !sym && i < COUNT_OF(keynames); i++)
        if (strcasecmp(keynames[i].name, part) == 0)
            sym = keynames[i].sym;
    if (!sym) {
        *why = "unknown key";
        return false;
    }
    KeyCombo k = key_normalize(mods, sym);
    if (!(k.mods & (MOD_CTRL | MOD_ALT)) && k.key < 0x7F) {
        *why = "a printable key needs ctrl or alt";
        return false;
    }
    if (!k.mods && (k.key == XK_Return || k.key == XK_BackSpace)) {
        *why = "this key cannot be rebound";
        return false;
    }
    if (k.mods == MOD_ALT && k.key >= '1' && k.key <= '9') {
        *why = "alt+1..9 always select a tab";
        return false;
    }
    *out = k;
    return true;
}

void key_format(KeyCombo k, char *out, size_t cap)
{
    char one[2] = {(char)k.key, '\0'};
    const char *name = k.key > XK_space && k.key < 0x7F ? one : "?";
    for (size_t i = 0; i < COUNT_OF(keynames); i++)
        if (keynames[i].sym == k.key) {
            name = keynames[i].name;
            break;
        }
    snprintf(out, cap, "%s%s%s%s", k.mods & MOD_CTRL ? "ctrl+" : "", k.mods & MOD_ALT ? "alt+" : "",
             k.mods & MOD_SHIFT ? "shift+" : "", name);
}

static bool same_key(KeyCombo a, KeyCombo b) { return a.key && a.key == b.key && a.mods == b.mods; }

int config_action(const Config *c, KeyCombo k, bool editing)
{
    for (int i = 0; i < (editing ? ACT_COUNT : ACT_EDIT_FIRST); i++)
        if (same_key(c->keys[i], k))
            return i;
    return -1;
}

/* ---- settings --------------------------------------------------------- */

static const uint32_t default_palette[16] = {
    0x1d1f28, 0xe06c75, 0x8fce72, 0xe5c07b, 0x61afef, 0xc678dd, 0x56b6c2, 0xc8ccd4,
    0x5c6370, 0xff7a85, 0xa9e88b, 0xffd68a, 0x7cc3ff, 0xdb93f0, 0x6fd3df, 0xffffff,
};

void config_init(Config *c)
{
    memset(c, 0, sizeof *c);
    c->font = xstrdup("DejaVu Sans Mono");
    c->font_size = 12;
    c->scrollback = 10000;
    c->cols = 100;
    c->rows = 30;
    c->fg = 0xd8dce6;
    c->bg = 0x14161c;
    c->cursor = 0x56b6c2;
    memcpy(c->palette, default_palette, sizeof c->palette);
    c->prompt = xstrdup("\\[\\e[1;32m\\]\\u@myterminal\\[\\e[0m\\]:\\[\\e[1;34m\\]\\w\\[\\e[0m\\]> ");
    c->watch_interval = 2;
    for (int i = 0; i < ACT_COUNT; i++)
        c->keys[i] = action_default(i);
}

void config_free(Config *c)
{
    free(c->font);
    free(c->prompt);
    memset(c, 0, sizeof *c);
}

char *config_path(void)
{
    const char *p = getenv("MYTERMINALRC");
    if (p && *p)
        return xstrdup(p);
    const char *home = getenv("HOME");
    Buf b = {0};
    buf_printf(&b, "%s/.myterminalrc", home ? home : "");
    return buf_steal(&b);
}

static bool parse_color(const char *s, uint32_t *out)
{
    if (*s != '#' || strlen(s) != 7 || strspn(s + 1, "0123456789abcdefABCDEF") != 6)
        return false;
    *out = (uint32_t)strtoul(s + 1, NULL, 16);
    return true;
}

static bool parse_num(const char *s, double lo, double hi, double *out)
{
    char *end;
    *out = strtod(s, &end);
    return end != s && !*end && *out >= lo && *out <= hi;
}

static bool set_int(int *dst, const char *s, double lo, double hi)
{
    double d;
    if (!parse_num(s, lo, hi, &d))
        return false;
    *dst = (int)d;
    return true;
}

/* NULL on success, otherwise what is wrong. */
static const char *set_option(Config *c, const char *key, const char *val)
{
    if (strcmp(key, "font") == 0) {
        free(c->font);
        c->font = xstrdup(val);
        return NULL;
    }
    if (strcmp(key, "prompt") == 0) {
        free(c->prompt);
        c->prompt = xstrdup(val);
        return NULL;
    }
    double d;
    if (strcmp(key, "font_size") == 0) {
        if (!parse_num(val, 4, 96, &d))
            return "expected a size between 4 and 96";
        c->font_size = d;
        return NULL;
    }
    if (strcmp(key, "watch_interval") == 0) {
        if (!parse_num(val, 0.1, 86400, &d))
            return "expected seconds between 0.1 and 86400";
        c->watch_interval = d;
        return NULL;
    }
    if (strcmp(key, "scrollback") == 0)
        return set_int(&c->scrollback, val, 0, 1000000) ? NULL : "expected 0 to 1000000 lines";
    if (strcmp(key, "columns") == 0)
        return set_int(&c->cols, val, 20, 500) ? NULL : "expected 20 to 500";
    if (strcmp(key, "rows") == 0)
        return set_int(&c->rows, val, 5, 200) ? NULL : "expected 5 to 200";
    if (strcmp(key, "quoted_newline") == 0) {
        if (strcmp(val, "keep") && strcmp(val, "join"))
            return "expected `join' or `keep'";
        c->keep_quoted_newline = *val == 'k';
        return NULL;
    }
    uint32_t *color = strcmp(key, "foreground") == 0 ? &c->fg : strcmp(key, "background") == 0 ? &c->bg
                      : strcmp(key, "cursor") == 0 ? &c->cursor : NULL;
    int idx;
    if (!color && strncmp(key, "color", 5) == 0 && set_int(&idx, key + 5, 0, 15))
        color = &c->palette[idx];
    if (!color)
        return "unknown setting";
    return parse_color(val, color) ? NULL : "expected a colour such as #1e1e2e";
}

/* Next blank-separated or "quoted" token of *p; false at end or on a bad quote. */
static bool token(char **p, char **tok)
{
    char *s = *p;
    while (*s == ' ' || *s == '\t')
        s++;
    if (!*s)
        return false;
    if (*s == '"' || *s == '\'') {
        char q = *s++;
        char *e = strchr(s, q);
        if (!e)
            return false;
        *e = '\0';
        *tok = s;
        *p = e + 1;
        return true;
    }
    *tok = s;
    s += strcspn(s, " \t");
    if (*s)
        *s++ = '\0';
    *p = s;
    return true;
}

void config_load(Config *c, const char *path, Buf *report)
{
    config_free(c);
    config_init(c);
    Buf file = {0};
    if (!read_file(path, &file)) {
        if (errno != ENOENT)
            buf_printf(report, "%s: %s\n", path, strerror(errno));
        buf_free(&file);
        return;
    }
    int bound_at[ACT_COUNT] = {0};      /* line of the custom binding, 0 = default */
    int line = 0;
    char *save = NULL;
    /* strtok_r would merge blank lines and spoil the numbering */
    for (char *s = file.s; s && *s; s = save) {
        save = strchr(s, '\n');
        if (save)
            *save++ = '\0';
        line++;
        s[strcspn(s, "\r")] = '\0';
        char *cmd, *key, *val, *extra;
        if (!token(&s, &cmd) || *cmd == '#')
            continue;
        if (strcmp(cmd, "set") != 0 && strcmp(cmd, "bind") != 0) {
            buf_printf(report, "%s:%d: expected `set' or `bind', got `%s'\n", path, line, cmd);
            continue;
        }
        if (!token(&s, &key) || !token(&s, &val)) {
            buf_printf(report, "%s:%d: usage: %s\n", path, line,
                       *cmd == 's' ? "set NAME VALUE" : "bind ACTION KEY");
            continue;
        }
        if (token(&s, &extra) && *extra != '#') {
            buf_printf(report, "%s:%d: unexpected `%s' (quote values that contain spaces)\n",
                       path, line, extra);
            continue;
        }
        if (*cmd == 's') {
            const char *why = set_option(c, key, val);
            if (why)
                buf_printf(report, "%s:%d: %s: %s\n", path, line, key, why);
            continue;
        }
        int a = action_find(key);
        const char *why = NULL;
        KeyCombo k;
        if (a < 0) {
            buf_printf(report, "%s:%d: unknown action `%s'\n", path, line, key);
        } else if (!key_parse(val, &k, &why)) {
            KeyCombo def = action_default(a);
            char shown[64];
            key_format(def, shown, sizeof shown);
            buf_printf(report, "%s:%d: invalid key `%s' for %s: %s; using the default %s\n",
                       path, line, val, key, why, shown);
            c->keys[a] = def;
            bound_at[a] = 0;
        } else {
            c->keys[a] = k;
            bound_at[a] = line;
        }
    }
    buf_free(&file);
    /*
     * Resolve conflicts once all bindings are known, so that swapping two keys
     * is legal. Each round returns one custom binding to its default, which may
     * collide with another custom one, hence the loop; it ends because the
     * number of custom bindings shrinks every time.
     */
    for (bool again = true; again;) {
        again = false;
        for (int i = 0; i < ACT_COUNT && !again; i++)
            for (int j = i + 1; j < ACT_COUNT && !again; j++) {
                if (!same_key(c->keys[i], c->keys[j]))
                    continue;
                int lose = bound_at[j] > bound_at[i] ? j : i, keep = lose == i ? j : i;
                char used[64], def[64];
                key_format(c->keys[lose], used, sizeof used);
                key_format(action_default(lose), def, sizeof def);
                buf_printf(report, "%s:%d: %s for %s conflicts with %s; using the default %s\n",
                           path, bound_at[lose], used, action_name(lose), action_name(keep), def);
                c->keys[lose] = action_default(lose);
                bound_at[lose] = 0;
                again = true;
            }
    }
}

bool config_save_binding(const char *path, const char *action, const char *key)
{
    Buf old = {0}, out = {0};
    if (!read_file(path, &old) && errno != ENOENT) {
        buf_free(&old);
        return false;
    }
    for (char *s = old.s, *next; s && *s; s = next) {
        next = strchr(s, '\n');
        size_t n = next ? (size_t)(++next - s) : strlen(s);
        char *copy = xstrndup(s, strcspn(s, "\n")), *p = copy, *cmd, *act;
        bool same = token(&p, &cmd) && strcmp(cmd, "bind") == 0 && token(&p, &act) &&
                    strcasecmp(act, action) == 0;
        free(copy);
        if (!same)
            buf_add(&out, s, n);
    }
    if (out.len && out.s[out.len - 1] != '\n')
        buf_addc(&out, '\n');
    if (key)
        buf_printf(&out, "bind %s %s\n", action, key);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bool good = fd >= 0 && write_all(fd, buf_str(&out), out.len);
    if (fd >= 0)
        good = close(fd) == 0 && good;
    buf_free(&old);
    buf_free(&out);
    return good;
}
