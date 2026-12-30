/*
 * vt.h - terminal emulator core: a byte stream goes in, a grid of cells comes
 * out. Knows nothing about X11, processes or the shell.
 */
#ifndef MT_VT_H
#define MT_VT_H

#include "util.h"

enum {
    AT_BOLD = 1, AT_DIM = 2, AT_ITALIC = 4, AT_UNDER = 8, AT_REVERSE = 16,
    AT_HIDDEN = 32, AT_STRIKE = 64,
    AT_WIDE = 256,              /* first half of a double-width character */
    AT_SPACER = 512,            /* second half */
};

/* Colours: 0 = default, else a tag plus a palette index or 0xRRGGBB. */
#define COL_INDEX 0x01000000u
#define COL_RGB 0x02000000u

typedef struct {
    uint32_t ch;                /* 0 = empty */
    uint32_t comb;              /* one combining mark, 0 = none */
    uint32_t fg, bg;
    uint16_t attr;
} Cell;

typedef struct {
    Cell *c;
    int n;                      /* cells present; the rest of the row is empty */
    bool wrapped;               /* continues on the next row */
    bool dirty;
} Row;

typedef struct {
    int x, y;
    bool wrapnext, origin;
    Cell pen;                   /* colours and attributes for new text */
    uint8_t charset[2], gl;
} VtCursor;

typedef enum { MOUSE_OFF, MOUSE_CLICK, MOUSE_DRAG, MOUSE_ALL } MouseMode;

typedef struct VT {
    int cols, rows;
    Row *screen;                /* active: either main or alt */
    Row *main, *alt;
    bool is_alt;
    VtCursor cur, saved[2];       /* saved cursor of main and alt */
    int top, bot;               /* scroll region, inclusive */
    bool *tabs;

    Row *sb;                    /* scrollback ring */
    int sb_cap, sb_head, sb_len;
    uint64_t dropped;           /* lines ever lost from the scrollback */

    bool autowrap, insert, newline_mode, show_cursor, reverse_screen;
    bool app_cursor, app_keypad, bracketed_paste, focus_events, sgr_mouse, alt_scroll;
    MouseMode mouse;
    int cursor_style;           /* DECSCUSR value */

    enum { VS_GROUND, VS_ESC, VS_ESC_INTER, VS_CSI, VS_OSC, VS_STRING } state;
    int params[32], nparams;
    uint32_t subparam;          /* bit i: params[i] was joined with ':' */
    char prefix, inter;
    bool str_esc;
    Buf osc;
    char u8[4];
    int u8_len, u8_need;
    uint32_t last;              /* for REP */

    Buf reply;                  /* bytes to send back to the program */
    char *title;                /* set by OSC 0/2, NULL when unset */
    bool title_changed, bell, all_dirty;
    uint32_t def_fg, def_bg;    /* 0xRRGGBB, reported by OSC 10/11 */
} VT;

VT *vt_new(int cols, int rows, int scrollback);
void vt_free(VT *vt);
void vt_feed(VT *vt, const char *data, size_t n);
void vt_resize(VT *vt, int cols, int rows);
void vt_reset_modes(VT *vt);            /* undo what a crashed program left set */

/*
 * Lines are addressed by absolute numbers that stay valid while text scrolls:
 * [vt_first(), vt_first() + scrollback) is history, vt_screen_top() is row 0.
 */
uint64_t vt_first(const VT *vt);
uint64_t vt_screen_top(const VT *vt);
const Row *vt_line(const VT *vt, uint64_t abs);     /* NULL when out of range */
/* Text between two cell positions; wrapped rows are joined. */
char *vt_text(const VT *vt, uint64_t l1, int c1, uint64_t l2, int c2);

/* Used by the line editor, which draws on the grid directly. */
void vt_goto(VT *vt, int x, int y);
void vt_clear_below(VT *vt);            /* from the start of the cursor row */
void vt_newline(VT *vt);                /* CR LF */
void vt_blit(VT *vt, const VT *src, int from, int to);  /* copy rows at the cursor */
void vt_push_screen(VT *vt);            /* scroll everything into history */

#endif
