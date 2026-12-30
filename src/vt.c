#include "vt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))

/* ---- rows ------------------------------------------------------------- */

static Row row_new(int cols)
{
    return (Row){.c = xcalloc((size_t)cols, sizeof(Cell)), .n = cols, .dirty = true};
}

static Row *screen_new(int cols, int rows)
{
    Row *r = xmalloc((size_t)rows * sizeof *r);
    for (int i = 0; i < rows; i++)
        r[i] = row_new(cols);
    return r;
}

static void screen_free(Row *r, int rows)
{
    for (int i = 0; i < rows; i++)
        free(r[i].c);
    free(r);
}

static Cell blank(const VT *vt) { return (Cell){.bg = vt->cur.pen.bg}; }

static bool is_blank(const Cell *c)
{
    return (c->ch == 0 || c->ch == ' ') && !c->bg && !c->comb &&
           !(c->attr & (AT_REVERSE | AT_UNDER | AT_STRIKE | AT_SPACER));
}

static int used(const Row *r)
{
    int n = r->n;
    while (n > 0 && is_blank(&r->c[n - 1]))
        n--;
    return n;
}

static void fill(VT *vt, Row *r, int from, int to)
{
    Cell b = blank(vt);
    /* never leave half of a wide character behind */
    if (from > 0 && from < r->n && (r->c[from].attr & AT_SPACER))
        r->c[from - 1] = (Cell){.bg = r->c[from - 1].bg};
    if (to < r->n && (r->c[to].attr & AT_SPACER))
        r->c[to] = (Cell){.bg = r->c[to].bg};
    for (int i = from; i < to; i++)
        r->c[i] = b;
    r->dirty = true;
}

static void clear_row(VT *vt, Row *r)
{
    fill(vt, r, 0, vt->cols);
    r->wrapped = false;
}

/* Move a row's contents into the history. */
static void sb_push(VT *vt, const Row *r)
{
    if (!vt->sb_cap) {
        vt->dropped++;
        return;
    }
    int i;
    if (vt->sb_len == vt->sb_cap) {
        i = vt->sb_head;
        free(vt->sb[i].c);
        vt->sb_head = (vt->sb_head + 1) % vt->sb_cap;
        vt->dropped++;
    } else {
        i = (vt->sb_head + vt->sb_len++) % vt->sb_cap;
    }
    int n = r->wrapped ? r->n : used(r);
    Row *d = &vt->sb[i];
    d->n = n;
    d->wrapped = r->wrapped;
    d->c = xmalloc((size_t)n * sizeof(Cell));
    if (n)
        memcpy(d->c, r->c, (size_t)n * sizeof(Cell));
}

static void sb_clear(VT *vt)
{
    for (int i = 0; i < vt->sb_len; i++)
        free(vt->sb[(vt->sb_head + i) % vt->sb_cap].c);
    vt->dropped += (uint64_t)vt->sb_len;
    vt->sb_len = vt->sb_head = 0;
    vt->all_dirty = true;
}

static void rotate(Row *r, int count, int by)   /* first `by` rows go last */
{
    Row *tmp = xmalloc((size_t)by * sizeof *tmp);
    memcpy(tmp, r, (size_t)by * sizeof *tmp);
    memmove(r, r + by, (size_t)(count - by) * sizeof *r);
    memcpy(r + count - by, tmp, (size_t)by * sizeof *tmp);
    free(tmp);
}

static void scroll_up(VT *vt, int top, int n)
{
    int h = vt->bot - top + 1;
    n = CLAMP(n, 0, h);
    if (!n)
        return;
    if (top == 0 && !vt->is_alt)
        for (int i = 0; i < n; i++)
            sb_push(vt, &vt->screen[i]);
    if (n < h)
        rotate(vt->screen + top, h, n);
    for (int i = vt->bot - n + 1; i <= vt->bot; i++)
        clear_row(vt, &vt->screen[i]);
    vt->all_dirty = true;
}

static void scroll_down(VT *vt, int top, int n)
{
    int h = vt->bot - top + 1;
    n = CLAMP(n, 0, h);
    if (!n)
        return;
    if (n < h)
        rotate(vt->screen + top, h, h - n);
    for (int i = top; i < top + n; i++)
        clear_row(vt, &vt->screen[i]);
    vt->all_dirty = true;
}

/* ---- cursor ----------------------------------------------------------- */

static void move_to(VT *vt, int x, int y)
{
    int lo = vt->cur.origin ? vt->top : 0, hi = vt->cur.origin ? vt->bot : vt->rows - 1;
    vt->cur.x = CLAMP(x, 0, vt->cols - 1);
    vt->cur.y = CLAMP(y, lo, hi);
    vt->cur.wrapnext = false;
}

static void line_feed(VT *vt)
{
    if (vt->cur.y == vt->bot)
        scroll_up(vt, vt->top, 1);
    else if (vt->cur.y < vt->rows - 1)
        vt->cur.y++;
    vt->cur.wrapnext = false;
}

