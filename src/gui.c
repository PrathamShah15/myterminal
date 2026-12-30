/*
 * gui.c - the X11 window: event loop, tabs, keyboard, mouse and clipboard.
 *
 * This is the only file that talks to the X server. Tabs live in threads or in
 * child processes (see spawn_tab) and are reached through pipes, so the loop is
 * one poll() over the X connection, the tab pipes and a signal pipe. With
 * nothing to do it sleeps without a timeout.
 */
#include "gui.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "edit.h"
#include "render.h"
#include "tab.h"

#define MAX_TABS 64
#define EDIT_MAX 65536           /* longest paste into a command line */
#define FRAME_MS 12             /* redraw at most this often */
#define READ_BUDGET (256 * 1024) /* bytes taken from one tab per round */

typedef enum { ST_RUNNING, ST_PROMPT, ST_DEAD } TabState;

typedef struct {
    int number;
    pid_t pid;                  /* process mode only */
    int rfd, wfd;
    Buf rx, tx;
    VT *vt;
    TabState state;
    bool finished;              /* M_EXIT received */
    char *cwd, *prompt, *label;

    Editor ed, term;            /* command line; Ctrl+R search term */
    bool searching;
    Completion menu;
    bool menu_open;
    size_t pick;                /* digits typed so far */

    /* where the command line is drawn, and where output continues */
    bool drawn, resume, resume_wrap;
    uint64_t edit_line, resume_line;
    int resume_x;

    bool follow;                /* view sticks to the bottom */
    uint64_t view;
    Selection sel;
    bool activity;
    uint64_t sent;              /* M_INPUT bytes sent to the tab */
    InputAck ack;               /* what it has seen of them */
    Buf ahead;                  /* returned keys, complete once ack catches up */
    Buf held;                   /* HeldKey: typed at the prompt before that */
    unsigned prompts;           /* prompts received, for the tests */
} Tab;

typedef struct {
    KeySym key;
    unsigned mods;
    int n;
    char text[128];
} HeldKey;

typedef struct {
    Display *dpy;
    Window win;
    XIM im;
    XIC ic;
    Render *r;
    Config cfg;
    char *rc;
    double font_size;
    int width, height, cols, rows;
    bool process_mode, running, focused;
    bool want_dump;
    bool frame, full;           /* something / everything must be redrawn */
    int64_t last_frame;
    History *hist;
    Tab *tabs[MAX_TABS];
    int ntabs, active, next_number;

    Atom clipboard, utf8, targets, text, incr, paste_prop, wm_delete, wm_protocols, net_name;
    char *owned[2];             /* our PRIMARY and CLIPBOARD contents */
    Buf incoming;               /* incremental paste */
    bool receiving;
    int paste_tab;              /* number of the tab that asked */

    bool selecting;
    uint64_t anchor_l;
    int anchor_c, clicks;
    Time last_click;
    int click_x, click_y, mouse_button;
} Gui;

static int signal_pipe[2] = {-1, -1};
static sem_t worker_done;

/* ---- tabs: threads or processes --------------------------------------- */

/* Close every descriptor from 3 up except these two. */
static void keep_only(int a, int b)
{
    int lo = a < b ? a : b, hi = a < b ? b : a;
    for (int fd = 3; fd < hi; fd++)
        if (fd != lo)
            close(fd);
    close_from(hi + 1);
}

typedef struct {
    TabArgs *args;
    sem_t ready;
    bool ok;
} Launch;

/*
 * Thread mode. Tabs share the memory of one process, but each needs its own
 * working directory (`cd`), umask and descriptor table (`exec 2>file`, or
 * dup2() for a redirected builtin). unshare() gives exactly those to a thread
 * and needs no privileges, so no global lock around chdir() is required.
 */
static void *tab_thread(void *arg)
{
    Launch *l = arg;
    TabArgs *args = l->args;
    l->ok = unshare(CLONE_FS | CLONE_FILES) == 0;
    bool good = l->ok;
    if (good)
        keep_only(args->in, args->out);
    sem_post(&l->ready);            /* the GUI may now close the tab's ends */
    if (good) {
        tab_main(args);
        sem_post(&worker_done);
    }
    return NULL;
}

static bool spawn_thread(TabArgs *args)
{
    Launch l = {.args = args};
    pthread_t th;
    pthread_attr_t at;
    sigset_t all, old;
    sem_init(&l.ready, 0, 0);
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 32u << 20);  /* deep shell recursion */
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);   /* signals belong to the GUI */
    int e = pthread_create(&th, &at, tab_thread, &l);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    pthread_attr_destroy(&at);
    if (e == 0)
        while (sem_wait(&l.ready) < 0) { }
    sem_destroy(&l.ready);
    if (e == 0 && !l.ok)
        errno = EPERM;
    return e == 0 && l.ok;
}

/* Process mode: the tab is a fork of the GUI that never touches X11 again. */
static pid_t spawn_process(TabArgs *args)
{
    pid_t pid = fork();
    if (pid == 0) {
        keep_only(args->in, args->out);
        tab_main(args);
        _exit(0);
    }
    return pid;
}

static Tab *active_tab(Gui *g) { return g->tabs[g->active]; }

static void flush_tx(Tab *t)
{
    while (t->tx.len && t->wfd >= 0) {
        ssize_t w = write(t->wfd, t->tx.s, t->tx.len);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN)
                t->tx.len = 0;      /* the tab is gone; its EOF follows */
            return;
        }
        buf_consume(&t->tx, (size_t)w);
    }
}

/* Never blocks: what the pipe does not take now waits in tx. */
static void send_tab(Tab *t, MsgType type, const void *data, size_t n)
{
    if (t->wfd < 0)
        return;
    if (type == M_INPUT)
        t->sent += n;
    for (const char *p = data; type == M_INPUT && n > MSG_CHUNK; p += MSG_CHUNK, n -= MSG_CHUNK, data = p)
        msg_append(&t->tx, type, p, MSG_CHUNK);
    msg_append(&t->tx, type, data, n);
    flush_tx(t);
}

static void send_size(Gui *g, Tab *t)
{
    int size[2] = {g->cols, g->rows};
    send_tab(t, M_RESIZE, size, sizeof size);
}

static void set_label(Tab *t)
{
    const char *home = getenv("HOME"), *cwd = t->cwd ? t->cwd : "";
    size_t n = home ? strlen(home) : 0;
    Buf b = {0};
    buf_printf(&b, "%d: ", t->number);
    if (t->state == ST_RUNNING && t->vt->title) {
        buf_adds(&b, t->vt->title);
    } else if (n > 1 && strncmp(cwd, home, n) == 0 && (cwd[n] == '/' || !cwd[n])) {
        buf_addc(&b, '~');
        buf_adds(&b, cwd + n);
    } else {
        buf_adds(&b, cwd);
    }
    free(t->label);
    t->label = buf_steal(&b);
}

static void set_window_title(Gui *g)
{
    Buf b = {0};
    buf_printf(&b, "%s - MyTerminal", g->ntabs ? active_tab(g)->label : "");
    XStoreName(g->dpy, g->win, b.s);
    XChangeProperty(g->dpy, g->win, g->net_name, g->utf8, 8, PropModeReplace,
                    (unsigned char *)b.s, (int)b.len);
    buf_free(&b);
}

static void select_tab(Gui *g, int i)
{
    if (i < 0 || i >= g->ntabs)
        return;
    g->active = i;
    g->tabs[i]->activity = false;
    g->selecting = false;
    g->frame = g->full = true;
    set_window_title(g);
}

static void tab_free(Tab *t)
{
    if (t->rfd >= 0) close(t->rfd);
    if (t->wfd >= 0) close(t->wfd);
    buf_free(&t->rx);
    buf_free(&t->tx);
    buf_free(&t->ahead);
    buf_free(&t->held);
    vt_free(t->vt);
    free(t->cwd);
    free(t->prompt);
    free(t->label);
    ed_free(&t->ed);
    ed_free(&t->term);
    completion_free(&t->menu);
    free(t);
}

static void tab_print(Gui *g, Tab *t, const char *data, size_t n);

