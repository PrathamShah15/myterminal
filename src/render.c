#include "render.h"

#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAB_MAX_W 230
#define SCROLLBAR 4
#define MAX_FALLBACK 24

struct Render {
    Display *dpy;
    int screen;
    Window win;
    Visual *visual;
    Colormap cmap;
    GC gc;
    Pixmap back;                /* frames are drawn here and copied at once */
    XftDraw *draw;
    int w, h;

    XftFont *font[4];           /* bit 0 bold, bit 1 italic */
    double size;
    int cw, ch, ascent;
    XftFont *fallback[MAX_FALLBACK];
    int nfallback;
    struct { uint32_t cp; XftFont *font; } glyphs[1024];

    XftColor colors[512];
    uint32_t color_key[512];    /* RGB + 1, 0 = free */

    uint32_t fg, bg, cursor, palette[256];
    uint64_t last_view;
    int last_cursor_row;
};

/* ---- colours ---------------------------------------------------------- */

static XftColor *color(Render *r, uint32_t rgb)
{
    unsigned i = (rgb * 2654435761u) >> 23;
    if (r->color_key[i] == rgb + 1)
        return &r->colors[i];
    if (r->color_key[i])
        XftColorFree(r->dpy, r->visual, r->cmap, &r->colors[i]);
    XRenderColor c = {
        (unsigned short)((rgb >> 16 & 0xFF) * 257), (unsigned short)((rgb >> 8 & 0xFF) * 257),
        (unsigned short)((rgb & 0xFF) * 257), 0xFFFF,
    };
    XftColorAllocValue(r->dpy, r->visual, r->cmap, &c, &r->colors[i]);
    r->color_key[i] = rgb + 1;
    return &r->colors[i];
}

static uint32_t mix(uint32_t a, uint32_t b, int pct)    /* pct of a */
{
    uint32_t out = 0;
    for (int s = 0; s <= 16; s += 8)
        out |= (uint32_t)(((int)(a >> s & 0xFF) * pct + (int)(b >> s & 0xFF) * (100 - pct)) / 100) << s;
    return out;
}

void render_set_colors(Render *r, const Config *cfg)
{
    r->fg = cfg->fg;
    r->bg = cfg->bg;
    r->cursor = cfg->cursor;
    memcpy(r->palette, cfg->palette, sizeof cfg->palette);
    for (int i = 0; i < 216; i++) {
        static const uint8_t lv[6] = {0, 95, 135, 175, 215, 255};
        r->palette[16 + i] = (uint32_t)lv[i / 36] << 16 | (uint32_t)lv[i / 6 % 6] << 8 | lv[i % 6];
    }
    for (uint32_t i = 0; i < 24; i++)
        r->palette[232 + i] = (8 + 10 * i) * 0x010101u;
    XSetWindowBackground(r->dpy, r->win, color(r, r->bg)->pixel);
}

static uint32_t resolve(const Render *r, uint32_t c, uint32_t def)
{
    if (c & COL_INDEX)
        return r->palette[c & 0xFF];
    return c & COL_RGB ? c & 0xFFFFFF : def;
}

/* ---- fonts ------------------------------------------------------------ */

static void free_fonts(Render *r)
{
    for (int i = 0; i < 4; i++)
        if (r->font[i])
            XftFontClose(r->dpy, r->font[i]);
    for (int i = 0; i < r->nfallback; i++)
        XftFontClose(r->dpy, r->fallback[i]);
    memset(r->font, 0, sizeof r->font);
    memset(r->glyphs, 0, sizeof r->glyphs);
    r->nfallback = 0;
}

