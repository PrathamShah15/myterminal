/*
 * job.c - job control on pseudo-terminals.
 *
 *   tab (thread or process)
 *     |  fork
 *     v
 *   leader        setsid(); owns the job's PTY as controlling terminal
 *     |  fork x N
 *     v
 *   stage 1 | stage 2 | ...      one process group
 *
 * The extra process is what makes both modes identical. A controlling terminal
 * belongs to a session, and a session cannot be per-thread; by giving every job
 * its own session, tabs that are mere threads still run programs that open
 * /dev/tty, change terminal modes or get stopped by Ctrl+Z. It also keeps the
 * terminal modes of a suspended job safe until it is resumed.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tab.h"

#define DRAIN_MAX (256 * 1024)

typedef enum { EV_STARTED = 1, EV_STOPPED, EV_CONTINUED, EV_DONE } EventType;

typedef struct {            /* smaller than PIPE_BUF, so writes are atomic */
    EventType type;
    int status;
    pid_t pgid, last_pid;
    struct rusage usage;
} Event;

/* ---- the leader process ----------------------------------------------- */

static void send_event(int fd, Event *e)
{
    /* if the tab is gone there is nobody to tell */
    (void)!write(fd, e, sizeof *e);
}

static void leader_wait(int tty, int ev, pid_t pg, const pid_t *pids, int count, bool pipefail)
    __attribute__((noreturn));
static void leader_wait(int tty, int ev, pid_t pg, const pid_t *pids, int count, bool pipefail)
{
    enum { RUNNING, STOPPED, EXITED } *state = xcalloc((size_t)count, sizeof *state);
    int *status = xcalloc((size_t)count, sizeof *status);
    bool reported = false;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    sigaddset(&set, SIGHUP);
    sigaddset(&set, SIGTERM);
    for (;;) {
        /* these are blocked, so none is lost between two iterations */
        int sig;
        if (sigwait(&set, &sig) != 0)
            continue;
        if (sig == SIGHUP || sig == SIGTERM) {  /* the tab closed the PTY */
            kill(-pg, SIGHUP);
            kill(-pg, SIGCONT);
            _exit(0);
        }
        if (sig == SIGUSR1 || sig == SIGUSR2) { /* fg / bg */
            tcsetpgrp(tty, sig == SIGUSR1 ? pg : getpgrp());
            kill(-pg, SIGCONT);
        }
        int st, live = 0, stopped = 0, last_sig = SIGTSTP;
        bool continued = false;
        pid_t pid;
        while ((pid = waitpid(-1, &st, WNOHANG | WUNTRACED | WCONTINUED)) > 0)
            for (int i = 0; i < count; i++) {
                if (pids[i] != pid)
                    continue;
                if (WIFSTOPPED(st)) {
                    state[i] = STOPPED;
                    last_sig = WSTOPSIG(st);
                } else if (WIFCONTINUED(st)) {
                    state[i] = RUNNING;
                    continued = true;
                } else {
                    state[i] = EXITED;
                    status[i] = st;
                }
            }
        for (int i = 0; i < count; i++) {
            live += state[i] != EXITED;
            stopped += state[i] == STOPPED;
        }
        Event e = {.pgid = pg};
        if (!live) {
            e.type = EV_DONE;
            e.status = status[count - 1];
            for (int i = 0; pipefail && i < count; i++)
                if (status[i])
                    e.status = status[i];
            getrusage(RUSAGE_CHILDREN, &e.usage);
            /*
             * Leaving with the job's group in the foreground would send SIGHUP
             * to daemons it left behind, so take the terminal back first.
             */
            tcsetpgrp(tty, getpgrp());
            send_event(ev, &e);
            _exit(0);
        }
        if (stopped == live) {
            if (!reported) {
                tcsetpgrp(tty, getpgrp());
                e.type = EV_STOPPED;
                e.status = last_sig;
                send_event(ev, &e);
                reported = true;
            }
        } else {
            if (reported || continued) {
                e.type = EV_CONTINUED;
                send_event(ev, &e);
            }
            reported = false;
        }
    }
}

static void leader_main(Shell *sh, const Stage *stages, int count, bool background, int capture,
                        const char *pts, int ev) __attribute__((noreturn));