static void open_tab(Gui *g)
{
    if (g->ntabs == MAX_TABS)
        return;
    int in[2], out[2];
    if (!pipe_high(in))
        return;
    if (!pipe_high(out)) {
        close(in[0]);
        close(in[1]);
        return;
    }
    Tab *t = xcalloc(1, sizeof *t);
    t->number = ++g->next_number;
    t->cwd = g->ntabs && active_tab(g)->cwd ? xstrdup(active_tab(g)->cwd) : getcwd(NULL, 0);
    t->vt = vt_new(g->cols, g->rows, g->cfg.scrollback);
    t->vt->def_fg = g->cfg.fg;
    t->vt->def_bg = g->cfg.bg;
    t->follow = true;
    t->rfd = out[0];
    t->wfd = in[1];

    TabArgs *a = xcalloc(1, sizeof *a);
    *a = (TabArgs){.in = in[0], .out = out[1], .cols = g->cols, .rows = g->rows, .hist = g->hist,
                   .cwd = t->cwd ? xstrdup(t->cwd) : NULL, .rc = xstrdup(g->rc)};
    bool good;
    if (g->process_mode) {
        t->pid = spawn_process(a);
        good = t->pid > 0;
    } else {
        good = spawn_thread(a);
    }
    int e = errno;
    if (g->process_mode || !good) { /* a thread frees its own arguments */
        free(a->cwd);
        free(a->rc);
        free(a);
    }
    close(in[0]);
    close(out[1]);
    if (good) {
        set_nonblock(t->rfd, true);
        set_nonblock(t->wfd, true);
    } else {
        close(t->rfd);
        close(t->wfd);
        t->rfd = t->wfd = -1;
        t->state = ST_DEAD;
    }
    set_label(t);
    g->tabs[g->ntabs++] = t;
    select_tab(g, g->ntabs - 1);
    if (!good) {
        Buf b = {0};
        buf_printf(&b, "Could not start a tab: %s\r\nPress Enter to close it.\r\n", strerror(e));
        tab_print(g, t, b.s, b.len);
        buf_free(&b);
    }
}

/*
 * Collect a tab process whose pipes were closed. It normally ends at once, but
 * must never hold up the window, so it gets half a second.
 */
static void reap_tab(pid_t pid)
{
    if (pid <= 0)
        return;
    for (int i = 0; i < 100; i++) {
        pid_t r = waitpid(pid, NULL, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR))
            return;
        nanosleep(&(struct timespec){.tv_nsec = 5000000}, NULL);
    }
    kill(pid, SIGKILL);             /* its jobs get SIGHUP from the kernel */
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) { }
}

static void remove_tab(Gui *g, int i)
{
    Tab *t = g->tabs[i];
    pid_t pid = t->pid;
    tab_free(t);                    /* closing the pipes tells the tab to end */
    memmove(g->tabs + i, g->tabs + i + 1, (size_t)(g->ntabs - i - 1) * sizeof *g->tabs);
    g->ntabs--;
    reap_tab(pid);
    if (!g->ntabs) {
        g->running = false;
        return;
    }
    if (g->active > i || g->active == g->ntabs)
        g->active--;
    select_tab(g, g->active);
}

/* ---- the command line on the grid ------------------------------------- */

static void erase_edit(Tab *t)
{
    if (!t->drawn)
        return;
    VT *vt = t->vt;
    uint64_t top = vt_screen_top(vt);
    vt_goto(vt, 0, t->edit_line > top ? (int)(t->edit_line - top) : 0);
    vt_clear_below(vt);
    if (t->resume && t->resume_line >= top) {
        vt_goto(vt, t->resume_x, (int)(t->resume_line - top));
        vt->cur.wrapnext = t->resume_wrap;
    }
    t->drawn = false;
}

static void feed_text(VT *vt, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '\n') {
            vt_feed(vt, "\r\n", 2);
        } else if ((unsigned char)c < 0x20 && c != '\t') {
            char caret[2] = {'^', (char)(c + '@')};
            vt_feed(vt, caret, 2);
        } else {
            vt_feed(vt, &c, 1);
        }
    }
}

static void feed_menu(const Tab *t, VT *vt, int max_rows)
{
    int used = 0;
    Buf b = {0};
    size_t shown = 0;
    for (size_t i = 0; i < t->menu.show.n; i++) {
        char num[32];
        int len = snprintf(num, sizeof num, "%zu. ", i + 1) + 2;
        const char *s = t->menu.show.v[i];
        for (size_t k = 0, n = strlen(s); k < n;) {
            uint32_t c;
            k += (size_t)utf8_decode(s + k, n - k, &c);
            len += char_width(c);
        }
        if (used && used % vt->cols + len > vt->cols)
            used += vt->cols - used % vt->cols;
        if (used / vt->cols >= max_rows)
            break;
        if (used && used % vt->cols == 0)
            buf_adds(&b, "\r\n");
        buf_printf(&b, "\033[36m%s\033[0m", num);
        for (; *s; s++)
            buf_addc(&b, (unsigned char)*s < 0x20 ? '?' : *s);
        buf_adds(&b, "  ");
        used += len;
        shown++;
    }
    if (shown < t->menu.show.n)
        buf_printf(&b, "\r\n\033[2m... %zu more, type further to narrow them down\033[0m",
                   t->menu.show.n - shown);
    if (t->pick)
        buf_printf(&b, "\033[1m[%zu]\033[0m", t->pick);
    vt_feed(vt, "\r\n", 2);
    vt_feed(vt, buf_str(&b), b.len);
    buf_free(&b);
}

/*
 * Draw prompt, text and completion list. The layout is produced by a scratch
 * emulator of the same width, so wrapping, wide characters and escape codes in
 * the prompt follow exactly the same rules as ordinary output.
 */
static void draw_edit(Tab *t)
{
    VT *vt = t->vt;
    if (t->state != ST_PROMPT)
        return;
    const char *prompt = t->searching ? "Enter search term: " : t->prompt;
    const Editor *e = t->searching ? &t->term : &t->ed;
    size_t total = strlen(prompt) + e->text.len * 2;
    int need = (int)(total * 2 / (size_t)vt->cols) + 4 + (t->menu_open ? vt->rows : 0);
    for (size_t i = 0; i < e->text.len; i++)
        need += e->text.s[i] == '\n' || e->text.s[i] == '\t';
    for (const char *p = prompt; *p; p++)
        need += *p == '\n';
    VT *s = vt_new(vt->cols, need, 0);
    feed_text(s, "", 0);
    for (const char *p = prompt; *p; p++) {
        if (*p == '\n')
            vt_feed(s, "\r", 1);
        vt_feed(s, p, 1);
    }
    vt_feed(s, "\033[0m", 4);
    feed_text(s, buf_str(&e->text), e->cur);
    int cx = s->cur.x, cy = s->cur.y;
    if (s->cur.wrapnext)
        cx = 0, cy++;
    feed_text(s, buf_str(&e->text) + e->cur, e->text.len - e->cur);
    int rows = s->cur.y + 1;
    if (rows <= cy)
        rows = cy + 1;
    if (t->menu_open) {
        feed_menu(t, s, vt->rows - rows > 6 ? vt->rows - rows - 2 : 4);
        if (rows <= s->cur.y)
            rows = s->cur.y + 1;
    }
    if (!t->drawn) {
        t->resume = vt->cur.x > 0 || vt->cur.wrapnext;
        if (t->resume) {
            t->resume_x = vt->cur.x;
            t->resume_wrap = vt->cur.wrapnext;
            t->resume_line = vt_screen_top(vt) + (uint64_t)vt->cur.y;
            vt_newline(vt);
        }
        t->edit_line = vt_screen_top(vt) + (uint64_t)vt->cur.y;
    }
    /* rows of a very tall command that already scrolled away stay there */
    int64_t gone = (int64_t)(vt_screen_top(vt) - t->edit_line);
    if (gone < 0)
        gone = 0;
    if (gone >= rows) {
        gone = 0;
        t->edit_line = vt_screen_top(vt);
    }
    vt_goto(vt, 0, (int)((int64_t)t->edit_line + gone - (int64_t)vt_screen_top(vt)));
    vt_clear_below(vt);
    vt_blit(vt, s, (int)gone, rows);
    int64_t y = (int64_t)t->edit_line + cy - (int64_t)vt_screen_top(vt);
    vt_goto(vt, cx, y < 0 ? 0 : (int)y);
    vt_free(s);
    t->drawn = true;
}

static void close_menu(Tab *t)
{
    if (t->menu_open)
        completion_free(&t->menu);
    t->menu_open = false;
    t->pick = 0;
}

static void refresh(Gui *g, Tab *t)
{
    draw_edit(t);
    t->follow = true;
    t->sel.active = false;
    g->frame = true;
}