static XftFont *open_font(Render *r, const char *name, double size, int style)
{
    FcPattern *p = FcNameParse((const FcChar8 *)name);
    if (!p)
        return NULL;
    FcPatternDel(p, FC_SIZE);
    FcPatternAddDouble(p, FC_SIZE, size);
    if (style & 1)
        FcPatternAddInteger(p, FC_WEIGHT, FC_WEIGHT_BOLD);
    if (style & 2)
        FcPatternAddInteger(p, FC_SLANT, FC_SLANT_ITALIC);
    FcResult res;
    FcPattern *m = XftFontMatch(r->dpy, r->screen, p, &res);
    FcPatternDestroy(p);
    if (!m)
        return NULL;
    XftFont *f = XftFontOpenPattern(r->dpy, m);
    if (!f)
        FcPatternDestroy(m);
    return f;
}

bool render_set_font(Render *r, const char *name, double size)
{
    XftFont *f[4];
    for (int i = 0; i < 4; i++) {
        f[i] = open_font(r, name, size, i);
        if (!f[i] && i == 0)
            f[0] = open_font(r, "monospace", size, 0);
        if (!f[0])
            return false;
    }
    free_fonts(r);
    memcpy(r->font, f, sizeof f);
    XGlyphInfo g;
    XftTextExtentsUtf8(r->dpy, f[0], (const FcChar8 *)"MMMMMMMMMM", 10, &g);
    r->cw = g.xOff > 0 ? (g.xOff + 9) / 10 : f[0]->max_advance_width;
    if (r->cw < 1)
        r->cw = 1;
    r->ascent = f[0]->ascent;       /* no extra spacing: box lines must join */
    r->ch = f[0]->ascent + f[0]->descent;
    r->size = size;
    return true;
}

/* Font for a character the main font lacks. */
static XftFont *find_fallback(Render *r, uint32_t cp)
{
    unsigned slot = (cp * 2654435761u) >> 22;
    if (r->glyphs[slot].cp == cp && r->glyphs[slot].font)
        return r->glyphs[slot].font;
    XftFont *found = NULL;
    for (int i = 0; i < r->nfallback && !found; i++)
        if (XftCharExists(r->dpy, r->fallback[i], cp))
            found = r->fallback[i];
    if (!found && r->nfallback < MAX_FALLBACK) {
        FcPattern *p = FcPatternCreate();
        FcCharSet *cs = FcCharSetCreate();
        FcCharSetAddChar(cs, cp);
        FcPatternAddCharSet(p, FC_CHARSET, cs);
        FcPatternAddBool(p, FC_SCALABLE, FcTrue);
#ifdef FC_COLOR
        FcPatternAddBool(p, FC_COLOR, FcFalse);
#endif
        FcPatternAddDouble(p, FC_SIZE, r->size);
        FcResult res;
        FcPattern *m = XftFontMatch(r->dpy, r->screen, p, &res);
        FcBool is_color = FcFalse;
#ifdef FC_COLOR
        /* older Xft versions crash on colour emoji: never open such a font */
        if (m)
            FcPatternGetBool(m, FC_COLOR, 0, &is_color);
#endif
        XftFont *f = m && !is_color ? XftFontOpenPattern(r->dpy, m) : NULL;
        if (m && !f)
            FcPatternDestroy(m);
        FcPatternDestroy(p);
        FcCharSetDestroy(cs);
        if (f && XftCharExists(r->dpy, f, cp))
            found = r->fallback[r->nfallback++] = f;
        else if (f)
            XftFontClose(r->dpy, f);
    }
    if (!found)
        found = r->font[0];     /* draws the "missing glyph" box */
    r->glyphs[slot].cp = cp;
    r->glyphs[slot].font = found;
    return found;
}

/* ---- set-up ----------------------------------------------------------- */

Render *render_new(Display *dpy, Window win, const Config *cfg)
{
    Render *r = xcalloc(1, sizeof *r);
    r->dpy = dpy;
    r->screen = DefaultScreen(dpy);
    r->win = win;
    r->visual = DefaultVisual(dpy, r->screen);
    r->cmap = DefaultColormap(dpy, r->screen);
    r->gc = XCreateGC(dpy, win, 0, NULL);
    XSetGraphicsExposures(dpy, r->gc, False);
    r->last_cursor_row = -1;
    if (!render_set_font(r, cfg->font, cfg->font_size)) {
        render_free(r);
        return NULL;
    }
    render_set_colors(r, cfg);
    return r;
}