static void reverse_feed(VT *vt)
{
    if (vt->cur.y == vt->top)
        scroll_down(vt, vt->top, 1);
    else if (vt->cur.y > 0)
        vt->cur.y--;
    vt->cur.wrapnext = false;
}

static void save_cursor(VT *vt) { vt->saved[vt->is_alt] = vt->cur; }

static void restore_cursor(VT *vt)
{
    vt->cur = vt->saved[vt->is_alt];
    vt->cur.x = CLAMP(vt->cur.x, 0, vt->cols - 1);
    vt->cur.y = CLAMP(vt->cur.y, 0, vt->rows - 1);
}

static void set_alt(VT *vt, bool on, bool clear)
{
    if (vt->is_alt == on)
        return;
    vt->is_alt = on;
    vt->screen = on ? vt->alt : vt->main;
    if (on && clear)
        for (int i = 0; i < vt->rows; i++)
            clear_row(vt, &vt->screen[i]);
    vt->all_dirty = true;
}

/* ---- text ------------------------------------------------------------- */

static uint32_t line_drawing(uint32_t c)
{
    static const uint16_t map[] = {     /* '`' .. '~' */
        0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0, 0x00B1, 0x2424, 0x240B, 0x2518,
        0x2510, 0x250C, 0x2514, 0x253C, 0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524,
        0x2534, 0x252C, 0x2502, 0x2264, 0x2265, 0x03C0, 0x2260, 0x00A3, 0x00B7,
    };
    return c >= '`' && c <= '~' ? map[c - '`'] : c;
}

static void put_char(VT *vt, uint32_t ch)
{
    if (ch < 0x80 && vt->cur.charset[vt->cur.gl] == '0')
        ch = line_drawing(ch);
    int w = char_width(ch);
    if (w == 0) {
        int x = vt->cur.wrapnext ? vt->cur.x : vt->cur.x - 1;
        Row *r = &vt->screen[vt->cur.y];
        if (x >= 0 && (r->c[x].attr & AT_SPACER))
            x--;
        if (x >= 0) {
            if (!r->c[x].ch)
                r->c[x].ch = ' ';
            r->c[x].comb = ch;
            r->dirty = true;
        }
        return;
    }
    if (w == 2 && vt->cols < 2)
        return;
    if ((vt->cur.wrapnext || (w == 2 && vt->cur.x == vt->cols - 1)) && vt->autowrap) {
        vt->screen[vt->cur.y].wrapped = true;
        line_feed(vt);
        vt->cur.x = 0;
    } else if (w == 2 && vt->cur.x == vt->cols - 1) {
        vt->cur.x--;
    }
    Row *r = &vt->screen[vt->cur.y];
    int x = vt->cur.x;
    if (vt->insert) {
        if (r->c[x].attr & AT_SPACER)
            fill(vt, r, x, x);
        if (x + w < vt->cols)
            memmove(r->c + x + w, r->c + x, (size_t)(vt->cols - x - w) * sizeof(Cell));
        if (r->c[vt->cols - 1].attr & AT_WIDE)
            r->c[vt->cols - 1] = blank(vt);
        /* the moved cells are intact; only repair the seam below */
        for (int i = x; i < x + w; i++)
            r->c[i] = blank(vt);
    } else {
        fill(vt, r, x, x + w);
    }
    Cell c = vt->cur.pen;
    c.ch = ch;
    c.comb = 0;
    r->c[x] = c;
    if (w == 2) {
        r->c[x].attr |= AT_WIDE;
        r->c[x + 1] = c;
        r->c[x + 1].ch = 0;
        r->c[x + 1].attr |= AT_SPACER;
    }
    r->dirty = true;
    vt->last = ch;
    if (x + w >= vt->cols) {
        vt->cur.x = vt->cols - 1;
        vt->cur.wrapnext = true;
    } else {
        vt->cur.x = x + w;
        vt->cur.wrapnext = false;
    }
}

/* ---- control sequences ------------------------------------------------ */

static int arg(const VT *vt, int i, int def)
{
    return i < vt->nparams && vt->params[i] > 0 ? vt->params[i] : def;
}

