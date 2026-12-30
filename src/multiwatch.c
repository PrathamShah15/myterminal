/*
 * multiwatch.c - multiWatch ["cmd1", "cmd2", ...]
 *
 * Every command runs in a process of its own, in parallel, writing to its own
 * pipe. One poll() waits for all pipes together with the time of the next
 * re-run, so nothing spins while the commands are quiet.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "tab.h"

#define RULE "----------------------------------------------------\n"
#define GATHER_MS 40            /* pieces that arrive together stay together */
#define PARTIAL_MS 250          /* then show a line even without its newline */
#define PIECE_MAX 65536

typedef struct {
    char *cmd;
    ParseResult prog;
    pid_t pid;                  /* also its process group; 0 = not running */
    int fd;                     /* read end, -1 after end of file */
    int64_t next_run, gathered; /* gathered: when the first unshown byte came */
    Buf out;
} Watch;

static volatile sig_atomic_t stop_flag;
static void on_stop(int sig) { (void)sig; stop_flag = 1; }

static int64_t earliest(int64_t a, int64_t b) { return a < 0 || b < a ? b : a; }

/* Split [ "a", "b" ] using the quoting mask from expand_masked(). */
static bool parse_list(const char *s, const char *q, StrVec *out)
{
    size_t i = 0;
#define SKIP() while (s[i] && !q[i] && strchr(" \t\n", s[i])) i++
    SKIP();
    if (q[i] || s[i++] != '[')
        return false;
    for (;;) {
        SKIP();
        size_t start = i;
        while (s[i] && q[i])
            i++;
        if (i == start)
            return false;
        sv_push(out, xstrndup(s + start, i - start));
        SKIP();
        if (s[i] == ',' && !q[i]) {
            i++;
            continue;
        }
        if (s[i++] != ']')
            return false;
        SKIP();
        return !s[i];
    }
#undef SKIP
}

static void show(Shell *sh, Watch *w, size_t n)
{
    Buf b = {0};
    buf_printf(&b, "\"%s\", %lld:\n" RULE, w->cmd, (long long)time(NULL));
    buf_add(&b, w->out.s, n);
    if (w->out.s[n - 1] != '\n')
        buf_addc(&b, '\n');
    buf_adds(&b, RULE);
    sh_write(sh, STDOUT_FILENO, b.s, b.len);
    buf_free(&b);
    buf_consume(&w->out, n);
}

static bool start(Shell *sh, Watch *w)
{
    int p[2];
    if (!pipe_high(p)) {
        sh_err(sh, "multiWatch: pipe: %s", strerror(errno));
        return false;
    }
    w->pid = sh_fork(sh);
    if (w->pid == 0) {
        child_signals();
        setsid();               /* own group, and no terminal to fight over */
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0)
            dup2(nul, STDIN_FILENO);
        dup2(p[1], STDOUT_FILENO);
        dup2(p[1], STDERR_FILENO);
        close_from(10);
        exec_stage(sh, &(Stage){.node = w->prog.node});
    }
    close(p[1]);
    if (w->pid < 0) {
        close(p[0]);
        w->pid = 0;
        return false;
    }
    w->fd = p[0];
    set_nonblock(w->fd, true);
    return true;
}

/* Stop every command, politely first, and reap it. */
static void stop_all(Watch *w, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (w[i].pid) {
            /* the group may not exist yet if the child has not run setsid() */
            if (kill(-w[i].pid, SIGTERM) < 0)
                kill(w[i].pid, SIGTERM);
            kill(-w[i].pid, SIGCONT);
        }
    int64_t deadline = now_ms() + 300;
    for (bool left = true; left;) {
        left = false;
        bool late = now_ms() >= deadline;
        for (size_t i = 0; i < n; i++) {
            if (!w[i].pid)
                continue;
            if (late) {
                kill(-w[i].pid, SIGKILL);
                kill(w[i].pid, SIGKILL);
            }
            pid_t r = waitpid(w[i].pid, NULL, late ? 0 : WNOHANG);
            if (r == 0) {
                left = true;
            } else {
                kill(-w[i].pid, SIGKILL);   /* stragglers of its pipeline */
                w[i].pid = 0;
            }
        }
        if (left)
            nanosleep(&(struct timespec){.tv_nsec = 5000000}, NULL);
    }
}

static void read_output(Watch *w)
{
    while (w->out.len < PIECE_MAX) {
        buf_reserve(&w->out, 16384);
        ssize_t r = read(w->fd, w->out.s + w->out.len, 16384);
        if (r > 0) {
            if (!w->out.len)
                w->gathered = now_ms();
            w->out.len += (size_t)r;
            w->out.s[w->out.len] = '\0';
            continue;
        }
        if (r < 0 && errno == EINTR)
            continue;
        if (r == 0 || errno != EAGAIN) {
            close(w->fd);
            w->fd = -1;
        }
        return;
    }
}