/* Leave the finished command line on screen and move below it. */
static void leave_edit(Gui *g, Tab *t, const char *suffix)
{
    Editor *e = t->searching ? &t->term : &t->ed;
    close_menu(t);
    e->cur = e->text.len;
    draw_edit(t);
    vt_feed(t->vt, suffix, strlen(suffix));
    vt_newline(t->vt);
    t->drawn = false;
    t->state = ST_RUNNING;
    t->follow = true;
    t->sel.active = false;
    g->frame = true;
}

static void submit(Gui *g, Tab *t)
{
    leave_edit(g, t, "");
    if (t->searching) {
        t->searching = false;
        if (t->term.text.len) {
            send_tab(t, M_SEARCH, t->term.text.s, t->term.text.len);
        } else {
            t->state = ST_PROMPT;       /* nothing to look for */
            refresh(g, t);
        }
        ed_clear(&t->term);
        return;
    }
    send_tab(t, M_LINE, buf_str(&t->ed.text), t->ed.text.len);
    ed_clear(&t->ed);
}

/* Text from the tab (or a notice of ours) while a command line may be shown. */
static void tab_print(Gui *g, Tab *t, const char *data, size_t n)
{
    erase_edit(t);
    vt_feed(t->vt, data, n);
    if (t->vt->reply.len) {
        if (t->state == ST_RUNNING)
            send_tab(t, M_INPUT, t->vt->reply.s, t->vt->reply.len);
        t->vt->reply.len = 0;
    }
    if (t->vt->title_changed) {
        t->vt->title_changed = false;
        set_label(t);
        if (t == active_tab(g))
            set_window_title(g);
    }
    if (g->ntabs && t != active_tab(g))
        t->activity = true;
    g->frame = true;
}

/* ---- completion ------------------------------------------------------- */

static void apply_completion(Tab *t, const char *word)
{
    Editor *e = &t->ed;
    size_t n = strlen(word);
    if (n && word[n - 1] == ' ' && e->cur < e->text.len && e->text.s[e->cur] == ' ')
        n--;                            /* there is a space already */
    size_t start = t->menu.start;
    size_t rest = e->text.len - e->cur;
    memmove(e->text.s + start, e->text.s + e->cur, rest + 1);
    e->text.len = start + rest;
    e->cur = start;
    ed_insert(e, word, n);
}

static void start_completion(Gui *g, Tab *t)
{
    close_menu(t);
    complete(buf_str(&t->ed.text), t->ed.cur, t->cwd ? t->cwd : "/", getenv("HOME"), getenv("PATH"),
             &t->menu);
    if (t->menu.show.n == 1) {
        apply_completion(t, t->menu.insert.v[0]);
        completion_free(&t->menu);
    } else if (t->menu.show.n > 1) {
        apply_completion(t, t->menu.common);
        t->menu_open = true;
    } else {
        completion_free(&t->menu);
    }
    refresh(g, t);
}

/* Digits choose from the list. False: the key was not meant for the menu. */
static bool menu_key(Gui *g, Tab *t, KeySym key, const char *s, int n)
{
    size_t count = t->menu.show.n;
    bool enter = key == XK_Return || key == XK_KP_Enter;
    if (n == 1 && *s >= '0' && *s <= '9') {
        size_t v = t->pick * 10 + (size_t)(*s - '0');
        if (v == 0 || v > count)
            return true;                /* no such entry */
        t->pick = v;
        enter = v * 10 > count;
        if (!enter) {
            refresh(g, t);
            return true;
        }
    } else if (key == XK_BackSpace && t->pick) {
        t->pick /= 10;
        refresh(g, t);
        return true;
    } else if (key == XK_Escape) {
        close_menu(t);
        refresh(g, t);
        return true;
    }
    if (enter && t->pick) {
        apply_completion(t, t->menu.insert.v[t->pick - 1]);
        close_menu(t);
        refresh(g, t);
        return true;
    }
    close_menu(t);
    return false;
}

/* ---- actions ---------------------------------------------------------- */

static void scroll_view(Gui *g, Tab *t, int lines)      /* >0 = older */
{
    uint64_t first = vt_first(t->vt), top = vt_screen_top(t->vt);
    if (t->vt->is_alt)
        return;
    int64_t v = (int64_t)(t->follow ? top : t->view) - lines;
    if (v < (int64_t)first)
        v = (int64_t)first;
    t->follow = v >= (int64_t)top;
    t->view = t->follow ? top : (uint64_t)v;
    g->frame = true;
}

static void own_selection(Gui *g, int which, char *text, Time time)
{
    free(g->owned[which]);
    g->owned[which] = text;
    XSetSelectionOwner(g->dpy, which ? g->clipboard : XA_PRIMARY, g->win, time);
}

static char *selected_text(const Tab *t)
{
    const Selection *s = &t->sel;
    return s->active ? vt_text(t->vt, s->l1, s->c1, s->l2, s->c2) : NULL;
}

static void request_paste(Gui *g, Atom sel, Time time)
{
    g->paste_tab = active_tab(g)->number;
    XDeleteProperty(g->dpy, g->win, g->paste_prop);
    XConvertSelection(g->dpy, sel, g->utf8, g->paste_prop, g->win, time);
}

static void resize_grid(Gui *g);

static void set_font_size(Gui *g, double size)
{
    if (size < 4 || size > 96 || !render_set_font(g->r, g->cfg.font, size))
        return;
    g->font_size = size;
    resize_grid(g);
}

static void set_size_hints(Gui *g)
{
    XSizeHints h = {.flags = PResizeInc | PBaseSize | PMinSize};
    h.width_inc = render_cell_w(g->r);
    h.height_inc = render_cell_h(g->r);
    h.base_width = PAD * 2;
    h.base_height = render_bar_h(g->r) + PAD * 2;
    h.min_width = h.base_width + h.width_inc * 10;
    h.min_height = h.base_height + h.height_inc * 3;
    XSetWMNormalHints(g->dpy, g->win, &h);
}

/* Recompute columns and rows from the window and font size. */
static void resize_grid(Gui *g)
{
    int cols = (g->width - PAD * 2) / render_cell_w(g->r);
    int rows = (g->height - render_bar_h(g->r) - PAD * 2) / render_cell_h(g->r);
    if (cols < 2) cols = 2;
    if (rows < 1) rows = 1;
    render_resize(g->r, g->width, g->height);
    set_size_hints(g);
    g->frame = g->full = true;
    if (cols == g->cols && rows == g->rows)
        return;
    g->cols = cols;
    g->rows = rows;
    for (int i = 0; i < g->ntabs; i++) {
        Tab *t = g->tabs[i];
        erase_edit(t);
        vt_resize(t->vt, cols, rows);
        t->sel.active = false;
        t->follow = true;
        draw_edit(t);
        send_size(g, t);
    }
}

static void reload_config(Gui *g, Tab *t)
{
    Buf report = {0};
    config_load(&g->cfg, g->rc, &report);
    render_set_colors(g->r, &g->cfg);
    set_font_size(g, g->cfg.font_size);
    for (int i = 0; i < g->ntabs; i++) {
        g->tabs[i]->vt->def_fg = g->cfg.fg;
        g->tabs[i]->vt->def_bg = g->cfg.bg;
        send_tab(g->tabs[i], M_RELOAD, NULL, 0);
    }
    for (char *s = report.s; s && *s;) {
        size_t n = strcspn(s, "\n");
        tab_print(g, t, "\033[33mconfig: ", 13);
        tab_print(g, t, s, n);
        tab_print(g, t, "\033[0m\r\n", 6);
        s += n + (s[n] == '\n');
    }
    buf_free(&report);
    g->frame = g->full = true;
}