static void sgr(VT *vt)
{
    Cell *p = &vt->cur.pen;
    if (vt->nparams == 0) {
        *p = (Cell){0};
        return;
    }
    for (int i = 0; i < vt->nparams; i++) {
        int v = vt->params[i] < 0 ? 0 : vt->params[i];
        bool sub = i + 1 < vt->nparams && (vt->subparam >> (i + 1) & 1);
        switch (v) {
        case 0: *p = (Cell){0}; break;
        case 1: p->attr |= AT_BOLD; break;
        case 2: p->attr |= AT_DIM; break;
        case 3: p->attr |= AT_ITALIC; break;
        case 4:
            if (sub && vt->params[i + 1] == 0)      /* 4:0 = no underline */
                p->attr &= (uint16_t)~AT_UNDER;
            else
                p->attr |= AT_UNDER;
            break;
        case 7: p->attr |= AT_REVERSE; break;
        case 8: p->attr |= AT_HIDDEN; break;
        case 9: p->attr |= AT_STRIKE; break;
        case 21: p->attr |= AT_UNDER; break;
        case 22: p->attr &= (uint16_t)~(AT_BOLD | AT_DIM); break;
        case 23: p->attr &= (uint16_t)~AT_ITALIC; break;
        case 24: p->attr &= (uint16_t)~AT_UNDER; break;
        case 27: p->attr &= (uint16_t)~AT_REVERSE; break;
        case 28: p->attr &= (uint16_t)~AT_HIDDEN; break;
        case 29: p->attr &= (uint16_t)~AT_STRIKE; break;
        case 39: p->fg = 0; break;
        case 49: p->bg = 0; break;
        case 38:
        case 48:
        case 58: {
            uint32_t col = 0;
            int mode = i + 1 < vt->nparams ? vt->params[i + 1] : -1, j = i + 2;
            if (mode == 5 && j < vt->nparams) {
                col = COL_INDEX | (uint32_t)CLAMP(vt->params[j], 0, 255);
                i = j;
            } else if (mode == 2 && j + 2 < vt->nparams) {
                /* 38:2::r:g:b has an extra colour-space field */
                if (sub && j + 3 < vt->nparams && (vt->subparam >> (j + 3) & 1))
                    j++;
                col = COL_RGB | (uint32_t)CLAMP(vt->params[j], 0, 255) << 16 |
                      (uint32_t)CLAMP(vt->params[j + 1], 0, 255) << 8 |
                      (uint32_t)CLAMP(vt->params[j + 2], 0, 255);
                i = j + 2;
            } else {
                return;
            }
            if (v == 38)
                p->fg = col;
            else if (v == 48)
                p->bg = col;
            break;
        }
        default:
            if (v >= 30 && v <= 37)
                p->fg = COL_INDEX | (uint32_t)(v - 30);
            else if (v >= 40 && v <= 47)
                p->bg = COL_INDEX | (uint32_t)(v - 40);
            else if (v >= 90 && v <= 97)
                p->fg = COL_INDEX | (uint32_t)(v - 90 + 8);
            else if (v >= 100 && v <= 107)
                p->bg = COL_INDEX | (uint32_t)(v - 100 + 8);
        }
        while (i + 1 < vt->nparams && (vt->subparam >> (i + 1) & 1))
            i++;                /* skip unknown sub-parameters */
    }
}

static void erase_display(VT *vt, int mode)
{
    if (mode == 0) {
        fill(vt, &vt->screen[vt->cur.y], vt->cur.x, vt->cols);
        vt->screen[vt->cur.y].wrapped = false;
        for (int i = vt->cur.y + 1; i < vt->rows; i++)
            clear_row(vt, &vt->screen[i]);
    } else if (mode == 1) {
        for (int i = 0; i < vt->cur.y; i++)
            clear_row(vt, &vt->screen[i]);
        fill(vt, &vt->screen[vt->cur.y], 0, vt->cur.x + 1);
    } else if (mode == 2) {
        for (int i = 0; i < vt->rows; i++)
            clear_row(vt, &vt->screen[i]);
    } else if (mode == 3 && !vt->is_alt) {
        sb_clear(vt);
    }
    vt->cur.wrapnext = false;
}

static void shift_cells(VT *vt, int n, bool insert)
{
    Row *r = &vt->screen[vt->cur.y];
    int x = vt->cur.x, left = vt->cols - x;
    n = CLAMP(n, 0, left);
    if (r->c[x].attr & AT_SPACER)
        fill(vt, r, x, x);
    if (insert) {
        memmove(r->c + x + n, r->c + x, (size_t)(left - n) * sizeof(Cell));
        for (int i = x; i < x + n; i++)
            r->c[i] = blank(vt);
        if (x + n < vt->cols && (r->c[x + n].attr & AT_SPACER))
            r->c[x + n] = blank(vt);
        if (r->c[vt->cols - 1].attr & AT_WIDE)
            r->c[vt->cols - 1] = blank(vt);
    } else {
        if (x + n < vt->cols && (r->c[x + n].attr & AT_SPACER))
            r->c[x + n] = blank(vt);
        memmove(r->c + x, r->c + x + n, (size_t)(left - n) * sizeof(Cell));
        for (int i = vt->cols - n; i < vt->cols; i++)
            r->c[i] = blank(vt);
    }
    r->wrapped = false;
    r->dirty = true;
    vt->cur.wrapnext = false;
}