void render_free(Render *r)
{
    free_fonts(r);
    for (size_t i = 0; i < COUNT_OF(r->colors); i++)
        if (r->color_key[i])
            XftColorFree(r->dpy, r->visual, r->cmap, &r->colors[i]);
    if (r->draw)
        XftDrawDestroy(r->draw);
    if (r->back)
        XFreePixmap(r->dpy, r->back);
    XFreeGC(r->dpy, r->gc);
    free(r);
}

void render_resize(Render *r, int width, int height)
{
    if (r->back && width == r->w && height == r->h)
        return;
    Pixmap old = r->back;
    r->w = width;
    r->h = height;
    r->back = XCreatePixmap(r->dpy, r->win, (unsigned)width, (unsigned)height,
                            (unsigned)DefaultDepth(r->dpy, r->screen));
    if (r->draw)
        XftDrawChange(r->draw, r->back);
    else
        r->draw = XftDrawCreate(r->dpy, r->back, r->visual, r->cmap);
    if (old)
        XFreePixmap(r->dpy, old);
}

int render_cell_w(const Render *r) { return r->cw; }
int render_cell_h(const Render *r) { return r->ch; }
int render_bar_h(const Render *r) { return r->ch + 14; }

/* ---- tab bar ---------------------------------------------------------- */

static int plus_w(const Render *r) { return r->cw * 3 + 8; }

static int tab_w(const Render *r, int n)
{
    int w = (r->w - plus_w(r) - PAD) / (n ? n : 1);
    return w > TAB_MAX_W ? TAB_MAX_W : w < r->cw * 2 ? r->cw * 2 : w;
}

HitKind render_hit(const Render *r, int n, int x, int y, int *index)
{
    if (y >= render_bar_h(r))
        return HIT_NONE;
    int w = tab_w(r, n);
    *index = x / w;
    if (*index < n)
        return w >= r->cw * 8 && x % w >= w - r->cw * 2 - 4 ? HIT_CLOSE : HIT_TAB;
    return x < n * w + plus_w(r) ? HIT_PLUS : HIT_NONE;
}

static void rect(Render *r, uint32_t rgb, int x, int y, int w, int h)
{
    if (w > 0 && h > 0)
        XftDrawRect(r->draw, color(r, rgb), x, y, (unsigned)w, (unsigned)h);
}

/* One line of text on the cell grid, clipped to max columns. */
static void label(Render *r, XftFont *font, uint32_t rgb, int x, int y, const char *s, int max)
{
    size_t n = strlen(s);
    XftCharFontSpec spec[128];
    int k = 0, col = 0;
    for (size_t i = 0; i < n && k < (int)COUNT_OF(spec);) {
        uint32_t cp;
        i += (size_t)utf8_decode(s + i, n - i, &cp);
        int w = char_width(cp);
        if (col + w > max)
            break;
        spec[k++] = (XftCharFontSpec){
            .font = XftCharExists(r->dpy, font, cp) ? font : find_fallback(r, cp),
            .ucs4 = cp, .x = (short)(x + col * r->cw), .y = (short)y,
        };
        col += w;
    }
    if (k)
        XftDrawCharFontSpec(r->draw, color(r, rgb), spec, k);
}