static bool global_action(Gui *g, Tab *t, int a, Time time)
{
    char sig;
    switch (a) {
    case ACT_COPY: {
        char *s = selected_text(t);
        if (s)
            own_selection(g, 1, s, time);
        return true;
    }
    case ACT_PASTE: request_paste(g, g->clipboard, time); return true;
    case ACT_NEW_TAB: open_tab(g); return true;
    case ACT_CLOSE_TAB: remove_tab(g, g->active); return true;
    case ACT_NEXT_TAB: select_tab(g, (g->active + 1) % g->ntabs); return true;
    case ACT_PREV_TAB: select_tab(g, (g->active + g->ntabs - 1) % g->ntabs); return true;
    case ACT_SCROLL_UP: scroll_view(g, t, g->rows - 1); return true;
    case ACT_SCROLL_DOWN: scroll_view(g, t, -(g->rows - 1)); return true;
    case ACT_FONT_BIGGER: set_font_size(g, g->font_size + 1); return true;
    case ACT_FONT_SMALLER: set_font_size(g, g->font_size - 1); return true;
    case ACT_FONT_RESET: set_font_size(g, g->cfg.font_size); return true;
    case ACT_INTERRUPT:
        if (t->state == ST_PROMPT) {
            bool was_search = t->searching;
            t->ahead.len = t->held.len = 0;     /* as a terminal does */
            leave_edit(g, t, "^C");
            ed_clear(&t->term);
            if (!was_search)
                ed_clear(&t->ed);
            t->searching = false;
            send_tab(t, M_CANCEL, NULL, 0);
            return true;
        }
        sig = SIGINT;
        break;
    case ACT_SUSPEND: sig = SIGTSTP; break;
    case ACT_QUIT: sig = SIGQUIT; break;
    default: return false;
    }
    if (t->state == ST_RUNNING) {
        /* the shell in the tab delivers it with kill() */
        send_tab(t, M_SIGNAL, &sig, 1);
        t->follow = true;
        g->frame = true;
    }
    return true;
}

static void edit_action(Gui *g, Tab *t, int a)
{
    Editor *e = t->searching ? &t->term : &t->ed;
    switch (a) {
    case ACT_LEFT: ed_left(e); break;
    case ACT_RIGHT: ed_right(e); break;
    case ACT_LINE_START: e->cur = 0; break;
    case ACT_LINE_END: e->cur = e->text.len; break;
    case ACT_WORD_LEFT: ed_word_left(e); break;
    case ACT_WORD_RIGHT: ed_word_right(e); break;
    case ACT_HIST_PREV:
    case ACT_HIST_NEXT:
        if (!t->searching)
            ed_history(e, g->hist, a == ACT_HIST_PREV ? -1 : 1);
        break;
    case ACT_KILL_START: ed_kill_start(e); break;
    case ACT_KILL_END: ed_kill_end(e); break;
    case ACT_DELETE_WORD: ed_kill_word(e); break;
    case ACT_YANK: ed_yank(e); break;
    case ACT_CLEAR:
        erase_edit(t);
        vt_push_screen(t->vt);
        break;
    case ACT_EOF:
        if (e->text.len) {
            ed_delete(e);
            break;
        }
        if (t->searching) {
            t->searching = false;
            break;
        }
        leave_edit(g, t, "");
        send_tab(t, M_EOF, NULL, 0);
        return;
    case ACT_SEARCH:
        if (!t->searching) {
            ed_clear(&t->term);
            t->searching = true;
        }
        break;
    case ACT_COMPLETE:
        if (!t->searching) {
            start_completion(g, t);
            return;
        }
        break;
    default: return;
    }
    refresh(g, t);
}

/* ---- keyboard --------------------------------------------------------- */

/* What a program expects to receive for a key, following xterm. */
static void key_bytes(const VT *vt, KeySym key, unsigned mods, const char *text, int n, Buf *out)
{
    int m = 1 + (mods & MOD_SHIFT ? 1 : 0) + (mods & MOD_ALT ? 2 : 0) + (mods & MOD_CTRL ? 4 : 0);
    char letter = 0;
    int tilde = 0;
    bool ss3 = vt->app_cursor;
    switch (key) {
    case XK_Up: letter = 'A'; break;
    case XK_Down: letter = 'B'; break;
    case XK_Right: letter = 'C'; break;
    case XK_Left: letter = 'D'; break;
    case XK_Home: letter = 'H'; break;
    case XK_End: letter = 'F'; break;
    case XK_KP_Up: letter = 'A'; break;
    case XK_KP_Down: letter = 'B'; break;
    case XK_KP_Right: letter = 'C'; break;
    case XK_KP_Left: letter = 'D'; break;
    case XK_KP_Home: letter = 'H'; break;
    case XK_KP_End: letter = 'F'; break;
    case XK_F1: letter = 'P'; ss3 = true; break;
    case XK_F2: letter = 'Q'; ss3 = true; break;
    case XK_F3: letter = 'R'; ss3 = true; break;
    case XK_F4: letter = 'S'; ss3 = true; break;
    case XK_Insert: case XK_KP_Insert: tilde = 2; break;
    case XK_Delete: case XK_KP_Delete: tilde = 3; break;
    case XK_Prior: case XK_KP_Prior: tilde = 5; break;
    case XK_Next: case XK_KP_Next: tilde = 6; break;
    case XK_F5: tilde = 15; break;
    case XK_F6: tilde = 17; break;
    case XK_F7: tilde = 18; break;
    case XK_F8: tilde = 19; break;
    case XK_F9: tilde = 20; break;
    case XK_F10: tilde = 21; break;
    case XK_F11: tilde = 23; break;
    case XK_F12: tilde = 24; break;
    case XK_ISO_Left_Tab: buf_adds(out, "\033[Z"); return;
    case XK_BackSpace:
        if (mods & MOD_ALT)
            buf_addc(out, '\033');
        buf_addc(out, mods & MOD_CTRL ? '\b' : 0x7F);
        return;
    default: break;
    }
    if (key == XK_Tab && (mods & MOD_SHIFT)) {
        buf_adds(out, "\033[Z");
    } else if (letter) {
        if (m > 1)
            buf_printf(out, "\033[1;%d%c", m, letter);
        else
            buf_printf(out, "\033%c%c", ss3 ? 'O' : '[', letter);
    } else if (tilde) {
        if (m > 1)
            buf_printf(out, "\033[%d;%d~", tilde, m);
        else
            buf_printf(out, "\033[%d~", tilde);
    } else if (n > 0) {
        if (mods & MOD_ALT)
            buf_addc(out, '\033');
        buf_add(out, text, (size_t)n);
    }
}

static void prompt_key(Gui *g, Tab *t, KeySym key, unsigned mods, const char *s, int n)
{
    Editor *e = t->searching ? &t->term : &t->ed;
    if (t->menu_open && menu_key(g, t, key, s, n))
        return;
    int a = config_action(&g->cfg, key_normalize(mods, key), true);
    if (a >= ACT_EDIT_FIRST) {
        edit_action(g, t, a);
        return;
    }
    switch (key) {
    case XK_Return:
    case XK_KP_Enter: submit(g, t); return;
    case XK_BackSpace: ed_backspace(e); break;
    case XK_Delete:
    case XK_KP_Delete: ed_delete(e); break;
    case XK_Home:
    case XK_KP_Home: e->cur = 0; break;
    case XK_End:
    case XK_KP_End: e->cur = e->text.len; break;
    case XK_Escape: t->searching = false; break;
    default:
        if ((mods & MOD_ALT) && (key == XK_b || key == XK_f)) {
            if (key == XK_b)
                ed_word_left(e);
            else
                ed_word_right(e);
            break;
        }
        if ((mods & MOD_CTRL) && key == XK_h) {
            ed_backspace(e);
            break;
        }
        if (n <= 0 || (mods & (MOD_CTRL | MOD_ALT)) || (unsigned char)*s < 0x20 || *s == 0x7F)
            return;
        ed_insert(e, s, (size_t)n);
        e->browsing = false;            /* an edited entry is a new line */
    }
    refresh(g, t);
}

/* Keys typed while the previous command ran, returned by the tab. */
static void replay(Gui *g, Tab *t, const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        if (t->state != ST_PROMPT) {
            send_tab(t, M_INPUT, s + i, n - i);
            return;
        }
        unsigned char c = (unsigned char)s[i];
        if (c == '\r' || c == '\n') {
            prompt_key(g, t, XK_Return, 0, "", 0);
            i++;
        } else if (c == 0x7F) {
            prompt_key(g, t, XK_BackSpace, 0, "", 0);
            i++;
        } else if (c == '\t') {
            prompt_key(g, t, XK_Tab, 0, "", 0);
            i++;
        } else if (c == '\033') {
            static const KeySym arrows[] = {XK_Up, XK_Down, XK_Right, XK_Left};
            if (n - i >= 3 && (s[i + 1] == '[' || s[i + 1] == 'O')) {
                size_t k = i + 2;
                while (k < n && (unsigned char)s[k] < '@')
                    k++;
                if (k == i + 2 && s[k] >= 'A' && s[k] <= 'D')
                    prompt_key(g, t, arrows[s[k] - 'A'], 0, "", 0);
                i = k + 1;
            } else if (n - i >= 2 && s[i + 1] == ']') {
                /* a late answer to a colour query: skip to BEL or ESC \ */
                for (i += 2; i < n && s[i] != '\a' && s[i] != '\033'; i++) { }
                i += i < n && s[i] == '\033' ? 2 : 1;
            } else {
                i++;
            }
        } else if (c < 0x20) {
            prompt_key(g, t, (KeySym)(c + 0x60), MOD_CTRL, "", 0);
            i++;
        } else {
            uint32_t cp;
            int k = utf8_decode(s + i, n - i, &cp);
            prompt_key(g, t, 0, 0, s + i, k);
            i += (size_t)k;
        }
    }
}