static void set_mode(VT *vt, int m, bool on)
{
    if (vt->prefix != '?') {
        if (m == 4)
            vt->insert = on;
        else if (m == 20)
            vt->newline_mode = on;
        return;
    }
    switch (m) {
    case 1: vt->app_cursor = on; break;
    case 5: vt->reverse_screen = on; vt->all_dirty = true; break;
    case 6:
        vt->cur.origin = on;
        move_to(vt, 0, on ? vt->top : 0);
        break;
    case 7: vt->autowrap = on; break;
    case 25: vt->show_cursor = on; break;
    case 9:
    case 1000: vt->mouse = on ? MOUSE_CLICK : MOUSE_OFF; break;
    case 1002: vt->mouse = on ? MOUSE_DRAG : MOUSE_OFF; break;
    case 1003: vt->mouse = on ? MOUSE_ALL : MOUSE_OFF; break;
    case 1004: vt->focus_events = on; break;
    case 1006: vt->sgr_mouse = on; break;
    case 1007: vt->alt_scroll = on; break;
    case 47:
    case 1047: set_alt(vt, on, true); break;
    case 1048:
        if (on)
            save_cursor(vt);
        else
            restore_cursor(vt);
        break;
    case 1049:
        if (on) {
            if (vt->is_alt)
                break;
            save_cursor(vt);
            set_alt(vt, true, true);
        } else {
            set_alt(vt, false, false);
            restore_cursor(vt);
        }
        break;
    case 2004: vt->bracketed_paste = on; break;
    default: break;
    }
}

static void soft_reset(VT *vt)
{
    vt->autowrap = vt->show_cursor = vt->alt_scroll = true;
    vt->insert = vt->newline_mode = vt->app_cursor = vt->app_keypad = false;
    vt->top = 0;
    vt->bot = vt->rows - 1;
    vt->cur.origin = vt->cur.wrapnext = false;
    vt->cur.pen = (Cell){0};
    vt->cur.charset[0] = vt->cur.charset[1] = 'B';
    vt->cur.gl = 0;
    vt->cursor_style = 0;
}

void vt_reset_modes(VT *vt)
{
    set_alt(vt, false, false);
    soft_reset(vt);
    if (vt->reverse_screen)
        vt->all_dirty = true;
    vt->reverse_screen = vt->bracketed_paste = vt->focus_events = vt->sgr_mouse = false;
    vt->mouse = MOUSE_OFF;
    vt->state = VS_GROUND;
    vt->u8_need = 0;
}

static void full_reset(VT *vt)
{
    vt_reset_modes(vt);
    for (int i = 0; i < vt->rows; i++) {
        clear_row(vt, &vt->main[i]);
        clear_row(vt, &vt->alt[i]);
    }
    for (int i = 0; i < vt->cols; i++)
        vt->tabs[i] = i % 8 == 0;
    vt->cur = (VtCursor){.charset = {'B', 'B'}};
    vt->saved[0] = vt->saved[1] = vt->cur;
}

static void csi(VT *vt, char f)
{
    int n = arg(vt, 0, 1), y = vt->cur.y, x = vt->cur.x;
    bool in_region = y >= vt->top && y <= vt->bot;
    int base = vt->cur.origin ? vt->top : 0;
    if (vt->inter) {
        if (vt->inter == ' ' && f == 'q')
            vt->cursor_style = arg(vt, 0, 0);
        else if (vt->inter == '!' && f == 'p')
            soft_reset(vt);
        return;
    }
    if (vt->prefix == '>') {
        if (f == 'c')
            buf_adds(&vt->reply, "\033[>41;10;0c");
        return;
    }
    if (vt->prefix && !(vt->prefix == '?' && strchr("hlJKn", f)))
        return;
    switch (f) {
    case '@': shift_cells(vt, n, true); break;
    case 'A':
        vt->cur.y = CLAMP(y - n, y >= vt->top ? vt->top : 0, y);
        vt->cur.wrapnext = false;
        break;
    case 'B':
    case 'e':
        vt->cur.y = CLAMP(y + n, y, y <= vt->bot ? vt->bot : vt->rows - 1);
        vt->cur.wrapnext = false;
        break;
    case 'C':
    case 'a': vt->cur.x = CLAMP(x + n, 0, vt->cols - 1); vt->cur.wrapnext = false; break;
    case 'D': vt->cur.x = CLAMP(x - n, 0, vt->cols - 1); vt->cur.wrapnext = false; break;
    case 'E':
        vt->cur.y = CLAMP(y + n, y, y <= vt->bot ? vt->bot : vt->rows - 1);
        vt->cur.x = 0;
        vt->cur.wrapnext = false;
        break;
    case 'F':
        vt->cur.y = CLAMP(y - n, y >= vt->top ? vt->top : 0, y);
        vt->cur.x = 0;
        vt->cur.wrapnext = false;
        break;
    case 'G':
    case '`': vt->cur.x = CLAMP(n - 1, 0, vt->cols - 1); vt->cur.wrapnext = false; break;
    case 'H':
    case 'f': move_to(vt, arg(vt, 1, 1) - 1, base + n - 1); break;
    case 'd': move_to(vt, x, base + n - 1); break;
    case 'I':
    case 'Z':
        for (; n > 0; n--) {
            int t = vt->cur.x;
            do {
                t += f == 'I' ? 1 : -1;
            } while (t > 0 && t < vt->cols - 1 && !vt->tabs[t]);
            vt->cur.x = CLAMP(t, 0, vt->cols - 1);
            if (vt->cur.x == 0 || vt->cur.x == vt->cols - 1)
                break;
        }
        vt->cur.wrapnext = false;
        break;
    case 'J': erase_display(vt, arg(vt, 0, 0)); break;
    case 'K': {
        int m = arg(vt, 0, 0);
        fill(vt, &vt->screen[y], m == 0 ? x : 0, m == 1 ? x + 1 : vt->cols);
        if (m != 1)
            vt->screen[y].wrapped = false;
        vt->cur.wrapnext = false;
        break;
    }
    case 'L':
        if (in_region) {
            scroll_down(vt, y, n);
            vt->cur.x = 0;
            vt->cur.wrapnext = false;
        }
        break;
    case 'M':
        if (in_region) {
            /* deleted lines are gone, they do not enter the history */
            bool alt = vt->is_alt;
            vt->is_alt = true;
            scroll_up(vt, y, n);
            vt->is_alt = alt;
            vt->cur.x = 0;
            vt->cur.wrapnext = false;
        }
        break;
    case 'P': shift_cells(vt, n, false); break;
    case 'S': scroll_up(vt, vt->top, n); break;
    case 'T':
        if (vt->nparams <= 1)
            scroll_down(vt, vt->top, n);
        break;
    case 'X': fill(vt, &vt->screen[y], x, CLAMP(x + n, x, vt->cols)); vt->cur.wrapnext = false; break;
    case 'b':
        for (n = CLAMP(n, 0, vt->cols * vt->rows); n > 0 && vt->last; n--)
            put_char(vt, vt->last);
        break;
    case 'c': buf_adds(&vt->reply, "\033[?62;22c"); break;
    case 'g':
        if (arg(vt, 0, 0) == 0)
            vt->tabs[x] = false;
        else if (n == 3)
            memset(vt->tabs, 0, (size_t)vt->cols * sizeof *vt->tabs);
        break;
    case 'h':
    case 'l':
        for (int i = 0; i < vt->nparams; i++)
            set_mode(vt, vt->params[i], f == 'h');
        break;
    case 'm': sgr(vt); break;
    case 'n':
        if (n == 5)
            buf_adds(&vt->reply, "\033[0n");
        else if (n == 6)
            buf_printf(&vt->reply, "\033[%s%d;%dR", vt->prefix ? "?" : "", y - base + 1, x + 1);
        break;
    case 'r': {
        int t = n, b = arg(vt, 1, vt->rows);
        if (b > vt->rows)
            b = vt->rows;
        if (t < b) {
            vt->top = t - 1;
            vt->bot = b - 1;
            move_to(vt, 0, vt->cur.origin ? vt->top : 0);
        }
        break;
    }
    case 's': save_cursor(vt); break;
    case 'u': restore_cursor(vt); break;
    case 't':
        if (n == 18)
            buf_printf(&vt->reply, "\033[8;%d;%dt", vt->rows, vt->cols);
        break;
    default: break;
    }
}