static void leader_main(Shell *sh, const Stage *stages, int count, bool background, int capture,
                        const char *pts, int ev)
{
    bool pipefail = sh->opt_pipefail;
    setsid();
    int tty = open(pts, O_RDWR | O_CLOEXEC);
    if (tty < 0)
        _exit(1);
    ioctl(tty, TIOCSCTTY, 0);
    tty = fd_high(tty);
    for (int fd = 0; fd < 10; fd++)
        if (sh->rt->term[fd])
            dup2(tty, fd);
    if (capture >= 0)
        dup2(capture, STDOUT_FILENO);
    sh->rt = NULL;
    sh->subshell = true;
    sh->nkids = 0;

    pid_t *pids = xcalloc((size_t)count, sizeof *pids);
    pid_t pg = 0;
    int in = -1;
    bool failed = false;
    for (int i = 0; i < count && !failed; i++) {
        int p[2] = {-1, -1};        /* N commands: N-1 pipes */
        if (i + 1 < count && !pipe_high(p)) {
            sh_err(sh, "pipe: %s", strerror(errno));
            failed = true;
            break;
        }
        pid_t pid = fork();
        if (pid == 0) {
            setpgid(0, pg);
            if (!background)
                tcsetpgrp(tty, getpgrp());  /* SIGTTOU is still blocked */
            child_signals();
            if (in >= 0)
                dup2(in, STDIN_FILENO);
            if (p[1] >= 0)
                dup2(p[1], STDOUT_FILENO);
            close_from(10);
            exec_stage(sh, &stages[i]);
        }
        if (in >= 0)
            close(in);
        if (p[1] >= 0)
            close(p[1]);
        in = p[0];
        if (pid < 0) {
            sh_err(sh, "fork: %s", strerror(errno));
            failed = true;
            break;
        }
        if (!pg)
            pg = pid;
        setpgid(pid, pg);           /* both sides do it: no race either way */
        pids[i] = pid;
    }
    if (failed) {
        if (pg)
            kill(-pg, SIGKILL);
        Event e = {.type = EV_DONE, .status = 1 << 8};
        send_event(ev, &e);
        _exit(1);
    }
    if (!background)
        tcsetpgrp(tty, pg);
    /* hold no pipe or file of the job, or its readers would never see EOF */
    dup2(tty, 0);
    dup2(ev, 3);
    close(1);
    close(2);
    close_from(4);
    Event e = {.type = EV_STARTED, .pgid = pg, .last_pid = pids[count - 1]};
    send_event(3, &e);
    leader_wait(0, 3, pg, pids, count, pipefail);
}

/* ---- jobs as seen by the tab ------------------------------------------ */

static void set_winsize(int fd, const Tabrt *rt)
{
    struct winsize ws = {.ws_col = (unsigned short)rt->cols, .ws_row = (unsigned short)rt->rows};
    ioctl(fd, TIOCSWINSZ, &ws);
}

static int open_master(Shell *sh, char *pts, size_t cap)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (m < 0 || grantpt(m) < 0 || unlockpt(m) < 0 || ptsname_r(m, pts, cap) != 0) {
        sh_err(sh, "cannot open a pseudo-terminal: %s", strerror(errno));
        if (m >= 0)
            close(m);
        return -1;
    }
    m = fd_high(m);
    set_nonblock(m, true);
    tcsetattr(m, TCSANOW, &sh->rt->tio);
    set_winsize(m, sh->rt);
    return m;
}

static Job *job_new(Shell *sh, int master, const char *text)
{
    Job *j = xcalloc(1, sizeof *j), **p = &sh->rt->jobs;
    j->master = master;
    j->events = -1;
    j->text = xstrdup(text ? text : "");
    while (*p)
        p = &(*p)->next;
    *p = j;
    return j;
}

static void job_free(Shell *sh, Job *j)
{
    for (Job **p = &sh->rt->jobs; *p; p = &(*p)->next)
        if (*p == j) {
            *p = j->next;
            break;
        }
    if (j->master >= 0)
        close(j->master);
    if (j->events >= 0)
        close(j->events);
    if (sh->rt->fg == j)
        sh->rt->fg = NULL;
    buf_free(&j->input);
    free(j->text);
    free(j);
}

static void handle_event(Shell *sh, Job *j, const Event *e)
{
    Tabrt *rt = sh->rt;
    switch (e->type) {
    case EV_STARTED:
        j->pgid = e->pgid;
        j->last_pid = e->last_pid;
        break;
    case EV_STOPPED:
        j->stopped = true;
        j->status = 128 + e->status;
        j->touched = ++rt->clock;
        j->notify = j->id != 0;
        break;
    case EV_CONTINUED:
        j->stopped = false;
        break;
    case EV_DONE:
        j->done = true;
        j->stopped = false;
        j->by_signal = WIFSIGNALED(e->status);
        j->status = wait_status(e->status);
        j->usage = e->usage;
        j->notify = j->id != 0;
        timeradd(&rt->child_user, &e->usage.ru_utime, &rt->child_user);
        timeradd(&rt->child_sys, &e->usage.ru_stime, &rt->child_sys);
        close(j->events);
        j->events = -1;
        while (waitpid(j->leader, NULL, 0) < 0 && errno == EINTR) { }
        rt->reaped[rt->nreaped++ % (int)COUNT_OF(rt->reaped)].pid = j->last_pid;
        rt->reaped[(rt->nreaped - 1) % (int)COUNT_OF(rt->reaped)].status = j->status;
        break;
    }
}