static void run_key(Gui *g, Tab *t, KeySym key, unsigned mods, const char *text, int n)
{
    if (t->state == ST_PROMPT) {
        prompt_key(g, t, key, mods, text, n);
    } else if (t->state == ST_RUNNING) {
        Buf b = {0};
        key_bytes(t->vt, key, mods, text, n, &b);
        if (b.len) {
            send_tab(t, M_INPUT, b.s, b.len);
            if (!t->follow || t->sel.active)
                g->frame = true;
            t->follow = true;
            t->sel.active = false;
        }
        buf_free(&b);
    }
}

/* Are keys sent to the last command still on their way back? */
static bool keys_in_transit(const Tab *t)
{
    return t->state == ST_PROMPT && (t->ack.more || t->ack.received != t->sent);
}

/* Once all returned keys are here: edit them, then the ones typed since. */
static void settle_keys(Gui *g, Tab *t)
{
    if (t->state != ST_PROMPT || keys_in_transit(t))
        return;
    Buf ahead = t->ahead, held = t->held;
    t->ahead = t->held = (Buf){0};
    replay(g, t, buf_str(&ahead), ahead.len);
    for (size_t off = 0; off < held.len; off += sizeof(HeldKey)) {
        HeldKey k;
        memcpy(&k, held.s + off, sizeof k);
        run_key(g, t, k.key, k.mods, k.text, k.n);
    }
    buf_free(&ahead);
    buf_free(&held);
}

static void on_key(Gui *g, XKeyEvent *ev)
{
    char text[128];
    KeySym key = NoSymbol;
    int n;
    if (g->ic) {
        Status st;
        n = Xutf8LookupString(g->ic, ev, text, sizeof text - 1, &key, &st);
        if (st == XBufferOverflow || st == XLookupNone)
            return;
        if (st == XLookupChars)
            key = NoSymbol;
        if (st == XLookupKeySym)
            n = 0;
    } else {
        n = XLookupString(ev, text, sizeof text - 1, &key, NULL);
    }
    if (IsModifierKey(key))
        return;
    unsigned mods = (ev->state & ControlMask ? MOD_CTRL : 0) | (ev->state & Mod1Mask ? MOD_ALT : 0) |
                    (ev->state & ShiftMask ? MOD_SHIFT : 0);
    Tab *t = active_tab(g);
    if (t->state == ST_DEAD && (key == XK_Return || key == XK_KP_Enter)) {
        remove_tab(g, g->active);
        return;
    }
    if (mods == MOD_ALT && key >= XK_1 && key <= XK_9) {
        select_tab(g, (int)(key - XK_1));
        return;
    }
    int a = config_action(&g->cfg, key_normalize(mods, key), false);
    if (a >= 0 && global_action(g, t, a, ev->time))
        return;
    if (keys_in_transit(t)) {
        HeldKey k = {.key = key, .mods = mods, .n = n};
        if (n > 0)
            memcpy(k.text, text, (size_t)n);
        buf_add(&t->held, &k, sizeof k);
    } else {
        run_key(g, t, key, mods, text, n);
    }
}

/* ---- clipboard -------------------------------------------------------- */

static void paste(Gui *g, const char *s, size_t n)
{
    Tab *t = NULL;
    for (int i = 0; i < g->ntabs; i++)
        if (g->tabs[i]->number == g->paste_tab)
            t = g->tabs[i];
    if (!t || t->state == ST_DEAD || !n)
        return;
    Buf b = {0};
    bool prompt = t->state == ST_PROMPT;
    if (!prompt && t->vt->bracketed_paste)
        buf_adds(&b, "\033[200~");
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '\r' && i + 1 < n && s[i + 1] == '\n')
            continue;
        if (c == '\r' || c == '\n')
            buf_addc(&b, prompt ? '\n' : '\r');
        else if (((unsigned char)c >= 0x20 && c != 0x7F) || c == '\t')
            buf_addc(&b, c);            /* no control codes from a paste */
    }
    if (!prompt) {
        if (t->vt->bracketed_paste)
            buf_adds(&b, "\033[201~");
        send_tab(t, M_INPUT, b.s, b.len);
        t->follow = true;
    } else {
        /* several lines become one editable command; nothing runs by itself */
        if (b.len > EDIT_MAX)
            b.len = EDIT_MAX;
        while (b.len && b.s[b.len - 1] == '\n')
            b.len--;
        if (b.len) {
            close_menu(t);
            ed_insert(t->searching ? &t->term : &t->ed, b.s, b.len);
            refresh(g, t);
        }
    }
    buf_free(&b);
}

/* Read the paste property. Sets *type; returns false when it is absent. */
static bool take_property(Gui *g, Buf *out, Atom *type)
{
    unsigned long n, left = 1;
    long off = 0;
    int format;
    *type = None;
    while (left) {
        unsigned char *data = NULL;
        if (XGetWindowProperty(g->dpy, g->win, g->paste_prop, off, 65536, False, AnyPropertyType, type,
                               &format, &n, &left, &data) != Success)
            return false;
        if (data && format == 8)
            buf_add(out, data, n);
        off += (long)(n * (unsigned long)format / 32);
        if (data)
            XFree(data);
        if (!n)
            break;
    }
    XDeleteProperty(g->dpy, g->win, g->paste_prop);
    return *type != None;
}

static void on_selection_notify(Gui *g, const XSelectionEvent *ev)
{
    if (ev->property == None) {
        if (ev->target == g->utf8)      /* very old programs only offer STRING */
            XConvertSelection(g->dpy, ev->selection, XA_STRING, g->paste_prop, g->win, ev->time);
        return;
    }
    Buf b = {0};
    Atom type;
    if (take_property(g, &b, &type)) {
        if (type == g->incr) {          /* large data arrives in pieces */
            g->receiving = true;
            g->incoming.len = 0;
        } else {
            paste(g, buf_str(&b), b.len);
        }
    }
    buf_free(&b);
}

static void on_property(Gui *g, const XPropertyEvent *ev)
{
    if (!g->receiving || ev->atom != g->paste_prop || ev->state != PropertyNewValue)
        return;
    size_t before = g->incoming.len;
    Atom type;
    take_property(g, &g->incoming, &type);
    if (g->incoming.len == before) {    /* an empty piece ends the transfer */
        g->receiving = false;
        paste(g, buf_str(&g->incoming), g->incoming.len);
        buf_free(&g->incoming);
    }
}

static void on_selection_request(Gui *g, const XSelectionRequestEvent *rq)
{
    XSelectionEvent re = {
        .type = SelectionNotify, .display = rq->display, .requestor = rq->requestor,
        .selection = rq->selection, .target = rq->target, .time = rq->time,
    };
    Atom prop = rq->property == None ? rq->target : rq->property;
    const char *s = g->owned[rq->selection == g->clipboard];
    if (rq->target == g->targets) {
        Atom list[] = {g->targets, g->utf8, g->text, XA_STRING};
        XChangeProperty(g->dpy, rq->requestor, prop, XA_ATOM, 32, PropModeReplace,
                        (unsigned char *)list, (int)COUNT_OF(list));
        re.property = prop;
    } else if (s && (rq->target == g->utf8 || rq->target == XA_STRING || rq->target == g->text)) {
        long max = XExtendedMaxRequestSize(g->dpy);
        if (!max)
            max = XMaxRequestSize(g->dpy);
        size_t n = strlen(s), limit = (size_t)max * 4 - 256;
        XChangeProperty(g->dpy, rq->requestor, prop, rq->target == XA_STRING ? XA_STRING : g->utf8, 8,
                        PropModeReplace, (const unsigned char *)s, (int)(n < limit ? n : limit));
        re.property = prop;
    }
    XSendEvent(g->dpy, rq->requestor, False, 0, (XEvent *)&re);
}