static void osc_done(VT *vt)
{
    char *s = vt->osc.s, *end;
    if (!s)
        return;
    long code = strtol(s, &end, 10);
    if (*end == ';' && end != s) {
        const char *val = end + 1;
        if (code == 0 || code == 2) {
            free(vt->title);
            vt->title = *val ? xstrdup(val) : NULL;
            vt->title_changed = true;
        } else if ((code == 10 || code == 11) && strcmp(val, "?") == 0) {
            uint32_t c = code == 10 ? vt->def_fg : vt->def_bg;
            unsigned r = c >> 16 & 0xFF, g = c >> 8 & 0xFF, b = c & 0xFF;
            buf_printf(&vt->reply, "\033]%ld;rgb:%02x%02x/%02x%02x/%02x%02x\033\\", code, r, r, g, g, b, b);
        }
    }
    vt->osc.len = 0;
}

static void escape(VT *vt, char c)
{
    vt->state = VS_GROUND;
    switch (c) {
    case '[':
        vt->state = VS_CSI;
        vt->nparams = 0;
        vt->subparam = 0;
        vt->prefix = vt->inter = 0;
        break;
    case ']':
        vt->state = VS_OSC;
        vt->str_esc = false;
        vt->osc.len = 0;
        break;
    case 'P':
    case 'X':
    case '^':
    case '_':
        vt->state = VS_STRING;
        vt->str_esc = false;
        break;
    case '(':
    case ')':
    case '*':
    case '+':
    case '#':
    case '%':
    case ' ':
        vt->state = VS_ESC_INTER;
        vt->inter = c;
        break;
    case '7': save_cursor(vt); break;
    case '8': restore_cursor(vt); break;
    case 'D': line_feed(vt); break;
    case 'E': vt->cur.x = 0; line_feed(vt); break;
    case 'M': reverse_feed(vt); break;
    case 'H': vt->tabs[vt->cur.x] = true; break;
    case '=': vt->app_keypad = true; break;
    case '>': vt->app_keypad = false; break;
    case 'c': full_reset(vt); break;
    default: break;
    }
}