static void draw_bar(Render *r, const TabLabel *tabs, int n)
{
    int h = render_bar_h(r), w = tab_w(r, n), base = 6 + r->ascent;
    uint32_t bar = mix(r->fg, r->bg, 10), line = mix(r->fg, r->bg, 22);
    rect(r, bar, 0, 0, r->w, h);
    rect(r, line, 0, h - 1, r->w, 1);
    for (int i = 0; i < n; i++) {
        int x = i * w;
        bool closable = w >= r->cw * 8;
        if (tabs[i].active) {
            rect(r, r->bg, x, 0, w, h);
            rect(r, r->cursor, x, 0, w, 2);
        }
        rect(r, line, x + w - 1, 4, 1, h - 8);
        int max = (w - PAD * 2) / r->cw - (closable ? 2 : 0);
        const char *s = tabs[i].label;
        uint32_t fg = tabs[i].active ? r->fg : mix(r->fg, r->bg, 60);
        label(r, r->font[tabs[i].active], fg, x + PAD, base, s, max);
        if (tabs[i].activity)
            rect(r, r->cursor, x + 2, h / 2 - 2, 3, 4);
        if (closable)
            label(r, r->font[0], mix(r->fg, r->bg, 60), x + w - r->cw * 2, base, "\u00d7", 1);
    }
    label(r, r->font[1], r->cursor, n * w + r->cw + 4, base, "+", 1);
}

/* ---- text ------------------------------------------------------------- */

static bool selected(const Selection *s, uint64_t line, int col)
{
    if (!s->active || line < s->l1 || line > s->l2)
        return false;
    return (line > s->l1 || col >= s->c1) && (line < s->l2 || col < s->c2);
}

static void cell_colors(const Render *r, const VT *vt, const Cell *c, uint32_t *fg, uint32_t *bg)
{
    uint32_t f = c->fg;
    if ((c->attr & AT_BOLD) && (f & COL_INDEX) && (f & 0xFF) < 8)
        f += 8;                 /* bold also brightens the basic colours */
    *fg = resolve(r, f, r->fg);
    *bg = resolve(r, c->bg, r->bg);
    if (((c->attr & AT_REVERSE) != 0) != vt->reverse_screen) {
        uint32_t t = *fg;
        *fg = *bg;
        *bg = t;
    }
    if (c->attr & AT_DIM)
        *fg = mix(*fg, *bg, 60);
    if (c->attr & AT_HIDDEN)
        *fg = *bg;
}

static void draw_cells(Render *r, VT *vt, const Row *row, uint64_t line, int y, const Selection *sel,
                       int cursor_col, bool focused)
{
    int cols = vt->cols;
    XftCharFontSpec spec[256];
    /* a run is a stretch of cells with the same look */
    for (int x = 0; x < cols;) {
        uint32_t fg = 0, bg = 0;
        uint16_t style = 0;
        int start = x, k = 0;
        for (; x < cols && k < (int)COUNT_OF(spec) - 2; x++) {
            static const Cell empty;
            const Cell *c = row && x < row->n ? &row->c[x] : &empty;
            uint32_t f, b;
            cell_colors(r, vt, c, &f, &b);
            if (selected(sel, line, x))
                b = mix(r->cursor, r->bg, 40);
            const Cell *lead = (c->attr & AT_SPACER) && x > 0 ? c - 1 : c;
            if (cursor_col >= 0 && focused && vt->cursor_style <= 2 &&
                (x == cursor_col || (lead != c && x - 1 == cursor_col))) {
                f = r->bg;
                b = r->cursor;
            }
            uint16_t st = c->attr & (AT_BOLD | AT_ITALIC | AT_UNDER | AT_STRIKE);
            if (x == start) {
                fg = f;
                bg = b;
                style = st;
            } else if (f != fg || b != bg || st != style) {
                break;
            }
            if (!c->ch || c->ch == ' ' || (c->attr & AT_SPACER))
                continue;
            XftFont *font = r->font[(st & AT_BOLD ? 1 : 0) | (st & AT_ITALIC ? 2 : 0)];
            if (!font || !XftCharExists(r->dpy, font, c->ch))
                font = XftCharExists(r->dpy, r->font[0], c->ch) ? r->font[0] : find_fallback(r, c->ch);
            spec[k++] = (XftCharFontSpec){
                .font = font, .ucs4 = c->ch, .x = (short)(PAD + x * r->cw), .y = (short)(y + r->ascent),
            };
            if (c->comb) {
                spec[k] = spec[k - 1];
                spec[k].ucs4 = c->comb;
                if (!XftCharExists(r->dpy, spec[k].font, c->comb))
                    spec[k].font = find_fallback(r, c->comb);
                k++;
            }
        }
        rect(r, bg, PAD + start * r->cw, y, (x - start) * r->cw, r->ch);
        if (k)
            XftDrawCharFontSpec(r->draw, color(r, fg), spec, k);
        if (style & AT_UNDER)
            rect(r, fg, PAD + start * r->cw, y + r->ascent + 1, (x - start) * r->cw, 1);
        if (style & AT_STRIKE)
            rect(r, fg, PAD + start * r->cw, y + r->ascent * 2 / 3, (x - start) * r->cw, 1);
    }
    if (cursor_col >= 0 && (!focused || vt->cursor_style > 2)) {
        int x = PAD + cursor_col * r->cw;
        if (focused && vt->cursor_style <= 4) {
            rect(r, r->cursor, x, y + r->ch - 2, r->cw, 2);
        } else if (focused) {
            rect(r, r->cursor, x, y, 2, r->ch);
        } else {
            rect(r, r->cursor, x, y, r->cw, 1);
            rect(r, r->cursor, x, y + r->ch - 1, r->cw, 1);
            rect(r, r->cursor, x, y, 1, r->ch);
            rect(r, r->cursor, x + r->cw - 1, y, 1, r->ch);
        }
    }
}

