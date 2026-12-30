/* render.h - fonts, colours and drawing. */
#ifndef MT_RENDER_H
#define MT_RENDER_H

#include <X11/Xft/Xft.h>
#include <X11/Xlib.h>

#include "config.h"
#include "vt.h"

#define PAD 6                   /* margin around the text */

typedef struct Render Render;

typedef struct {
    bool active;
    uint64_t l1, l2;            /* absolute lines, l1:c1 before l2:c2 */
    int c1, c2;
} Selection;

typedef struct {
    const char *label;
    bool active, activity;
} TabLabel;

Render *render_new(Display *dpy, Window win, const Config *cfg);    /* NULL: no font */
void render_free(Render *r);
bool render_set_font(Render *r, const char *name, double size);
void render_set_colors(Render *r, const Config *cfg);
void render_resize(Render *r, int width, int height);
int render_cell_w(const Render *r);
int render_cell_h(const Render *r);
int render_bar_h(const Render *r);

typedef enum { HIT_NONE, HIT_TAB, HIT_CLOSE, HIT_PLUS } HitKind;
HitKind render_hit(const Render *r, int ntabs, int x, int y, int *index);

/* Draw one frame. `view` is the first absolute line shown. */
void render_frame(Render *r, VT *vt, uint64_t view, const Selection *sel, bool focused,
                  const TabLabel *tabs, int ntabs, bool full);
void render_expose(Render *r);      /* copy the last frame again */

#endif