static void control(VT *vt, char c)
{
    switch (c) {
    case '\a': vt->bell = true; break;
    case '\b':
        if (vt->cur.x > 0)
            vt->cur.x--;
        vt->cur.wrapnext = false;
        break;
    case '\t':
        while (vt->cur.x < vt->cols - 1 && !vt->tabs[++vt->cur.x]) { }
        break;
    case '\n':
    case '\v':
    case '\f':
        if (vt->newline_mode)
            vt->cur.x = 0;
        line_feed(vt);
        break;
    case '\r':
        vt->cur.x = 0;
        vt->cur.wrapnext = false;
        break;
    case 0x0E: vt->cur.gl = 1; break;
    case 0x0F: vt->cur.gl = 0; break;
    default: break;
    }
}

static void csi_byte(VT *vt, char c)
{
    if ((c >= '0' && c <= '9') || c == ';' || c == ':') {
        if (vt->nparams == 0) {
            vt->params[0] = -1;
            vt->nparams = 1;
        }
        int *p = &vt->params[vt->nparams - 1];
        if (c == ';' || c == ':') {
            if (vt->nparams < (int)COUNT_OF(vt->params)) {
                if (c == ':')
                    vt->subparam |= 1u << vt->nparams;
                vt->params[vt->nparams++] = -1;
            }
        } else {
            int v = *p < 0 ? 0 : *p;
            *p = v > 9999 ? 9999 : v * 10 + (c - '0');
        }
    } else if (c >= '<' && c <= '?') {
        vt->prefix = c;
    } else if (c >= ' ' && c <= '/') {
        vt->inter = c;
    } else if (c >= '@' && c <= '~') {
        vt->state = VS_GROUND;
        csi(vt, c);
    }
}

static void ground(VT *vt, unsigned char c)
{
    if (vt->u8_need) {
        if ((c & 0xC0) == 0x80) {
            vt->u8[vt->u8_len++] = (char)c;
            if (vt->u8_len == vt->u8_need) {
                uint32_t cp;
                int k = utf8_decode(vt->u8, (size_t)vt->u8_len, &cp);
                vt->u8_need = 0;
                put_char(vt, k == vt->u8_len ? cp : 0xFFFD);
            }
            return;
        }
        vt->u8_need = 0;        /* truncated sequence */
        put_char(vt, 0xFFFD);
    }
    if (c < 0x80) {
        put_char(vt, c);
        return;
    }
    vt->u8_need = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
    vt->u8_len = 1;
    vt->u8[0] = (char)c;
    if (!vt->u8_need)
        put_char(vt, 0xFFFD);
}

void vt_feed(VT *vt, const char *data, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char c = data[i];
        unsigned char u = (unsigned char)c;
        if (vt->state == VS_OSC || vt->state == VS_STRING) {
            /* ends with BEL or ESC \ ; CAN and SUB abandon it */
            bool osc = vt->state == VS_OSC;
            if (vt->str_esc) {
                vt->str_esc = false;
                vt->state = VS_GROUND;
                if (c == '\\') {
                    if (osc)
                        osc_done(vt);
                } else {
                    escape(vt, c);
                }
            } else if (c == '\033') {
                vt->str_esc = true;
            } else if (c == '\a' && osc) {
                vt->state = VS_GROUND;
                osc_done(vt);
            } else if (u == 0x18 || u == 0x1A) {
                vt->state = VS_GROUND;
            } else if (osc && u >= 0x20 && vt->osc.len < 4096) {
                buf_addc(&vt->osc, c);
            }
            continue;
        }
        if (u < 0x20) {
            if (vt->u8_need) {
                vt->u8_need = 0;
                put_char(vt, 0xFFFD);
            }
            if (c == '\033')
                vt->state = VS_ESC;
            else if (u == 0x18 || u == 0x1A)
                vt->state = VS_GROUND;
            else
                control(vt, c);
            continue;
        }
        if (u == 0x7F)
            continue;
        switch (vt->state) {
        case VS_GROUND: ground(vt, u); break;
        case VS_ESC: escape(vt, c); break;
        case VS_ESC_INTER:
            if (u < 0x30)
                break;
            vt->state = VS_GROUND;
            if (vt->inter == '(' || vt->inter == ')') {
                vt->cur.charset[vt->inter == ')'] = u;
            } else if (vt->inter == '#' && c == '8') {
                for (int y = 0; y < vt->rows; y++) {
                    for (int x = 0; x < vt->cols; x++)
                        vt->screen[y].c[x] = (Cell){.ch = 'E'};
                    vt->screen[y].wrapped = false;
                }
                vt->top = 0;
                vt->bot = vt->rows - 1;
                move_to(vt, 0, 0);
                vt->all_dirty = true;
            }
            break;
        default: csi_byte(vt, c); break;
        }
    }
}

/* ---- life cycle and resizing ------------------------------------------ */

VT *vt_new(int cols, int rows, int scrollback)
{
    VT *vt = xcalloc(1, sizeof *vt);
    vt->cols = cols;
    vt->rows = rows;
    vt->main = screen_new(cols, rows);
    vt->alt = screen_new(cols, rows);
    vt->screen = vt->main;
    vt->sb_cap = scrollback;
    vt->sb = xcalloc((size_t)scrollback, sizeof *vt->sb);
    vt->tabs = xcalloc((size_t)cols, sizeof *vt->tabs);
    full_reset(vt);
    return vt;
}