void render_frame(Render *r, VT *vt, uint64_t view, const Selection *sel, bool focused,
                  const TabLabel *tabs, int ntabs, bool full)
{
    int bar = render_bar_h(r), top = bar + PAD;
    uint64_t screen_top = vt_screen_top(vt);
    full = full || vt->all_dirty || view != r->last_view || sel->active;
    if (full)
        rect(r, r->bg, 0, bar, r->w, r->h - bar);
    int cursor_row = -1;
    if (vt->show_cursor && screen_top + (uint64_t)vt->cur.y >= view &&
        screen_top + (uint64_t)vt->cur.y < view + (uint64_t)vt->rows)
        cursor_row = (int)(screen_top + (uint64_t)vt->cur.y - view);
    for (int i = 0; i < vt->rows; i++) {
        const Row *row = vt_line(vt, view + (uint64_t)i);
        if (full || (row && row->dirty) || i == cursor_row || i == r->last_cursor_row)
            draw_cells(r, vt, row, view + (uint64_t)i, top + i * r->ch, sel,
                       i == cursor_row ? vt->cur.x : -1, focused);
    }
    for (int i = 0; i < vt->rows; i++)
        vt->screen[i].dirty = false;
    vt->all_dirty = false;
    r->last_view = view;
    r->last_cursor_row = cursor_row;

    /* scroll position */
    int track = r->h - bar, total = vt->sb_len + vt->rows;
    rect(r, r->bg, r->w - SCROLLBAR, bar, SCROLLBAR, track);
    if (vt->sb_len && !vt->is_alt) {
        int size = track * vt->rows / total;
        if (size < 20)
            size = 20;
        int pos = (int)((double)(track - size) * (double)(view - vt_first(vt)) / vt->sb_len);
        rect(r, mix(r->fg, r->bg, 35), r->w - SCROLLBAR, bar + pos, SCROLLBAR, size);
    }
    draw_bar(r, tabs, ntabs);
    render_expose(r);
}

void render_expose(Render *r)
{
    if (r->back)
        XCopyArea(r->dpy, r->back, r->win, r->gc, 0, 0, (unsigned)r->w, (unsigned)r->h, 0, 0);
}