/* ---- mouse ------------------------------------------------------------ */

static uint64_t view_top(const Tab *t)
{
    uint64_t top = vt_screen_top(t->vt), first = vt_first(t->vt);
    if (t->follow || t->vt->is_alt)
        return top;
    return t->view < first ? first : t->view > top ? top : t->view;
}

static void cell_at(const Gui *g, int px, int py, int *col, int *row)
{
    int x = (px - PAD) / render_cell_w(g->r), y = (py - render_bar_h(g->r) - PAD) / render_cell_h(g->r);
    *col = x < 0 ? 0 : x >= g->cols ? g->cols - 1 : x;
    *row = y < 0 ? 0 : y >= g->rows ? g->rows - 1 : y;
}

static void report_mouse(const Gui *g, Tab *t, int button, bool press, bool motion, unsigned state, int px, int py)
{
    int x, y;
    cell_at(g, px, py, &x, &y);
    int code = button >= 4 ? 64 + button - 4 : button - 1;
    if (motion)
        code += 32;
    code += (state & ShiftMask ? 4 : 0) + (state & Mod1Mask ? 8 : 0) + (state & ControlMask ? 16 : 0);
    Buf b = {0};
    if (t->vt->sgr_mouse) {
        buf_printf(&b, "\033[<%d;%d;%d%c", code, x + 1, y + 1, press ? 'M' : 'm');
    } else if (x < 223 && y < 223) {
        if (!press)
            code |= 3;
        buf_adds(&b, "\033[M");
        buf_addc(&b, (char)(32 + code));
        buf_addc(&b, (char)(33 + x));
        buf_addc(&b, (char)(33 + y));
    }
    if (b.len)
        send_tab(t, M_INPUT, b.s, b.len);
    buf_free(&b);
}

static bool wants_mouse(const Tab *t, unsigned state)
{
    return t->state == ST_RUNNING && t->vt->mouse != MOUSE_OFF && !(state & ShiftMask);
}

static bool is_word(const Cell *c)
{
    return c->ch > 0x7F || (c->ch > ' ' && !strchr("()[]{}<>'\"`,;|&=", (int)c->ch)) || (c->attr & AT_SPACER);
}

static void update_selection(Gui *g, Tab *t, int px, int py)
{
    int col, row;
    cell_at(g, px, py, &col, &row);
    uint64_t line = view_top(t) + (uint64_t)row;
    /* the boundary between two cells, whichever is nearer */
    int half = px - PAD - col * render_cell_w(g->r) > render_cell_w(g->r) / 2;
    int c = g->clicks == 1 ? col + half : col;
    uint64_t l1 = g->anchor_l, l2 = line;
    int c1 = g->anchor_c, c2 = c;
    if (l2 < l1 || (l2 == l1 && c2 < c1)) {
        uint64_t tl = l1;
        l1 = l2;
        l2 = tl;
        int tc = c1;
        c1 = c2;
        c2 = tc;
    }
    if (g->clicks == 2) {
        const Row *a = vt_line(t->vt, l1), *b = vt_line(t->vt, l2);
        while (a && c1 > 0 && c1 < a->n && is_word(&a->c[c1]) && is_word(&a->c[c1 - 1]))
            c1--;
        while (b && c2 < b->n && is_word(&b->c[c2]))
            c2++;
        if (l1 == l2 && c1 == c2)
            c2++;
    } else if (g->clicks == 3) {
        const Row *r;
        while ((r = vt_line(t->vt, l1 - 1)) && l1 > vt_first(t->vt) && r->wrapped)
            l1--;
        while ((r = vt_line(t->vt, l2)) && r->wrapped)
            l2++;
        c1 = 0;
        c2 = g->cols;
    }
    const Row *r1 = vt_line(t->vt, l1), *r2 = vt_line(t->vt, l2);
    if (r1 && c1 < r1->n && (r1->c[c1].attr & AT_SPACER))
        c1--;
    if (r2 && c2 < r2->n && (r2->c[c2].attr & AT_SPACER))
        c2++;
    t->sel = (Selection){.active = l1 != l2 || c1 != c2, .l1 = l1, .c1 = c1, .l2 = l2, .c2 = c2};
    g->frame = g->full = true;
}

static void on_button(Gui *g, const XButtonEvent *ev)
{
    int i;
    HitKind hit = render_hit(g->r, g->ntabs, ev->x, ev->y, &i);
    if (ev->y < render_bar_h(g->r)) {
        if (hit == HIT_PLUS && ev->button == Button1)
            open_tab(g);
        else if (hit == HIT_CLOSE && ev->button == Button1)
            remove_tab(g, i);
        else if ((hit == HIT_TAB || hit == HIT_CLOSE) && ev->button == Button2)
            remove_tab(g, i);
        else if (hit == HIT_TAB && ev->button == Button1)
            select_tab(g, i);
        else if (ev->button == Button4 || ev->button == Button5)
            select_tab(g, g->active + (ev->button == Button4 ? -1 : 1));
        return;
    }
    Tab *t = active_tab(g);
    if (wants_mouse(t, ev->state)) {
        if (ev->button <= 5) {
            report_mouse(g, t, (int)ev->button, true, false, ev->state, ev->x, ev->y);
            g->mouse_button = ev->button <= 3 ? (int)ev->button : 0;
        }
        return;
    }
    switch (ev->button) {
    case Button1: {
        bool again = ev->time - g->last_click < 350 && abs(ev->x - g->click_x) < 5 && abs(ev->y - g->click_y) < 5;
        g->clicks = again ? g->clicks % 3 + 1 : 1;
        g->last_click = ev->time;
        g->click_x = ev->x;
        g->click_y = ev->y;
        int col, row;
        cell_at(g, ev->x, ev->y, &col, &row);
        g->anchor_l = view_top(t) + (uint64_t)row;
        g->anchor_c = col + (g->clicks == 1 && ev->x - PAD - col * render_cell_w(g->r) > render_cell_w(g->r) / 2);
        g->selecting = true;
        update_selection(g, t, ev->x, ev->y);
        break;
    }
    case Button2: request_paste(g, XA_PRIMARY, ev->time); break;
    case Button4:
    case Button5:
        if (t->vt->is_alt && t->vt->alt_scroll) {   /* less, man, ... */
            const char *k = ev->button == Button4 ? (t->vt->app_cursor ? "\033OA" : "\033[A")
                                                  : (t->vt->app_cursor ? "\033OB" : "\033[B");
            for (int n = 0; n < 3; n++)
                send_tab(t, M_INPUT, k, 3);
        } else {
            scroll_view(g, t, ev->button == Button4 ? 3 : -3);
        }
        break;
    default: break;
    }
}

static void on_release(Gui *g, const XButtonEvent *ev)
{
    Tab *t = active_tab(g);
    if (g->mouse_button) {
        if (wants_mouse(t, ev->state) && ev->button <= 3)
            report_mouse(g, t, (int)ev->button, false, false, ev->state, ev->x, ev->y);
        g->mouse_button = 0;
        return;
    }
    if (ev->button == Button1 && g->selecting) {
        g->selecting = false;
        char *s = selected_text(t);
        if (s)
            own_selection(g, 0, s, ev->time);
    }
}

static void on_motion(Gui *g, const XMotionEvent *ev)
{
    Tab *t = active_tab(g);
    if (g->selecting) {
        int top = render_bar_h(g->r) + PAD;
        if (ev->y < top)
            scroll_view(g, t, 1);
        else if (ev->y > top + g->rows * render_cell_h(g->r))
            scroll_view(g, t, -1);
        update_selection(g, t, ev->x, ev->y);
    } else if (wants_mouse(t, ev->state)) {
        if ((t->vt->mouse == MOUSE_DRAG && g->mouse_button) || t->vt->mouse == MOUSE_ALL)
            report_mouse(g, t, g->mouse_button ? g->mouse_button : 4 - 0, true, true, ev->state, ev->x, ev->y);
    }
}

/* ---- messages from tabs ----------------------------------------------- */