void vt_free(VT *vt)
{
    if (!vt)
        return;
    screen_free(vt->main, vt->rows);
    screen_free(vt->alt, vt->rows);
    for (int i = 0; i < vt->sb_len; i++)
        free(vt->sb[(vt->sb_head + i) % vt->sb_cap].c);
    free(vt->sb);
    free(vt->tabs);
    free(vt->title);
    buf_free(&vt->osc);
    buf_free(&vt->reply);
    free(vt);
}

typedef struct { Row *v; int n, cap; } Rows;

static Row *rows_add(Rows *r, int cols)
{
    if (r->n == r->cap)
        r->v = xrealloc(r->v, (size_t)(r->cap = r->cap ? r->cap * 2 : 256) * sizeof *r->v);
    r->v[r->n] = row_new(cols);
    return &r->v[r->n++];
}

/*
 * Re-wrap the main screen and its history to a new width. Rows joined by the
 * `wrapped` flag form one logical line; each is laid out again, and the cursor
 * and the first visible row are carried along as (line, offset) pairs.
 */
static void reflow(VT *vt, int cols, int rows, VtCursor *cur)
{
    int total = vt->sb_len + vt->rows, last = vt->sb_len + cur->y;
    for (int i = vt->rows - 1; i > cur->y; i--)
        if (used(&vt->main[i])) {
            last = vt->sb_len + i;
            break;
        }
    Rows out = {0};
    int cur_row = 0, cur_col = 0, top_row = -1;
    Cell *line = NULL;
    int cap = 0;
    for (int i = 0; i <= last && i < total;) {
        /* gather one logical line */
        int len = 0, cur_at = -1, top_at = -1, first_out = out.n;
        for (bool more = true; more && i <= last; i++) {
            const Row *r = i < vt->sb_len ? &vt->sb[(vt->sb_head + i) % vt->sb_cap] : &vt->main[i - vt->sb_len];
            more = r->wrapped;
            int n = more ? r->n : used(r);
            /* a wide character that did not fit left one blank cell behind */
            if (more && n && r->c[n - 1].ch == 0 && !(r->c[n - 1].attr & AT_SPACER))
                n--;
            if (i == vt->sb_len)
                top_at = len;
            if (i == vt->sb_len + cur->y) {
                cur_at = len + cur->x + cur->wrapnext;
                if (cur_at > len + n)
                    n = cur_at - len < r->n ? cur_at - len : r->n;
            }
            if (len + n > cap)
                line = xrealloc(line, (size_t)(cap = (len + n) * 2) * sizeof *line);
            if (n)
                memcpy(line + len, r->c, (size_t)n * sizeof *line);
            len += n;
        }
        /* lay it out */
        int at = 0;
        do {
            Row *r = rows_add(&out, cols);
            int x = 0;
            while (x < cols && at < len) {
                int w = line[at].attr & AT_WIDE ? 2 : 1;
                if (x + w > cols) {
                    if (cols < 2)
                        at += w;
                    break;
                }
                if (at == cur_at)
                    cur_row = out.n - 1, cur_col = x;
                if (at <= top_at)
                    top_row = out.n - 1;
                for (int k = 0; k < w && at < len; k++)
                    r->c[x++] = line[at++];
            }
            r->wrapped = at < len;
        } while (at < len);
        if (top_at >= 0 && top_row < first_out)
            top_row = first_out;
        if (cur_at >= len) {            /* at the end of the text */
            Row *r = &out.v[out.n - 1];
            int x = len ? used(r) : 0;
            if (x < cols && len && at == len) {
                x = 0;                  /* recompute: cells laid on this row */
                for (int k = cols; k > 0 && !x; k--)
                    if (r->c[k - 1].ch || (r->c[k - 1].attr & AT_SPACER))
                        x = k;
                x += cur_at - len;
            }
            if (x >= cols) {
                r->wrapped = true;
                rows_add(&out, cols);
                x = 0;
            }
            cur_row = out.n - 1;
            cur_col = x;
        }
    }
    free(line);
    if (top_row < 0)
        top_row = 0;
    if (out.n - top_row > rows)         /* keep the end of the text visible */
        top_row = out.n - rows;
    if (cur_row < top_row)
        top_row = cur_row;

    for (int i = 0; i < vt->sb_len; i++)
        free(vt->sb[(vt->sb_head + i) % vt->sb_cap].c);
    vt->sb_len = vt->sb_head = 0;
    screen_free(vt->main, vt->rows);
    vt->main = xmalloc((size_t)rows * sizeof *vt->main);
    for (int i = 0; i < out.n; i++) {
        if (i < top_row) {
            sb_push(vt, &out.v[i]);
            free(out.v[i].c);
        } else if (i - top_row < rows) {
            vt->main[i - top_row] = out.v[i];
        } else {
            free(out.v[i].c);
        }
    }
    for (int i = out.n - top_row; i < rows; i++)
        vt->main[i] = row_new(cols);
    free(out.v);
    cur->y = CLAMP(cur_row - top_row, 0, rows - 1);
    cur->x = CLAMP(cur_col, 0, cols - 1);
    cur->wrapnext = false;
}