/* Read one event; a leader that vanished counts as a killed job. */
static void read_event(Shell *sh, Job *j)
{
    Event e;
    ssize_t r;
    do {
        r = read(j->events, &e, sizeof e);
    } while (r < 0 && errno == EINTR);
    if (r != (ssize_t)sizeof e) {
        e = (Event){.type = EV_DONE, .status = SIGKILL};
        if (j->pgid) {
            kill(-j->pgid, SIGHUP);
            kill(-j->pgid, SIGCONT);
        }
    }
    handle_event(sh, j, &e);
}

/*
 * Queue keys typed during the previous command in a new PTY. They were echoed
 * when typed, so echo is off meanwhile; poll() on the slave makes the kernel
 * process them before it is turned on again. Returns the slave descriptor,
 * which must stay open until the job has the terminal.
 */
static int feed_ahead(Shell *sh, int master, const char *pts)
{
    Tabrt *rt = sh->rt;
    int s = open(pts, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (s < 0)
        return -1;
    struct termios quiet = rt->tio;
    quiet.c_lflag &= ~(tcflag_t)(ECHO | ECHONL);
    tcsetattr(s, TCSANOW, &quiet);
    size_t n = rt->typeahead.len < 4000 ? rt->typeahead.len : 4000;    /* line buffer: 4096 */
    ssize_t w = write(master, rt->typeahead.s, n);
    if (w > 0)
        buf_consume(&rt->typeahead, (size_t)w);
    struct pollfd p = {.fd = s, .events = POLLIN};
    poll(&p, 1, 0);
    tcsetattr(s, TCSANOW, &rt->tio);
    return fd_high(s);
}

static Job *launch(Shell *sh, const Stage *st, int count, const char *text, bool background, int capture)
{
    char pts[64];
    int ev[2];
    int master = open_master(sh, pts, sizeof pts);
    if (master < 0)
        return NULL;
    if (!pipe_high(ev)) {
        sh_err(sh, "pipe: %s", strerror(errno));
        close(master);
        return NULL;
    }
    int ahead = !background && sh->rt->typeahead.len ? feed_ahead(sh, master, pts) : -1;
    pid_t pid = fork();
    if (pid == 0)
        leader_main(sh, st, count, background, capture, pts, ev[1]);
    close(ev[1]);
    if (pid < 0) {
        sh_err(sh, "fork: %s", strerror(errno));
        close(ev[0]);
        close(master);
        if (ahead >= 0)
            close(ahead);
        return NULL;
    }
    Job *j = job_new(sh, master, text);
    j->events = ev[0];
    j->leader = pid;
    j->background = background;
    j->touched = ++sh->rt->clock;
    read_event(sh, j);              /* wait until the process group exists */
    if (ahead >= 0)
        close(ahead);
    return j;
}

static void list_job(Shell *sh, Job *j)
{
    if (j->id)
        return;
    int max = 0;
    for (Job *k = sh->rt->jobs; k; k = k->next)
        if (k->id > max)
            max = k->id;
    j->id = max + 1;
}

/* The job `fg` picks by default: last stopped, else last used. */
static Job *current_job(const Shell *sh, const Job *skip)
{
    Job *best = NULL;
    for (Job *j = sh->rt->jobs; j; j = j->next) {
        if (!j->id || j == skip)
            continue;
        if (!best || (j->stopped && !best->stopped) ||
            (j->stopped == best->stopped && j->touched > best->touched))
            best = j;
    }
    return best;
}

static char mark(const Shell *sh, const Job *j)
{
    const Job *cur = current_job(sh, NULL);
    return j == cur ? '+' : j == current_job(sh, cur) ? '-' : ' ';
}

static void describe(Shell *sh, const Job *j, int fd)
{
    char what[64];
    if (j->stopped)
        snprintf(what, sizeof what, "Stopped");
    else if (!j->done)
        snprintf(what, sizeof what, "Running");
    else if (j->by_signal)
        snprintf(what, sizeof what, "%s", strsignal(j->status - 128));
    else if (j->status)
        snprintf(what, sizeof what, "Exit %d", j->status);
    else
        snprintf(what, sizeof what, "Done");
    sh_printf(sh, fd, "[%d]%c %s %s%s\n", j->id, mark(sh, j), what, j->text,
              !j->stopped && !j->done ? " &" : "");
}

/* Report background jobs that changed state and forget finished ones. */
void jobs_notify(Shell *sh)
{
    for (Job *j = sh->rt->jobs, *next; j; j = next) {
        next = j->next;
        if (j == sh->rt->fg)
            continue;
        if (j->notify) {
            tab_fresh_line(sh);
            describe(sh, j, STDERR_FILENO);
            j->notify = false;
        }
        if (j->done) {
            j->id = 0;
            /* processes left behind may still print; keep listening for them */
            if (j->master < 0)
                job_free(sh, j);
        }
    }
}

int jobs_stopped(const Shell *sh)
{
    int n = 0;
    for (Job *j = sh->rt->jobs; j; j = j->next)
        n += j->id && j->stopped;
    return n;
}

void jobs_hangup(Shell *sh)
{
    while (sh->rt->jobs) {
        Job *j = sh->rt->jobs;
        if (j->leader && !j->done) {
            if (j->pgid) {
                kill(-j->pgid, SIGHUP);
                kill(-j->pgid, SIGCONT);
            }
            kill(j->leader, SIGHUP);
            while (waitpid(j->leader, NULL, 0) < 0 && errno == EINTR) { }
        }
        job_free(sh, j);
    }
}

/* ---- terminal traffic ------------------------------------------------- */

static bool job_read(Shell *sh, Job *j, size_t *total)
{
    char buf[16384];
    ssize_t r = read(j->master, buf, sizeof buf);
    if (r > 0) {
        tab_output(sh, buf, (size_t)r);
        *total += (size_t)r;
        return true;
    }
    if (r < 0 && (errno == EAGAIN || errno == EINTR))
        return false;
    j->eof = true;                  /* EIO: every slave descriptor is closed */
    if (j != sh->rt->fg) {
        close(j->master);
        j->master = -1;
    }
    return false;
}

static void job_flush_input(Job *j)
{
    while (j->input.len && j->master >= 0) {
        ssize_t w = write(j->master, j->input.s, j->input.len);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN)
                j->input.len = 0;
            return;
        }
        buf_consume(&j->input, (size_t)w);
    }
}