static void on_message(Gui *g, Tab *t, MsgType type, const char *data, size_t n)
{
    switch (type) {
    case M_OUTPUT:
        tab_print(g, t, data, n);
        break;
    case M_FRESH:
        erase_edit(t);
        if (t->vt->cur.x > 0)
            vt_newline(t->vt);
        g->frame = true;
        break;
    case M_PROMPT: {
        if (n < sizeof t->ack)
            break;
        InputAck ack;
        memcpy(&ack, data, sizeof ack);
        data += sizeof ack;
        n -= sizeof ack;
        const char *nul = n ? memchr(data, '\0', n) : NULL;
        if (!nul)
            break;
        t->ack = ack;
        erase_edit(t);
        free(t->cwd);
        free(t->prompt);
        t->cwd = xstrdup(data + 1);
        t->prompt = xstrndup(nul + 1, n - (size_t)(nul + 1 - data));
        t->state = ST_PROMPT;
        t->prompts++;
        t->searching = false;
        close_menu(t);
        vt_reset_modes(t->vt);          /* whatever the last program left on */
        free(t->vt->title);
        t->vt->title = NULL;
        set_label(t);
        if (t == active_tab(g))
            set_window_title(g);
        draw_edit(t);
        g->frame = true;
        settle_keys(g, t);
        break;
    }
    case M_TYPEAHEAD:
        if (n < sizeof t->ack)
            break;
        memcpy(&t->ack, data, sizeof t->ack);
        buf_add(&t->ahead, data + sizeof t->ack, n - sizeof t->ack);
        settle_keys(g, t);
        break;
    case M_CONFIG:
        reload_config(g, t);
        break;
    case M_EXIT:
        t->finished = true;
        break;
    default:
        break;
    }
}

/* Returns false when the tab was removed. */
static bool read_tab(Gui *g, int i)
{
    Tab *t = g->tabs[i];
    size_t got = 0;
    bool eof = false;
    while (got < READ_BUDGET) {
        buf_reserve(&t->rx, 65536);
        ssize_t r = read(t->rfd, t->rx.s + t->rx.len, 65536);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && errno == EAGAIN)
            break;
        if (r <= 0) {
            eof = true;
            break;
        }
        t->rx.len += (size_t)r;
        got += (size_t)r;
    }
    size_t off = 0, n;
    MsgType type;
    const char *data;
    int k;
    while ((k = msg_next(&t->rx, &off, &type, &data, &n)) == 1)
        on_message(g, t, type, data, n);
    buf_consume(&t->rx, off);
    if (!eof && k == 0)
        return true;
    if (t->finished) {
        remove_tab(g, i);
        return false;
    }
    /* the tab's process died: say so and leave the other tabs alone */
    int st = 0;
    if (t->pid > 0) {
        if (k < 0)
            kill(t->pid, SIGKILL);
        while (waitpid(t->pid, &st, 0) < 0 && errno == EINTR) { }
        t->pid = 0;
    }
    close(t->rfd);
    close(t->wfd);
    t->rfd = t->wfd = -1;
    erase_edit(t);
    t->state = ST_DEAD;
    vt_reset_modes(t->vt);
    Buf b = {0};
    if (WIFSIGNALED(st))
        buf_printf(&b, "\r\n\033[31m[this tab was killed by signal %d (%s)", WTERMSIG(st), strsignal(WTERMSIG(st)));
    else
        buf_printf(&b, "\r\n\033[31m[this tab ended unexpectedly");
    buf_adds(&b, "; press Enter to close it]\033[0m\r\n");
    tab_print(g, t, b.s, b.len);
    buf_free(&b);
    return true;
}

/* ---- event loop ------------------------------------------------------- */

static void draw(Gui *g)
{
    Tab *t = active_tab(g);
    TabLabel labels[MAX_TABS];
    for (int i = 0; i < g->ntabs; i++) {
        if (g->tabs[i]->state == ST_PROMPT && !g->tabs[i]->drawn)
            draw_edit(g->tabs[i]);
        labels[i] = (TabLabel){.label = g->tabs[i]->label, .active = i == g->active,
                               .activity = g->tabs[i]->activity};
    }
    if (!t->follow)
        t->view = view_top(t);
    render_frame(g->r, t->vt, view_top(t), &t->sel, g->focused, labels, g->ntabs, g->full);
    XFlush(g->dpy);
    g->frame = g->full = false;
    g->last_frame = now_ms();
}

static void on_event(Gui *g, XEvent *ev)
{
    switch (ev->type) {
    case Expose:
        if (ev->xexpose.count == 0)
            render_expose(g->r);
        break;
    case ConfigureNotify:
        while (XCheckTypedWindowEvent(g->dpy, g->win, ConfigureNotify, ev)) { }
        if (ev->xconfigure.width != g->width || ev->xconfigure.height != g->height) {
            g->width = ev->xconfigure.width;
            g->height = ev->xconfigure.height;
            resize_grid(g);
        }
        break;
    case KeyPress: on_key(g, &ev->xkey); break;
    case ButtonPress: on_button(g, &ev->xbutton); break;
    case ButtonRelease: on_release(g, &ev->xbutton); break;
    case MotionNotify:
        while (XCheckTypedWindowEvent(g->dpy, g->win, MotionNotify, ev)) { }
        on_motion(g, &ev->xmotion);
        break;
    case FocusIn:
    case FocusOut:
        if (ev->xfocus.mode == NotifyGrab || ev->xfocus.mode == NotifyUngrab)
            break;
        g->focused = ev->type == FocusIn;
        if (g->ic) {
            if (g->focused)
                XSetICFocus(g->ic);
            else
                XUnsetICFocus(g->ic);
        }
        if (active_tab(g)->vt->focus_events && active_tab(g)->state == ST_RUNNING)
            send_tab(active_tab(g), M_INPUT, g->focused ? "\033[I" : "\033[O", 3);
        g->frame = true;
        break;
    case SelectionNotify: on_selection_notify(g, &ev->xselection); break;
    case SelectionRequest: on_selection_request(g, &ev->xselectionrequest); break;
    case SelectionClear: {
        int which = ev->xselectionclear.selection == g->clipboard;
        free(g->owned[which]);
        g->owned[which] = NULL;
        break;
    }
    case PropertyNotify: on_property(g, &ev->xproperty); break;
    case MappingNotify: XRefreshKeyboardMapping(&ev->xmapping); break;
    case ClientMessage:
        if (ev->xclient.message_type == g->wm_protocols && (Atom)ev->xclient.data.l[0] == g->wm_delete)
            g->running = false;
        break;
    default: break;
    }
}

/* SIGUSR1 with MYTERMINAL_DUMP=file writes the text of all tabs (for tests). */
static void dump(Gui *g)
{
    const char *path = getenv("MYTERMINAL_DUMP");
    if (!path)
        return;
    Buf b = {0};
    for (int i = 0; i < g->ntabs; i++) {
        Tab *t = g->tabs[i];
        VT *vt = t->vt;
        if (t->state == ST_PROMPT && !t->drawn)
            draw_edit(t);
        buf_printf(&b, "=== tab %d%s state=%s prompts=%u pid=%d size=%dx%d cursor=%d,%d alt=%d cwd=%s label=%s\n", t->number,
                   i == g->active ? " active" : "", t->state == ST_PROMPT ? "prompt" : t->state == ST_DEAD ? "dead" : "running",
                   t->prompts, (int)t->pid, vt->cols, vt->rows, vt->cur.x, vt->cur.y, vt->is_alt, t->cwd ? t->cwd : "", t->label);
        uint64_t from = vt->is_alt ? vt_screen_top(vt) : vt_first(vt);
        char *s = vt_text(vt, from, 0, vt_screen_top(vt) + (uint64_t)vt->rows - 1, vt->cols);
        size_t n = strlen(s);
        while (n && s[n - 1] == '\n')
            n--;
        buf_add(&b, s, n);
        buf_addc(&b, '\n');
        free(s);
    }
    Buf tmp = {0};
    buf_printf(&tmp, "%s.tmp", path);
    int fd = open(tmp.s, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
        if (write_all(fd, b.s, b.len))
            rename(tmp.s, path);
        close(fd);
    }
    buf_free(&tmp);
    buf_free(&b);
}

static void on_signal(int sig)
{
    int e = errno;
    char c = (char)sig;
    (void)!write(signal_pipe[1], &c, 1);
    errno = e;
}