void vt_resize(VT *vt, int cols, int rows)
{
    if (cols < 1) cols = 1;
    if (rows < 1) rows = 1;
    if (cols == vt->cols && rows == vt->rows)
        return;
    /* the alternate screen is redrawn by its program: crop or pad it */
    Row *alt = screen_new(cols, rows);
    for (int i = 0; i < rows && i < vt->rows; i++) {
        memcpy(alt[i].c, vt->alt[i].c, (size_t)(cols < vt->cols ? cols : vt->cols) * sizeof(Cell));
        if (alt[i].c[cols - 1].attr & AT_WIDE)
            alt[i].c[cols - 1] = (Cell){0};
    }
    screen_free(vt->alt, vt->rows);
    vt->alt = alt;
    reflow(vt, cols, rows, vt->is_alt ? &vt->saved[0] : &vt->cur);

    bool *tabs = xcalloc((size_t)cols, sizeof *tabs);
    for (int i = 0; i < cols; i++)
        tabs[i] = i < vt->cols ? vt->tabs[i] : i % 8 == 0;
    free(vt->tabs);
    vt->tabs = tabs;
    vt->cols = cols;
    vt->rows = rows;
    vt->screen = vt->is_alt ? vt->alt : vt->main;
    vt->top = 0;
    vt->bot = rows - 1;
    vt->cur.x = CLAMP(vt->cur.x, 0, cols - 1);
    vt->cur.y = CLAMP(vt->cur.y, 0, rows - 1);
    vt->all_dirty = true;
}

/* ---- queries ---------------------------------------------------------- */

uint64_t vt_first(const VT *vt) { return vt->dropped; }
uint64_t vt_screen_top(const VT *vt) { return vt->dropped + (uint64_t)vt->sb_len; }

const Row *vt_line(const VT *vt, uint64_t abs)
{
    if (abs < vt->dropped)
        return NULL;
    uint64_t i = abs - vt->dropped;
    if (i < (uint64_t)vt->sb_len)
        return &vt->sb[((uint64_t)vt->sb_head + i) % (uint64_t)vt->sb_cap];
    i -= (uint64_t)vt->sb_len;
    return i < (uint64_t)vt->rows ? &vt->screen[i] : NULL;
}

char *vt_text(const VT *vt, uint64_t l1, int c1, uint64_t l2, int c2)
{
    Buf b = {0};
    for (uint64_t l = l1 < vt_first(vt) ? vt_first(vt) : l1; l <= l2; l++) {
        const Row *r = vt_line(vt, l);
        if (!r)
            break;
        int from = l == l1 ? c1 : 0, end = l == l2 && c2 < r->n ? c2 : r->n;
        if (!r->wrapped && end > used(r))
            end = used(r);
        for (int i = from; i < end; i++) {
            const Cell *c = &r->c[i];
            if (c->attr & AT_SPACER)
                continue;
            if (r->wrapped && i == r->n - 1 && !c->ch)
                continue;       /* padding before a wide character */
            char u[4];
            buf_add(&b, u, (size_t)utf8_encode(c->ch ? c->ch : ' ', u));
            if (c->comb)
                buf_add(&b, u, (size_t)utf8_encode(c->comb, u));
        }
        if (l < l2 && !r->wrapped)
            buf_addc(&b, '\n');
    }
    return buf_steal(&b);
}

/* ---- editor support --------------------------------------------------- */

void vt_goto(VT *vt, int x, int y)
{
    vt->cur.x = CLAMP(x, 0, vt->cols - 1);
    vt->cur.y = CLAMP(y, 0, vt->rows - 1);
    vt->cur.wrapnext = false;
}

void vt_clear_below(VT *vt)
{
    Cell pen = vt->cur.pen;
    vt->cur.pen = (Cell){0};
    for (int i = vt->cur.y; i < vt->rows; i++)
        clear_row(vt, &vt->screen[i]);
    vt->cur.pen = pen;
}

void vt_newline(VT *vt)
{
    Cell pen = vt->cur.pen;
    vt->cur.pen = (Cell){0};
    vt->cur.x = 0;
    line_feed(vt);
    vt->cur.pen = pen;
}

void vt_blit(VT *vt, const VT *src, int from, int to)
{
    for (int i = from; i < to; i++) {
        if (i > from)
            vt_newline(vt);
        Row *d = &vt->screen[vt->cur.y];
        memcpy(d->c, src->screen[i].c, (size_t)vt->cols * sizeof(Cell));
        d->wrapped = src->screen[i].wrapped;
        d->dirty = true;
    }
}

void vt_push_screen(VT *vt)
{
    int last = vt->rows - 1;
    while (last >= 0 && !used(&vt->screen[last]))
        last--;
    vt->top = 0;
    vt->bot = vt->rows - 1;
    scroll_up(vt, 0, last + 1);
    vt_goto(vt, 0, 0);
}