/* Keys typed ahead that the program never read belong to the next prompt. */
static void recover_input(Shell *sh, Job *j)
{
    char pts[64];
    Buf got = {0};
    if (j->master >= 0 && ptsname_r(j->master, pts, sizeof pts) == 0) {
        int s = open(pts, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (s >= 0) {
            struct termios t;
            if (tcgetattr(s, &t) == 0) {
                t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
                t.c_cc[VMIN] = 1;
                t.c_cc[VTIME] = 0;
                tcsetattr(s, TCSANOW, &t);
            }
            char buf[1024];
            ssize_t r;
            while ((r = read(s, buf, sizeof buf)) > 0)
                buf_add(&got, buf, (size_t)r);
            close(s);
        }
    }
    buf_add(&got, buf_str(&j->input), j->input.len);
    buf_add(&got, buf_str(&sh->rt->typeahead), sh->rt->typeahead.len);
    buf_free(&sh->rt->typeahead);
    sh->rt->typeahead = got;
}

/* Deliver Ctrl+C, Ctrl+Z or Ctrl+\ from the GUI. */
static void deliver_signal(Shell *sh, int sig)
{
    Tabrt *rt = sh->rt;
    Job *j = rt->fg;
    const char *shown = sig == SIGINT ? "^C" : sig == SIGTSTP ? "^Z" : "^\\";
    char key = (char)rt->tio.c_cc[sig == SIGINT ? VINTR : sig == SIGTSTP ? VSUSP : VQUIT];
    if (!key)                               /* bound to something like alt+x */
        key = sig == SIGINT ? 3 : sig == SIGTSTP ? 26 : 28;
    if (!j || j->done || !j->pgid) {        /* a builtin or loop is running */
        if (rt->idle || sig != SIGINT)
            return;
        tab_output(sh, shown, 2);
        rt->typeahead.len = 0;
        sh->interrupted = true;
        sh->status = 130;
        return;
    }
    struct termios t;
    if (tcgetattr(j->master, &t) == 0 && !(t.c_lflag & ISIG)) {
        buf_addc(&j->input, key);           /* raw mode: vim wants the key */
        job_flush_input(j);
        return;
    }
    if (sig == SIGTSTP && j->hidden)
        return;                             /* cannot suspend half a command */
    /* the group in the foreground may belong to a shell inside the job */
    pid_t pg = tcgetpgrp(j->master);
    if (pg <= 0)
        pg = j->pgid;
    j->input.len = 0;
    if (kill(-pg, sig) < 0) {
        if (errno == EPERM)                 /* sudo & co: let the kernel do it */
            (void)!write(j->master, &key, 1);
        return;
    }
    if ((t.c_lflag & (ECHO | ECHOCTL)) == (ECHO | ECHOCTL))
        tab_output(sh, shown, 2);
}

static void receive(Shell *sh, MsgType type, const char *data, size_t n)
{
    Tabrt *rt = sh->rt;
    switch (type) {
    case M_INPUT:
        rt->received += n;
        if (rt->fg && !rt->fg->done) {
            buf_add(&rt->fg->input, data, n);
            job_flush_input(rt->fg);
        } else {
            buf_add(&rt->typeahead, data, n);
        }
        break;
    case M_SIGNAL:
        if (n == 1)
            deliver_signal(sh, data[0]);
        break;
    case M_RESIZE: {
        int size[2];
        if (n != sizeof size)
            break;
        memcpy(size, data, sizeof size);
        rt->cols = size[0];
        rt->rows = size[1];
        for (Job *j = rt->jobs; j; j = j->next)
            if (j->master >= 0)
                set_winsize(j->master, rt);     /* the kernel sends SIGWINCH */
        char num[16];
        snprintf(num, sizeof num, "%d", rt->cols);
        var_set(sh, "COLUMNS", num);
        snprintf(num, sizeof num, "%d", rt->rows);
        var_set(sh, "LINES", num);
        break;
    }
    case M_RELOAD: {
        char *path = config_path();
        Buf report = {0};                       /* the GUI shows problems */
        config_load(&sh->cfg, path, &report);
        tab_apply_keys(sh);
        buf_free(&report);
        free(path);
        break;
    }
    default: {
        Pending *m = xcalloc(1, sizeof *m), **p = &rt->queue;
        m->type = type;
        m->data = xstrndup(data, n);
        m->n = n;
        while (*p)
            p = &(*p)->next;
        *p = m;
    }
    }
}

static void read_gui(Shell *sh)
{
    Tabrt *rt = sh->rt;
    buf_reserve(&rt->rx, 65536);
    ssize_t r = read(rt->in, rt->rx.s + rt->rx.len, 65536);
    if (r < 0 && errno == EINTR)
        return;
    if (r <= 0) {
        rt->hangup = true;          /* closed tab, or the GUI is gone */
        sh->exiting = true;
        return;
    }
    rt->rx.len += (size_t)r;
    size_t off = 0, n;
    MsgType type;
    const char *data;
    int k;
    while ((k = msg_next(&rt->rx, &off, &type, &data, &n)) == 1)
        receive(sh, type, data, n);
    buf_consume(&rt->rx, off);
    if (k < 0) {
        rt->hangup = true;
        sh->exiting = true;
    }
}

void tab_output(Shell *sh, const char *data, size_t n)
{
    while (n && !sh->rt->hangup) {
        size_t k = n < MSG_CHUNK ? n : MSG_CHUNK;
        if (!msg_send(sh->rt->out, M_OUTPUT, data, k)) {
            sh->rt->hangup = true;
            sh->exiting = true;
        }
        data += k;
        n -= k;
    }
}

void tab_fresh_line(Shell *sh)
{
    if (!sh->rt->hangup)
        msg_send(sh->rt->out, M_FRESH, NULL, 0);
}

void tab_pump(Shell *sh, int timeout, struct pollfd *extra, int nextra)
{
    Tabrt *rt = sh->rt;
    size_t cap = 1 + (size_t)nextra;
    for (Job *j = rt->jobs; j; j = j->next)
        cap += 2;
    struct pollfd *p = xcalloc(cap, sizeof *p);
    nfds_t n = 0;
    p[n++] = (struct pollfd){.fd = rt->hangup ? -1 : rt->in, .events = POLLIN};
    for (Job *j = rt->jobs; j; j = j->next) {
        bool open = j->master >= 0 && !j->eof;
        p[n++] = (struct pollfd){.fd = open ? j->master : -1,
                                 .events = (short)(POLLIN | (j->input.len ? POLLOUT : 0))};
        p[n++] = (struct pollfd){.fd = j->events, .events = POLLIN};
    }
    if (nextra)
        memcpy(p + n, extra, (size_t)nextra * sizeof *p);
    int r = poll(p, n + (nfds_t)nextra, timeout);
    for (int i = 0; i < nextra; i++)
        extra[i].revents = r > 0 ? p[n + (nfds_t)i].revents : 0;
    if (r > 0) {
        n = 1;
        /* the job list only grows at its end and nothing here frees a job */
        for (Job *j = rt->jobs; j; j = j->next, n += 2) {
            size_t total = 0;
            if (p[n].revents & POLLOUT)
                job_flush_input(j);
            if (p[n].revents & (POLLIN | POLLHUP | POLLERR))
                job_read(sh, j, &total);
            if (p[n + 1].revents)
                read_event(sh, j);
        }
        if (p[0].revents)
            read_gui(sh);
    }
    free(p);
}

/* Called from loops and long builtins so that Ctrl+C and closing always work. */
bool sh_poll(Shell *sh)
{
    if (sh->rt) {
        int64_t t = now_ms();
        if (t - sh->rt->last_poll >= 5) {
            sh->rt->last_poll = t;
            tab_pump(sh, 0, NULL, 0);
        }
    } else {
        trap_run_pending(sh);
    }
    return sh_unwinding(sh);
}

/* ---- running jobs ----------------------------------------------------- */

static void begin_fg(Shell *sh, Job *j)
{
    Tabrt *rt = sh->rt;
    rt->fg = j;
    if (rt->typeahead.len) {
        buf_add(&j->input, rt->typeahead.s, rt->typeahead.len);
        rt->typeahead.len = 0;
        job_flush_input(j);
    }
}

/* Everything after the foreground job stopped being one. */
static int end_fg(Shell *sh, Job *j)
{
    Tabrt *rt = sh->rt;
    size_t total = 0;
    while (j->master >= 0 && !j->eof && total < DRAIN_MAX && job_read(sh, j, &total)) { }
    int st = j->status;
    if (j->stopped) {
        rt->fg = NULL;
        list_job(sh, j);
        j->notify = false;
        j->touched = ++rt->clock;
        if (!j->hidden) {
            tab_fresh_line(sh);
            describe(sh, j, STDERR_FILENO);
        }
        if (sh->loop_depth)
            sh->brk = sh->loop_depth;       /* do not start the next round */
        return st;
    }
    if (!j->done) {                         /* hang-up */
        rt->fg = NULL;
        return 129;
    }
    bool interrupted = j->by_signal && st == 128 + SIGINT;
    if (interrupted) {
        sh->interrupted = true;
        sh->status = st;
        rt->typeahead.len = 0;
    } else {
        recover_input(sh, j);
    }
    /* like bash: keep modes set by e.g. `stty`, drop those of a crash */
    struct termios t;
    if (!j->by_signal && j->master >= 0 && tcgetattr(j->master, &t) == 0 && (t.c_lflag & ICANON))
        rt->tio = t;
    if (j->by_signal && st != 128 + SIGINT && st != 128 + SIGPIPE) {
        tab_fresh_line(sh);
        sh_printf(sh, STDERR_FILENO, "%s\n", strsignal(st - 128));
    }
    rt->fg = NULL;
    j->id = 0;
    if (j->eof)
        job_free(sh, j);
    return st;
}

static int wait_fg(Shell *sh, Job *j)
{
    begin_fg(sh, j);
    while (!j->done && !j->stopped && !sh->rt->hangup)
        tab_pump(sh, -1, NULL, 0);
    return end_fg(sh, j);
}

int job_run(Shell *sh, const Stage *stages, int count, const char *text, bool background)
{
    Job *j = launch(sh, stages, count, text, background, -1);
    if (!j)
        return 1;
    if (!background)
        return wait_fg(sh, j);
    list_job(sh, j);
    sh->last_bg = j->last_pid;
    sh_printf(sh, STDERR_FILENO, "[%d] %d\n", j->id, (int)j->last_pid);
    return 0;
}

char *job_capture(Shell *sh, Node *n)
{
    int p[2];
    Buf out = {0};
    if (!pipe_high(p)) {
        sh_err(sh, "pipe: %s", strerror(errno));
        sh->exp_error = true;
        return xstrdup("");
    }
    Job *j = launch(sh, &(Stage){.node = n}, 1, NULL, false, p[1]);
    close(p[1]);
    if (!j) {
        close(p[0]);
        sh->exp_error = true;
        return xstrdup("");
    }
    j->hidden = true;
    set_nonblock(p[0], true);
    begin_fg(sh, j);
    bool open = true;
    while ((open || !j->done) && !sh->rt->hangup && !sh->interrupted) {
        struct pollfd x = {.fd = open ? p[0] : -1, .events = POLLIN};
        tab_pump(sh, -1, &x, 1);
        if (j->stopped && !j->done)
            kill(j->leader, SIGUSR1);
        while (x.revents) {
            buf_reserve(&out, 16384);
            ssize_t r = read(p[0], out.s + out.len, 16384);
            if (r > 0) {
                out.len += (size_t)r;
                out.s[out.len] = '\0';
                continue;
            }
            if (r == 0 || (errno != EAGAIN && errno != EINTR))
                open = false;
            break;
        }
    }
    close(p[0]);
    if (!j->done) {
        kill(-j->pgid, SIGHUP);
        while (!j->done && !sh->rt->hangup)
            tab_pump(sh, -1, NULL, 0);
    }
    sh->status = sh->sub_status = end_fg(sh, j);
    size_t w = 0;
    for (size_t i = 0; i < out.len; i++)
        if (out.s[i])
            out.s[w++] = out.s[i];
    while (w && out.s[w - 1] == '\n')
        w--;
    out.len = w;
    if (out.s)
        out.s[w] = '\0';
    return buf_steal(&out);
}

/* `read` at the prompt: borrow a PTY for its line editing and echo. */
int tab_read_line(Shell *sh, Buf *out, bool silent, char delim)
{
    char pts[64];
    int master = open_master(sh, pts, sizeof pts);
    if (master < 0)
        return 1;
    int s = open(pts, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (s < 0) {
        close(master);
        return 1;
    }
    s = fd_high(s);
    struct termios t = sh->rt->tio;
    if (silent)
        t.c_lflag &= ~(tcflag_t)ECHO;
    if (delim != '\n')
        t.c_lflag &= ~(tcflag_t)ICANON;
    tcsetattr(s, TCSANOW, &t);
    Job *j = job_new(sh, master, NULL);
    j->hidden = true;
    begin_fg(sh, j);
    int st = -1;
    while (st < 0) {
        char c;
        ssize_t r = read(s, &c, 1);
        if (r == 1) {
            if (c == delim)
                st = 0;
            else if (c)
                buf_addc(out, c);
        } else if (r == 0) {
            st = 1;                         /* Ctrl+D */
        } else if (errno == EAGAIN) {
            struct pollfd x = {.fd = s, .events = POLLIN};
            tab_pump(sh, -1, &x, 1);
            if (sh_unwinding(sh))
                st = 130;
        } else if (errno != EINTR) {
            st = 1;
        }
    }
    size_t total = 0;
    while (job_read(sh, j, &total)) { }     /* pending echo */
    close(s);
    if (!sh->interrupted)
        recover_input(sh, j);
    job_free(sh, j);
    return st;
}

/* ---- builtins --------------------------------------------------------- */

static Job *find_job(Shell *sh, const char *who, const char *spec)
{
    Job *found = NULL;
    if (!sh->rt) {
        sh_err(sh, "%s: no job control", who);
        return NULL;
    }
    if (!spec || strcmp(spec, "%+") == 0 || strcmp(spec, "%%") == 0 || strcmp(spec, "%") == 0) {
        found = current_job(sh, NULL);
    } else if (strcmp(spec, "%-") == 0) {
        found = current_job(sh, current_job(sh, NULL));
    } else {
        const char *s = spec + (*spec == '%');
        char *end;
        long id = strtol(s, &end, 10);
        for (Job *j = sh->rt->jobs; j; j = j->next)
            if (j->id && (*end == '\0' && end != s ? j->id == id
                                                   : *spec == '%' && strncmp(j->text, s, strlen(s)) == 0))
                found = j;
    }
    if (!found)
        sh_err(sh, "%s: %s: no such job", who, spec ? spec : "current");
    return found;
}

int bi_jobs(Shell *sh, int argc, char **argv)
{
    (void)argc, (void)argv;
    if (!sh->rt)
        return 0;
    for (Job *j = sh->rt->jobs; j; j = j->next)
        if (j->id) {
            describe(sh, j, STDOUT_FILENO);
            j->notify = false;
        }
    return 0;
}

int bi_fg(Shell *sh, int argc, char **argv)
{
    Job *j = find_job(sh, "fg", argc > 1 ? argv[1] : NULL);
    if (!j)
        return 1;
    if (j->done) {
        sh_err(sh, "fg: job has already finished");
        return 1;
    }
    sh_printf(sh, STDOUT_FILENO, "%s\n", j->text);
    j->background = false;
    j->stopped = false;
    j->notify = false;
    kill(j->leader, SIGUSR1);       /* hands over the terminal, then SIGCONT */
    return wait_fg(sh, j);
}

int bi_bg(Shell *sh, int argc, char **argv)
{
    int st = 0, i = 1;
    do {
        Job *j = find_job(sh, "bg", argc > 1 ? argv[i] : NULL);
        if (!j) {
            st = 1;
        } else if (!j->stopped) {
            sh_err(sh, "bg: job %d is already running", j->id);
        } else {
            char m = mark(sh, j);
            j->background = true;
            j->stopped = false;
            j->touched = ++sh->rt->clock;
            sh->last_bg = j->last_pid;
            kill(j->leader, SIGUSR2);
            sh_printf(sh, STDOUT_FILENO, "[%d]%c %s &\n", j->id, m, j->text);
        }
    } while (++i < argc);
    return st;
}

static int wait_job(Shell *sh, Job *j)
{
    while (!j->done && !sh_unwinding(sh))
        tab_pump(sh, -1, NULL, 0);
    if (!j->done)
        return sh->status;
    j->notify = false;
    return j->status;
}

int bi_wait(Shell *sh, int argc, char **argv)
{
    int st = 0;
    if (sh->rt && argc == 1) {
        for (;;) {
            Job *j = sh->rt->jobs;
            while (j && !(j->id && !j->done && !j->stopped))
                j = j->next;
            if (!j)
                return 0;
            wait_job(sh, j);
            if (sh_unwinding(sh))
                return sh->status;
        }
    }
    if (argc == 1) {
        while (sh->nkids) {
            if (waitpid(sh->kids[0], NULL, 0) < 0 && errno == EINTR) {
                if (trap_run_pending(sh))
                    return sh->exiting ? sh->status : 130;
                continue;
            }
            sh->kids[0] = sh->kids[--sh->nkids];
        }
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '%') {
            Job *j = find_job(sh, "wait", argv[i]);
            st = j ? wait_job(sh, j) : 127;
            continue;
        }
        pid_t pid = (pid_t)strtol(argv[i], NULL, 10);
        bool found = false;
        if (sh->rt) {
            for (Job *j = sh->rt->jobs; j && !found; j = j->next)
                if (j->id && (j->last_pid == pid || j->pgid == pid)) {
                    st = wait_job(sh, j);
                    found = true;
                }
            for (size_t k = 0; k < COUNT_OF(sh->rt->reaped) && !found; k++)
                if (pid > 0 && sh->rt->reaped[k].pid == pid) {
                    st = sh->rt->reaped[k].status;
                    found = true;
                }
        }
        for (int k = 0; k < sh->nkids && !found; k++)
            if (sh->kids[k] == pid) {
                int s = 0;
                while (waitpid(pid, &s, 0) < 0 && errno == EINTR)
                    if (trap_run_pending(sh))
                        return sh->exiting ? sh->status : 130;
                st = wait_status(s);
                sh->kids[k] = sh->kids[--sh->nkids];
                found = true;
            }
        if (!found) {
            sh_err(sh, "wait: pid %s is not a child of this shell", argv[i]);
            st = 127;
        }
    }
    return st;
}

int signal_number(const char *s)
{
    char *end;
    long n = strtol(s, &end, 10);
    if (end != s && !*end)
        return n >= 0 && n < NSIG ? (int)n : -1;
    if (strncasecmp(s, "SIG", 3) == 0)
        s += 3;
    for (int i = 1; i < 32; i++)
        if (sigabbrev_np(i) && strcasecmp(sigabbrev_np(i), s) == 0)
            return i;
    return -1;
}

int bi_kill(Shell *sh, int argc, char **argv)
{
    int sig = SIGTERM, i = 1, st = 0;
    if (i < argc && strcmp(argv[i], "-l") == 0) {
        for (int k = 1; k < 32; k++)
            sh_printf(sh, STDOUT_FILENO, "%2d) SIG%-7s%s", k, sigabbrev_np(k), k % 5 && k < 31 ? "" : "\n");
        return 0;
    }
    if (i < argc && argv[i][0] == '-' && argv[i][1]) {
        const char *name = argv[i] + 1;
        if (strcmp(name, "s") == 0 || strcmp(name, "n") == 0)
            name = i + 1 < argc ? argv[++i] : "";
        else if (strcmp(name, "-") == 0)
            name = "TERM";
        sig = signal_number(name);
        i++;
        if (sig < 0) {
            sh_err(sh, "kill: %s: invalid signal specification", name);
            return 1;
        }
    }
    if (i >= argc) {
        sh_err(sh, "kill: usage: kill [-SIGNAL] PID | %%JOB ...");
        return 2;
    }
    for (; i < argc; i++) {
        pid_t pid;
        if (argv[i][0] == '%') {
            Job *j = find_job(sh, "kill", argv[i]);
            if (!j || j->done) {
                st = 1;
                continue;
            }
            pid = -j->pgid;
            if (j->stopped && (sig == SIGTERM || sig == SIGHUP || sig == SIGINT)) {
                kill(pid, sig);
                kill(pid, SIGCONT);         /* a stopped job cannot die */
                continue;
            }
        } else {
            char *end;
            pid = (pid_t)strtol(argv[i], &end, 10);
            if (*end || end == argv[i]) {
                sh_err(sh, "kill: %s: arguments must be process or job IDs", argv[i]);
                st = 1;
                continue;
            }
        }
        if (kill(pid, sig) < 0) {
            sh_err(sh, "kill: (%s) - %s", argv[i], strerror(errno));
            st = 1;
        }
    }
    return st;
}