static void loop(Gui *g)
{
    int x = ConnectionNumber(g->dpy);
    while (g->running) {
        while (g->running && XPending(g->dpy)) {
            XEvent ev;
            XNextEvent(g->dpy, &ev);
            if (!XFilterEvent(&ev, None))
                on_event(g, &ev);
        }
        if (!g->running)
            break;
        if (g->want_dump) {             /* after the keys that came before it */
            g->want_dump = false;
            dump(g);
        }
        int timeout = -1;
        if (g->frame) {
            int64_t wait = g->last_frame + FRAME_MS - now_ms();
            if (wait <= 0) {
                draw(g);
                continue;               /* drawing may have queued X events */
            }
            timeout = (int)wait;
        }
        XFlush(g->dpy);
        struct pollfd p[2 + MAX_TABS] = {
            {.fd = x, .events = POLLIN}, {.fd = signal_pipe[0], .events = POLLIN},
        };
        int n = g->ntabs;
        for (int i = 0; i < n; i++)
            p[2 + i] = (struct pollfd){.fd = g->tabs[i]->rfd, .events = POLLIN};
        struct pollfd w[MAX_TABS];
        int nw = 0;
        for (int i = 0; i < n; i++)
            if (g->tabs[i]->tx.len)
                w[nw++] = (struct pollfd){.fd = g->tabs[i]->wfd, .events = POLLOUT};
        struct pollfd all[2 + 2 * MAX_TABS];
        memcpy(all, p, (size_t)(2 + n) * sizeof *p);
        memcpy(all + 2 + n, w, (size_t)nw * sizeof *w);
        if (poll(all, (nfds_t)(2 + n + nw), timeout) < 0 && errno != EINTR)
            break;
        if (all[1].revents) {
            char sig;
            while (read(signal_pipe[0], &sig, 1) == 1) {
                if (sig == SIGUSR1)
                    g->want_dump = true;
                else
                    g->running = false;
            }
        }
        if (nw)
            for (int i = 0; i < n; i++)
                flush_tx(g->tabs[i]);
        /* from the end, because a finished tab is removed from the array */
        for (int i = n - 1; i >= 0 && g->running; i--)
            if (all[2 + i].revents && i < g->ntabs)
                read_tab(g, i);
    }
}

/* ---- start and finish ------------------------------------------------- */

static int on_x_error(Display *dpy, XErrorEvent *e)
{
    /* e.g. a window vanished while we were answering its paste request */
    char msg[128];
    XGetErrorText(dpy, e->error_code, msg, sizeof msg);
    fprintf(stderr, "myterminal: X error ignored: %s (request %d)\n", msg, e->request_code);
    return 0;
}

static bool open_window(Gui *g)
{
    int scr = DefaultScreen(g->dpy);
    g->win = XCreateSimpleWindow(g->dpy, RootWindow(g->dpy, scr), 0, 0, 640, 400, 0, 0, 0);
    g->r = render_new(g->dpy, g->win, &g->cfg);
    if (!g->r) {
        fprintf(stderr, "myterminal: no usable font found\n");
        return false;
    }
    g->font_size = g->cfg.font_size;
    g->cols = g->cfg.cols;
    g->rows = g->cfg.rows;
    g->width = g->cols * render_cell_w(g->r) + PAD * 2;
    g->height = g->rows * render_cell_h(g->r) + PAD * 2 + render_bar_h(g->r);
    XResizeWindow(g->dpy, g->win, (unsigned)g->width, (unsigned)g->height);
    render_resize(g->r, g->width, g->height);
    set_size_hints(g);

    g->clipboard = XInternAtom(g->dpy, "CLIPBOARD", False);
    g->utf8 = XInternAtom(g->dpy, "UTF8_STRING", False);
    g->targets = XInternAtom(g->dpy, "TARGETS", False);
    g->text = XInternAtom(g->dpy, "TEXT", False);
    g->incr = XInternAtom(g->dpy, "INCR", False);
    g->paste_prop = XInternAtom(g->dpy, "MYTERMINAL_PASTE", False);
    g->wm_protocols = XInternAtom(g->dpy, "WM_PROTOCOLS", False);
    g->wm_delete = XInternAtom(g->dpy, "WM_DELETE_WINDOW", False);
    g->net_name = XInternAtom(g->dpy, "_NET_WM_NAME", False);
    XSetWMProtocols(g->dpy, g->win, &g->wm_delete, 1);
    XClassHint cls = {.res_name = "myterminal", .res_class = "MyTerminal"};
    XSetClassHint(g->dpy, g->win, &cls);

    long mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask | ButtonMotionMask |
                PointerMotionMask | StructureNotifyMask | FocusChangeMask | PropertyChangeMask;
    if (XSetLocaleModifiers("") && (g->im = XOpenIM(g->dpy, NULL, NULL, NULL))) {
        g->ic = XCreateIC(g->im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing, XNClientWindow, g->win,
                          XNFocusWindow, g->win, NULL);
        long im_mask = 0;
        if (g->ic && !XGetICValues(g->ic, XNFilterEvents, &im_mask, NULL))
            mask |= im_mask;
    }
    XSelectInput(g->dpy, g->win, mask);
    XMapWindow(g->dpy, g->win);
    return true;
}

/* Can threads get private working directories here? Some containers forbid it. */
static void *probe(void *ok)
{
    *(bool *)ok = unshare(CLONE_FS | CLONE_FILES) == 0;
    return NULL;
}

static bool threads_usable(void)
{
    bool ok = false;
    pthread_t th;
    if (pthread_create(&th, NULL, probe, &ok) == 0)
        pthread_join(th, NULL);
    return ok;
}

int gui_main(bool process_mode)
{
    static Gui gui;
    Gui *g = &gui;
    int status = 1;
    if (!process_mode && !threads_usable()) {
        fprintf(stderr, "myterminal: this system does not allow unshare(); using process mode\n");
        process_mode = true;
    }
    g->process_mode = process_mode;
    if (!pipe_high(signal_pipe)) {
        perror("myterminal: pipe");
        return 1;
    }
    set_nonblock(signal_pipe[0], true);
    set_nonblock(signal_pipe[1], true);
    sem_init(&worker_done, 0, 0);
    struct sigaction sa = {.sa_handler = on_signal, .sa_flags = SA_RESTART};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    Buf report = {0};
    g->rc = config_path();
    config_load(&g->cfg, g->rc, &report);
    char *path = NULL;
    const char *home = getenv("HOME");
    if (home) {
        Buf b = {0};
        buf_printf(&b, "%s/.myterminal_history", home);
        path = buf_steal(&b);
    }
    g->hist = hist_open(path);
    free(path);
    if (!g->hist) {
        perror("myterminal: cannot allocate the shared history");
        goto out;
    }
    g->dpy = XOpenDisplay(NULL);
    if (!g->dpy) {
        fprintf(stderr, "myterminal: cannot open the X display \"%s\"; is DISPLAY set?\n", XDisplayName(NULL));
        goto out;
    }
    fcntl(ConnectionNumber(g->dpy), F_SETFD, FD_CLOEXEC);
    XSetErrorHandler(on_x_error);
    if (!open_window(g))
        goto out;
    status = 0;
    g->running = g->focused = true;
    open_tab(g);
    Buf hello = {0};
    buf_printf(&hello, "\033[1;36mMyTerminal\033[0m - %s mode. Type \033[1mhelp\033[0m for a summary, "
               "\033[1mhotkeys\033[0m for the keys.\r\n", process_mode ? "process" : "thread");
    for (char *s = report.s; s && *s;) {
        size_t n = strcspn(s, "\n");
        buf_adds(&hello, "\033[33mconfig: ");
        buf_add(&hello, s, n);
        buf_adds(&hello, "\033[0m\r\n");
        fprintf(stderr, "myterminal: %.*s\n", (int)n, s);
        s += n + (s[n] == '\n');
    }
    tab_print(g, g->tabs[0], hello.s, hello.len);
    buf_free(&hello);
    loop(g);

out:
    /* closing a tab's pipes makes it hang up its jobs and finish */
    {
        int left = g->process_mode ? 0 : g->next_number;
        while (g->ntabs) {
            Tab *t = g->tabs[--g->ntabs];
            pid_t pid = t->pid;
            tab_free(t);
            reap_tab(pid);
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 2;
        while (left > 0) {
            if (sem_timedwait(&worker_done, &ts) == 0)
                left--;
            else if (errno != EINTR)
                break;                  /* do not hang on a stuck tab */
        }
        if (left == 0)
            hist_close(g->hist);
    }
    if (g->ic) XDestroyIC(g->ic);
    if (g->im) XCloseIM(g->im);
    if (g->r) render_free(g->r);
    if (g->dpy) XCloseDisplay(g->dpy);
    for (int i = 0; i < 2; i++)
        free(g->owned[i]);
    buf_free(&report);
    buf_free(&g->incoming);
    config_free(&g->cfg);
    free(g->rc);
    return status;
}