int multiwatch_run(Shell *sh, const Word *args)
{
    char *mask;
    sh->exp_error = false;
    char *text = expand_masked(sh, args, &mask), *list = text;
    if (sh->exp_error || sh->interrupted) {
        free(text);
        free(mask);
        return 1;
    }
    double every = sh->cfg.watch_interval;
    bool good = true;
    if (strncmp(list, "-n ", 3) == 0) {
        char *end;
        every = strtod(list + 3, &end);
        good = end != list + 3 && *end == ' ' && every >= 0.1 && every <= 86400;
        list = end;
    }
    StrVec cmds = {0};
    good = good && parse_list(list, mask + (list - text), &cmds);
    free(text);
    free(mask);
    if (!good) {
        sh_err(sh, "usage: multiWatch [-n seconds] [\"command 1\", \"command 2\", ...]");
        sv_free(&cmds);
        return 2;
    }

    int st = 0;
    Watch *w = xcalloc(cmds.n, sizeof *w);
    ParseOpts opts = sh_parse_opts(sh, false);
    for (size_t i = 0; i < cmds.n; i++) {
        w[i].cmd = cmds.v[i];
        w[i].fd = -1;
        sh_parse(cmds.v[i], &opts, &w[i].prog);
        if (w[i].prog.status != PARSE_OK || !w[i].prog.node) {
            sh_err(sh, "multiWatch: \"%s\": %s", w[i].cmd,
                   w[i].prog.status == PARSE_OK ? "empty command" : w[i].prog.err);
            st = 2;
        }
    }
    struct sigaction sa = {.sa_handler = on_stop}, old_int, old_term, old_hup;
    bool own_signals = !sh->rt;
    if (own_signals) {
        stop_flag = 0;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, &old_int);
        sigaction(SIGTERM, &sa, &old_term);
        sigaction(SIGHUP, &sa, &old_hup);
    }
    struct pollfd *p = xcalloc(cmds.n, sizeof *p);
    while (!st && !sh_unwinding(sh) && !(own_signals && stop_flag)) {
        int64_t now = now_ms(), wake = -1;
        for (size_t i = 0; i < cmds.n && !st; i++) {
            Watch *x = &w[i];
            if (x->pid && x->fd < 0) {      /* output finished: reap it */
                if (waitpid(x->pid, NULL, WNOHANG) != 0) {
                    x->pid = 0;
                    x->next_run = now + (int64_t)(every * 1000);
                } else {
                    wake = earliest(wake, now + 20);
                }
            }
            if (x->out.len) {
                int64_t due = x->gathered + GATHER_MS;
                if (x->fd < 0 || x->out.len >= PIECE_MAX) {
                    show(sh, x, x->out.len);
                } else if (now >= due) {
                    char *nl = memrchr(x->out.s, '\n', x->out.len);
                    if (nl)
                        show(sh, x, (size_t)(nl - x->out.s) + 1);
                    if (x->out.len && now >= x->gathered + PARTIAL_MS)
                        show(sh, x, x->out.len);
                    if (x->out.len)
                        wake = earliest(wake, nl ? (x->gathered = now) + PARTIAL_MS
                                                 : x->gathered + PARTIAL_MS);
                } else {
                    wake = earliest(wake, due);
                }
            }
            if (!x->pid) {
                if (now >= x->next_run) {
                    if (!start(sh, x))
                        st = 1;
                } else {
                    wake = earliest(wake, x->next_run);
                }
            }
            p[i] = (struct pollfd){.fd = x->fd, .events = POLLIN};
        }
        if (st)
            break;
        int timeout = wake < 0 ? -1 : wake > now ? (int)(wake - now) : 0;
        if (sh->rt)
            tab_pump(sh, timeout, p, (int)cmds.n);
        else if (poll(p, cmds.n, timeout) < 0)
            continue;                       /* EINTR: re-check stop_flag */
        for (size_t i = 0; i < cmds.n; i++)
            if (p[i].revents)
                read_output(&w[i]);
    }
    stop_all(w, cmds.n);
    if (own_signals) {
        sigaction(SIGINT, &old_int, NULL);
        sigaction(SIGTERM, &old_term, NULL);
        sigaction(SIGHUP, &old_hup, NULL);
        if (stop_flag)
            st = 130;
    }
    if (sh->interrupted)
        st = 130;
    for (size_t i = 0; i < cmds.n; i++) {
        if (w[i].fd >= 0)
            close(w[i].fd);
        buf_free(&w[i].out);
        arena_unref(w[i].prog.arena);
    }
    free(w);
    free(p);
    sv_free(&cmds);
    return st;
}
