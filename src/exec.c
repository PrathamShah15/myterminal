/* exec.c - executes syntax trees: commands, pipelines, redirections, control flow. */
#include "shell.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tab.h"

#define MAX_FUNC_DEPTH 1000

extern char **environ;

int wait_status(int st)
{
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

/* ---- children --------------------------------------------------------- */

void child_signals(void)
{
    for (int s = 1; s < 32; s++)
        if (s != SIGKILL && s != SIGSTOP)
            signal(s, SIG_DFL);
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
}

/*
 * fork() for a child that keeps interpreting. In thread mode only the calling
 * thread survives; the child touches nothing guarded by a lock another thread
 * could hold, except malloc, which glibc makes consistent across fork().
 */
pid_t sh_fork(Shell *sh)
{
    pid_t pid = fork();
    if (pid < 0) {
        sh_err(sh, "fork: %s", strerror(errno));
    } else if (pid == 0) {
        if (!sh->subshell)
            child_signals();
        sh->subshell = true;
        sh->rt = NULL;
        sh->nkids = 0;
        sh->tail_exec = false;
        trap_reset_child(sh);
    }
    return pid;
}

static int wait_child(pid_t pid)
{
    int st;
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR)
            return 127;
    return wait_status(st);
}

/* ---- traps ------------------------------------------------------------ */

static volatile sig_atomic_t trap_any, trap_seen[32];

static void on_trap(int sig)
{
    trap_seen[sig] = 1;
    trap_any = 1;
}

/* Tabs may be threads, so only forked shells install signal handlers. */
void trap_set(Shell *sh, int sig, const char *action)
{
    char *copy = action ? xstrdup(action) : NULL;
    free(sh->traps[sig]);
    sh->traps[sig] = copy;
    if (sig && !sh->rt) {
        struct sigaction sa = {.sa_handler = !action ? SIG_DFL : *action ? on_trap : SIG_IGN};
        sigemptyset(&sa.sa_mask);
        sigaction(sig, &sa, NULL);          /* no SA_RESTART: `wait` must end */
    }
}

/* A subshell starts without the handlers of its parent. */
void trap_reset_child(Shell *sh)
{
    for (int i = 0; i < 32; i++)
        if (sh->traps[i] && (i == 0 || *sh->traps[i])) {
            free(sh->traps[i]);
            sh->traps[i] = NULL;
            if (i)
                signal(i, SIG_DFL);
        }
    trap_any = 0;
}

static void run_trap(Shell *sh, const char *action)
{
    int st = sh->status, cond = sh->cond_depth;
    char *text = xstrdup(action);           /* the handler may change itself */
    sh_run_string(sh, text, "trap");
    free(text);
    sh->cond_depth = cond;
    if (!sh->exiting)
        sh->status = st;
}

bool trap_run_pending(Shell *sh)
{
    bool ran = false;
    if (!trap_any || sh->rt || sh_unwinding(sh))
        return false;
    trap_any = 0;
    for (int i = 1; i < 32; i++)
        if (trap_seen[i]) {
            trap_seen[i] = 0;
            if (sh->traps[i] && *sh->traps[i]) {
                run_trap(sh, sh->traps[i]);
                ran = true;
            }
        }
    return ran;
}

int trap_exit(Shell *sh, int status)
{
    char *action = sh->traps[0];
    if (action) {
        sh->traps[0] = NULL;                /* runs once */
        sh->brk = sh->cont = 0;
        sh->ret = sh->exiting = sh->interrupted = sh->aborted = false;
        sh->status = status;
        sh_run_string(sh, action, "trap");
        if (sh->exiting)
            status = sh->status;            /* `exit n` inside the handler */
        free(action);
    }
    return status;
}

/* ---- redirections ----------------------------------------------------- */

typedef struct SavedFd {
    struct SavedFd *next;
    int fd, copy;
    bool term;
} SavedFd;

static bool is_term(Shell *sh, int fd) { return sh->rt && sh->rt->term[fd]; }

static void set_term(Shell *sh, int fd, bool on)
{
    if (sh->rt)
        sh->rt->term[fd] = on;
}

static void save_fd(Shell *sh, int fd, SavedFd **list)
{
    if (!list)
        return;
    for (SavedFd *s = *list; s; s = s->next)
        if (s->fd == fd)
            return;
    SavedFd *s = xmalloc(sizeof *s);
    s->fd = fd;
    s->copy = fcntl(fd, F_DUPFD_CLOEXEC, 10);
    s->term = is_term(sh, fd);
    s->next = *list;
    *list = s;
}

static void restore_fds(Shell *sh, SavedFd *list)
{
    while (list) {
        SavedFd *next = list->next;
        if (list->copy >= 0) {
            dup2(list->copy, list->fd);
            close(list->copy);
        } else {
            close(list->fd);
        }
        set_term(sh, list->fd, list->term);
        free(list);
        list = next;
    }
}

/* The file name of a redirection: exactly one field. */
static char *redir_name(Shell *sh, const Redir *r)
{
    StrVec v = {0};
    Word one = *r->target;
    one.next = NULL;
    char *name = NULL;
    if (expand_words(sh, &one, &v)) {
        if (v.n == 1) {
            name = v.v[0];
            v.v[0] = NULL;
            v.n = 0;
        } else {
            sh_err(sh, "ambiguous redirect");
        }
    }
    sv_free(&v);
    return name;
}

static int text_fd(const char *s, size_t n)
{
    int fd = memfd_create("heredoc", MFD_CLOEXEC);
    if (fd < 0)
        return -1;
    if (!write_all(fd, s, n) || lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/*
 * open() for a redirection. Opening a FIFO waits for the other side, which a
 * tab must not do deaf: open it non-blocking and wait with tab_pump().
 */
static int open_target(Shell *sh, const char *name, int flags)
{
    struct stat st;
    int fd;
    if (sh->rt && stat(name, &st) == 0 && S_ISFIFO(st.st_mode) && (flags & O_ACCMODE) != O_RDWR) {
        bool writing = (flags & O_ACCMODE) == O_WRONLY;
        while ((fd = open(name, (flags | O_NONBLOCK | O_CLOEXEC) & ~O_TRUNC, 0666)) < 0 && writing && errno == ENXIO) {
            tab_pump(sh, 20, NULL, 0);          /* no reader yet */
            if (sh_unwinding(sh)) {
                errno = EINTR;
                return -1;
            }
        }
        if (fd >= 0 && !writing) {
            struct pollfd p = {.fd = fd, .events = POLLIN};
            while (!p.revents && !sh_unwinding(sh))
                tab_pump(sh, -1, &p, 1);        /* silent until a writer comes */
        }
        if (fd >= 0)
            set_nonblock(fd, false);
        return fd;
    }
    do {
        fd = open(name, flags | O_CLOEXEC, 0666);
    } while (fd < 0 && errno == EINTR && !sh_poll(sh));
    return fd;
}

/* Perform redirections; with `saved` they can be undone, else they stick. */
static bool redir_apply(Shell *sh, const Redir *r, SavedFd **saved)
{
    for (; r; r = r->next) {
        char *name = NULL;
        int src = -1;
        bool both = r->op == R_OUTERR || r->op == R_APPERR;
        if (r->op == R_HEREDOC || r->op == R_HERESTR) {
            sh->exp_error = false;
            char *s = r->target ? expand_string(sh, r->target, false) : xstrdup("");
            if (sh->exp_error || sh->interrupted) {
                free(s);
                return false;
            }
            Buf b = {0};
            buf_adds(&b, s);
            free(s);
            if (r->op == R_HERESTR)
                buf_addc(&b, '\n');
            src = text_fd(buf_str(&b), b.len);
            buf_free(&b);
            if (src < 0) {
                sh_err(sh, "cannot create here-document: %s", strerror(errno));
                return false;
            }
        } else {
            name = redir_name(sh, r);
            if (!name)
                return false;
        }
        if (r->op == R_DUP) {
            if (strcmp(name, "-") == 0) {
                save_fd(sh, r->fd, saved);
                close(r->fd);
                set_term(sh, r->fd, false);
                free(name);
                continue;
            }
            if (isdigit((unsigned char)name[0]) && !name[1]) {
                int from = name[0] - '0';
                if (fcntl(from, F_GETFD) < 0) {
                    sh_err(sh, "%s: Bad file descriptor", name);
                    free(name);
                    return false;
                }
                if (from != r->fd) {
                    save_fd(sh, r->fd, saved);
                    dup2(from, r->fd);
                    set_term(sh, r->fd, is_term(sh, from));
                }
                free(name);
                continue;
            }
            if (r->fd != STDOUT_FILENO) {
                sh_err(sh, "%s: ambiguous redirect", name);
                free(name);
                return false;
            }
            both = true;            /* >&file is an old spelling of &>file */
        }
        if (src < 0 && sh->rt && strcmp(name, "/dev/tty") == 0) {
            /* builtins run in the tab itself, which has no controlling terminal */
            free(name);
            save_fd(sh, r->fd, saved);
            int nul = open("/dev/null", O_RDWR | O_CLOEXEC);
            if (nul >= 0 && nul != r->fd) {
                dup2(nul, r->fd);
                close(nul);
            }
            set_term(sh, r->fd, true);
            continue;
        }
        if (src < 0) {
            int flags = r->op == R_IN ? O_RDONLY : r->op == R_RDWR ? O_RDWR | O_CREAT
                      : O_WRONLY | O_CREAT | (r->op == R_APPEND || r->op == R_APPERR ? O_APPEND : O_TRUNC);
            src = open_target(sh, name, flags);
            if (src < 0 && sh->interrupted) {
                free(name);
                return false;
            }
            if (src < 0) {
                sh_err(sh, "%s: %s", name, strerror(errno));
                free(name);
                return false;
            }
        }
        free(name);
        src = fd_high(src);
        save_fd(sh, r->fd, saved);
        dup2(src, r->fd);
        set_term(sh, r->fd, false);
        if (both) {
            save_fd(sh, STDERR_FILENO, saved);
            dup2(src, STDERR_FILENO);
            set_term(sh, STDERR_FILENO, false);
        }
        close(src);
    }
    return true;
}

/* ---- finding and starting programs ------------------------------------ */

static bool is_program(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}

/* Full path of a command, or NULL. */
char *find_command(Shell *sh, const char *name)
{
    if (strchr(name, '/'))
        return is_program(name) ? xstrdup(name) : NULL;
    const char *p = var_get(sh, "PATH");
    while (p) {
        size_t n = strcspn(p, ":");
        Buf b = {0};
        buf_add(&b, n ? p : ".", n ? n : 1);
        buf_addc(&b, '/');
        buf_adds(&b, name);
        if (*name && is_program(b.s))
            return buf_steal(&b);
        buf_free(&b);
        p = p[n] ? p + n + 1 : NULL;
    }
    return NULL;
}

static bool in_path_dir(Shell *sh, const char *file)
{
    size_t dir = (size_t)(strrchr(file, '/') - file);
    for (const char *p = var_get(sh, "PATH"); p;) {
        size_t n = strcspn(p, ":");
        if (n && n == dir && strncmp(p, file, n) == 0)
            return true;
        p = p[n] ? p + n + 1 : NULL;
    }
    return false;
}

static const char *base_name(const char *s)
{
    const char *b = strrchr(s, '/');
    return b ? b + 1 : s;
}

/*
 * Should this file be interpreted by MyTerminal itself? Yes for a text file with
 * no #! line or with one naming sh or bash. Programs installed in $PATH are left
 * to the kernel: they may rely on features this interpreter does not have.
 */
static bool is_shell_script(Shell *sh, const char *path)
{
    char head[128];
    if (in_path_dir(sh, path))
        return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    ssize_t n = read(fd, head, sizeof head - 1);
    close(fd);
    if (n < 0 || memchr(head, '\0', (size_t)n))
        return false;
    head[n] = '\0';
    if (n < 2 || head[0] != '#' || head[1] != '!')
        return true;
    head[strcspn(head, "\n")] = '\0';
    char *save, *w = strtok_r(head + 2, " \t\r", &save);
    if (w && strcmp(base_name(w), "env") == 0)
        w = strtok_r(NULL, " \t\r", &save);
    return w && (strcmp(base_name(w), "bash") == 0 || strcmp(base_name(w), "sh") == 0);
}

static void become_script(Shell *sh, const char *arg0, char *const *args, int nargs)
{
    sh_keep_exported_only(sh);
    char *name = xstrdup(arg0);
    sh_set_args(sh, args, nargs);
    free(sh->arg0);
    sh->arg0 = name;
}

/*
 * bash/sh [-eux] SCRIPT [ARG].. runs the script file in-house. Anything else
 * (an interactive bash, `sh -c text`, other options) is the real program.
 */
static void maybe_run_bash(Shell *sh, char **argv)
{
    static const char *const names[] = {"bash", "sh", "/bin/bash", "/bin/sh", "/usr/bin/bash", "/usr/bin/sh"};
    bool known = false, e = false, u = false, x = false;
    for (size_t i = 0; i < COUNT_OF(names); i++)
        known = known || strcmp(argv[0], names[i]) == 0;
    int i = 1, argc = 0;
    for (; known && argv[i] && argv[i][0] == '-' && argv[i][1]; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        known = strspn(argv[i] + 1, "eux") == strlen(argv[i] + 1);
        e = e || strchr(argv[i], 'e');
        u = u || strchr(argv[i], 'u');
        x = x || strchr(argv[i], 'x');
    }
    if (!known || !argv[i])
        return;
    while (argv[i + argc])
        argc++;
    become_script(sh, argv[i], argv + i + 1, argc - 1);
    sh->opt_errexit = e, sh->opt_nounset = u, sh->opt_xtrace = x;
    int status = sh_run_file(sh, argv[i], argv[i]);
    _exit(trap_exit(sh, status) & 0xFF);
}

static void exec_program(Shell *sh, char **argv) __attribute__((noreturn));
static void exec_program(Shell *sh, char **argv)
{
    int argc = 0;
    while (argv[argc])
        argc++;
    maybe_run_bash(sh, argv);
    if (strchr(argv[0], '/')) {
        struct stat st;
        if (stat(argv[0], &st) < 0) {
            int e = errno;
            sh_err(sh, "%s: %s", argv[0], strerror(e));
            _exit(e == ENOENT || e == ENOTDIR ? 127 : 126);
        }
        if (S_ISDIR(st.st_mode)) {
            sh_err(sh, "%s: Is a directory", argv[0]);
            _exit(126);
        }
        if (access(argv[0], X_OK) == 0 && is_shell_script(sh, argv[0])) {
            become_script(sh, argv[0], argv + 1, argc - 1);
            int status = sh_run_file(sh, argv[0], argv[0]);
            _exit(trap_exit(sh, status) & 0xFF);
        }
    }
    environ = sh_envp(sh);      /* execvp() searches this PATH */
    if (*argv[0])
        execvp(argv[0], argv);
    else
        errno = ENOENT;
    int e = errno;
    if (e == ENOENT && !strchr(argv[0], '/')) {
        sh_err(sh, "%s: command not found", argv[0]);
        _exit(127);
    }
    sh_err(sh, "%s: %s", argv[0], strerror(e));
    _exit(e == ENOENT ? 127 : 126);
}

void exec_stage(Shell *sh, const Stage *st)
{
    if (st->node) {
        const Node *n = st->node;
        if (n->kind == N_SUBSHELL && !n->redirs)
            n = n->a;
        sh->tail_exec = n->kind == N_SIMPLE;
        int status = exec_node(sh, (Node *)n);
        _exit(trap_exit(sh, status) & 0xFF);
    }
    if (!redir_apply(sh, st->redirs, NULL))
        _exit(1);
    for (char **a = st->assigns; a && *a; a += 2) {
        var_set(sh, a[0], a[1]);
        var_export(sh, a[0], true);
    }
    exec_program(sh, st->argv);
}

/* ---- simple commands -------------------------------------------------- */

char *shell_quote(const char *s)
{
    if (*s && strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
                        "_-./:=@%+,") == strlen(s))
        return xstrdup(s);
    Buf b = {0};
    buf_addc(&b, '\'');
    for (; *s; s++) {
        if (*s == '\'')
            buf_adds(&b, "'\\''");
        else
            buf_addc(&b, *s);
    }
    buf_addc(&b, '\'');
    return buf_steal(&b);
}

static void trace(Shell *sh, const StrVec *assigns, const StrVec *argv)
{
    Buf b = {0};
    const char *ps4 = var_get(sh, "PS4");
    buf_adds(&b, ps4 ? ps4 : "+ ");
    for (size_t i = 0; i + 1 < assigns->n; i += 2) {
        char *q = *assigns->v[i + 1] ? shell_quote(assigns->v[i + 1]) : xstrdup("");
        buf_printf(&b, "%s%s=%s", i ? " " : "", assigns->v[i], q);
        free(q);
    }
    for (size_t i = 0; i < argv->n; i++) {
        char *q = shell_quote(argv->v[i]);
        buf_printf(&b, "%s%s", i || assigns->n ? " " : "", q);
        free(q);
    }
    buf_addc(&b, '\n');
    sh_write(sh, STDERR_FILENO, b.s, b.len);
    buf_free(&b);
}

static int call_function(Shell *sh, Func *f, char **argv, int argc)
{
    if (sh->func_depth >= MAX_FUNC_DEPTH) {
        sh_err(sh, "%s: maximum function nesting level exceeded (%d)", argv[0], MAX_FUNC_DEPTH);
        sh->aborted = true;
        return 1;
    }
    if (sh_poll(sh))
        return sh->status;
    char **args = sh->args;
    int nargs = sh->nargs, loops = sh->loop_depth;
    Arena *arena = sh->arena, *own = f->arena;
    Node *body = f->body;
    arena_ref(own);             /* the function may redefine itself */
    sh->args = NULL;
    sh->nargs = 0;
    sh_set_args(sh, argv + 1, argc - 1);
    sh->loop_depth = 0;
    sh->arena = own;
    sh->func_depth++;
    Frame frame;
    frame_push(sh, &frame);
    int st = exec_node(sh, body);
    if (sh->ret) {
        sh->ret = false;
        st = sh->status;
    }
    frame_pop(sh, &frame);
    sh->func_depth--;
    sh->arena = arena;
    sh->loop_depth = loops;
    sh_set_args(sh, NULL, 0);
    free(sh->args);
    sh->args = args;
    sh->nargs = nargs;
    arena_unref(own);
    return st;
}

static int run_external(Shell *sh, const Stage *st, const char *text)
{
    if (sh->rt)
        return job_run(sh, st, 1, text, false);
    pid_t pid = sh_fork(sh);
    if (pid < 0)
        return 1;
    if (pid == 0) {
        close_from(10);
        exec_stage(sh, st);
    }
    return wait_child(pid);
}

/* `command name args`: a builtin or program, never a function. */
int exec_call(Shell *sh, char **argv, int argc)
{
    BuiltinFn bi = builtin_find(argv[0]);
    if (bi)
        return bi(sh, argc, argv);
    Stage st = {.argv = argv};
    return run_external(sh, &st, argv[0]);
}

static int exec_builtin(Shell *sh, const StrVec *argv, const Stage *st, const char *text)
{
    if (argv->n == 1)
        return 0;               /* redirections were made permanent already */
    Stage prog = *st;
    prog.argv = argv->v + 1;
    prog.redirs = NULL;
    if (!sh->rt)
        exec_stage(sh, &prog);
    int r = job_run(sh, &prog, 1, text, false);
    sh->exiting = true;         /* a tab cannot be replaced, so end it */
    return r;
}

static bool literal_word(const Word *w, const char *s)
{
    const Part *p = w ? w->parts : NULL;
    return p && !p->next && p->kind == P_LIT && !p->quoted && strcmp(p->text, s) == 0;
}

static int exec_simple(Shell *sh, Node *n)
{
    bool tail = sh->tail_exec;
    sh->tail_exec = false;
    sh->sub_status = 0;
    sh->exp_error = false;
    StrVec argv = {0}, assigns = {0};
    SavedFd *saved = NULL;
    int st = 1;

    if (literal_word(n->words, "multiWatch")) {
        if (redir_apply(sh, n->redirs, &saved))
            st = multiwatch_run(sh, n->words->next);
        restore_fds(sh, saved);
        return st;
    }
    if (!expand_words(sh, n->words, &argv))
        goto failed;
    for (Assign *a = n->assigns; a; a = a->next) {
        char *v = expand_string(sh, a->value, true);
        if (a->append) {
            const char *old = var_get(sh, a->name);
            Buf b = {0};
            buf_adds(&b, old ? old : "");
            buf_adds(&b, v);
            free(v);
            v = buf_steal(&b);
        }
        sv_push(&assigns, xstrdup(a->name));
        sv_push(&assigns, v);
        if (sh->exp_error || sh->interrupted || sh->aborted)
            goto failed;
        if (!argv.n) {          /* later assignments see earlier ones */
            if (!var_set(sh, a->name, v)) {
                if (!sh->rt)
                    sh->aborted = true;
                goto out;
            }
        }
    }
    if (sh->opt_xtrace && (argv.n || assigns.n))
        trace(sh, &assigns, &argv);
    if (!argv.n) {
        st = redir_apply(sh, n->redirs, &saved) ? sh->sub_status : 1;
        restore_fds(sh, saved);
        goto out;
    }

    Stage stage = {.argv = argv.v, .assigns = assigns.v, .redirs = n->redirs};
    Func *f = func_find(sh, argv.v[0]);
    BuiltinFn bi = f ? NULL : builtin_find(argv.v[0]);
    bool is_exec = !f && strcmp(argv.v[0], "exec") == 0;
    if (!f && !bi && !is_exec) {
        if (tail && !sh->traps[0])
            exec_stage(sh, &stage);
        st = run_external(sh, &stage, n->text);
        goto out;
    }
    if (!redir_apply(sh, n->redirs, is_exec ? NULL : &saved)) {
        restore_fds(sh, saved);
        if (is_exec && !sh->rt)
            sh->exiting = true;
        goto out;
    }
    if (is_exec) {
        st = exec_builtin(sh, &argv, &stage, n->text);
        goto out;
    }
    Frame temp;                 /* NAME=value prefix: undone afterwards */
    if (assigns.n) {
        frame_push(sh, &temp);
        for (size_t i = 0; i < assigns.n; i += 2) {
            var_make_local(sh, assigns.v[i]);
            var_set(sh, assigns.v[i], assigns.v[i + 1]);
            var_export(sh, assigns.v[i], true);
        }
    }
    st = f ? call_function(sh, f, argv.v, (int)argv.n) : bi(sh, (int)argv.n, argv.v);
    if (assigns.n)
        frame_pop(sh, &temp);
    restore_fds(sh, saved);
    goto out;
failed:
    if (sh->interrupted)
        st = 130;
    else if (sh->aborted)
        st = sh->status ? sh->status : 1;
out:
    sv_free(&argv);
    sv_free(&assigns);
    return st;
}

/* ---- substitutions ---------------------------------------------------- */

static char *strip(Buf *b)
{
    size_t w = 0;
    for (size_t i = 0; i < b->len; i++)     /* NUL cannot be part of a string */
        if (b->s[i])
            b->s[w++] = b->s[i];
    while (w && b->s[w - 1] == '\n')
        w--;
    b->len = w;
    if (b->s)
        b->s[w] = '\0';
    return buf_steal(b);
}

char *exec_capture(Shell *sh, Node *n)
{
    Buf out = {0};
    if (!n) {
        sh->sub_status = 0;
        return xstrdup("");
    }
    if (n->kind == N_SIMPLE && !n->words && !n->assigns && n->redirs && !n->redirs->next &&
        n->redirs->op == R_IN) {            /* $(<file) */
        char *name = redir_name(sh, n->redirs);
        struct stat fst;
        if (name && stat(name, &fst) == 0 && !S_ISREG(fst.st_mode)) {
            free(name);             /* could block: do it the long way */
            Word cat = {.parts = &(Part){.kind = P_LIT, .quoted = true, .text = "cat"}};
            Node slow = *n;
            slow.words = &cat;
            return exec_capture(sh, &slow);
        }
        sh->sub_status = 1;
        if (name && read_file(name, &out))
            sh->sub_status = 0;
        else if (name)
            sh_err(sh, "%s: %s", name, strerror(errno));
        free(name);
        sh->status = sh->sub_status;
        return strip(&out);
    }
    if (sh->rt)
        return job_capture(sh, n);
    int p[2];
    if (!pipe_high(p)) {
        sh_err(sh, "pipe: %s", strerror(errno));
        sh->exp_error = true;
        return xstrdup("");
    }
    pid_t pid = sh_fork(sh);
    if (pid == 0) {
        dup2(p[1], STDOUT_FILENO);
        close_from(10);
        exec_stage(sh, &(Stage){.node = n});
    }
    close(p[1]);
    for (;;) {
        buf_reserve(&out, 4096);
        ssize_t r = read(p[0], out.s + out.len, 4096);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        out.len += (size_t)r;
    }
    close(p[0]);
    sh->status = sh->sub_status = pid < 0 ? 1 : wait_child(pid);
    return strip(&out);
}

/* ---- pipelines -------------------------------------------------------- */

static int run_pipeline(Shell *sh, Node *n)
{
    if (sh->rt) {
        Stage *st = xcalloc((size_t)n->count, sizeof *st);
        int i = 0;
        for (Node *c = n->a; c; c = c->next)
            st[i++].node = c;
        int r = job_run(sh, st, n->count, n->text, false);
        free(st);
        return r;
    }
    pid_t *pids = xcalloc((size_t)n->count, sizeof *pids);
    int in = -1, i = 0, status = 0, last = 0;
    for (Node *c = n->a; c; c = c->next, i++) {
        int p[2] = {-1, -1};
        if (c->next && !pipe_high(p)) {
            sh_err(sh, "pipe: %s", strerror(errno));
            break;
        }
        pids[i] = sh_fork(sh);
        if (pids[i] == 0) {
            if (in >= 0)
                dup2(in, STDIN_FILENO);
            if (p[1] >= 0)
                dup2(p[1], STDOUT_FILENO);
            close_from(10);
            exec_stage(sh, &(Stage){.node = c});
        }
        if (in >= 0)
            close(in);
        if (p[1] >= 0)
            close(p[1]);
        in = p[0];
        if (pids[i] < 0)
            break;
    }
    if (in >= 0)
        close(in);
    for (int k = 0; k < i; k++) {
        last = wait_child(pids[k]);
        if (last)
            status = last;
    }
    free(pids);
    if (i < n->count)
        return 1;
    return sh->opt_pipefail ? status : last;
}

static void print_time(Shell *sh, const char *label, double s)
{
    sh_printf(sh, STDERR_FILENO, "%s\t%dm%.3fs\n", label, (int)(s / 60), s - 60 * (int)(s / 60));
}

static double secs(struct timeval t) { return (double)t.tv_sec + (double)t.tv_usec / 1e6; }

static int exec_pipe(Shell *sh, Node *n)
{
    struct rusage a = {0}, b = {0};
    int64_t t0 = now_ms();
    if (n->timed) {
        getrusage(RUSAGE_CHILDREN, &a);
        if (sh->rt) {
            a.ru_utime = sh->rt->child_user;
            a.ru_stime = sh->rt->child_sys;
        }
    }
    int st = 0;
    if (n->a) {
        sh->cond_depth += n->negate;
        st = n->count == 1 ? exec_node(sh, n->a) : run_pipeline(sh, n);
        sh->cond_depth -= n->negate;
    }
    if (n->timed) {
        getrusage(RUSAGE_CHILDREN, &b);
        if (sh->rt) {
            b.ru_utime = sh->rt->child_user;
            b.ru_stime = sh->rt->child_sys;
        }
        sh_write(sh, STDERR_FILENO, "\n", 1);
        print_time(sh, "real", (double)(now_ms() - t0) / 1000);
        print_time(sh, "user", secs(b.ru_utime) - secs(a.ru_utime));
        print_time(sh, "sys", secs(b.ru_stime) - secs(a.ru_stime));
    }
    return n->negate ? !st : st;
}

static int exec_background(Shell *sh, Node *n)
{
    if (sh->rt) {
        if (n->a->kind == N_PIPE && !n->a->negate && !n->a->timed && n->a->count > 1) {
            Stage *st = xcalloc((size_t)n->a->count, sizeof *st);
            int i = 0;
            for (Node *c = n->a->a; c; c = c->next)
                st[i++].node = c;
            int r = job_run(sh, st, i, n->text, true);
            free(st);
            return r;
        }
        return job_run(sh, &(Stage){.node = n->a}, 1, n->text, true);
    }
    pid_t pid = sh_fork(sh);
    if (pid < 0)
        return 1;
    if (pid == 0) {
        signal(SIGINT, SIG_IGN);
        signal(SIGQUIT, SIG_IGN);
        int nul = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (nul >= 0)
            dup2(nul, STDIN_FILENO);
        close_from(10);
        exec_stage(sh, &(Stage){.node = n->a});
    }
    sh->kids = xrealloc(sh->kids, (size_t)(sh->nkids + 1) * sizeof *sh->kids);
    sh->kids[sh->nkids++] = pid;
    sh->last_bg = pid;
    return 0;
}

/* ---- control flow ----------------------------------------------------- */

static bool cond_true(Shell *sh, Node *n)
{
    sh->cond_depth++;
    int st = exec_node(sh, n);
    sh->cond_depth--;
    return st == 0;
}

/* After a loop body: true if the loop must stop. */
static bool loop_leave(Shell *sh)
{
    if (sh->brk) {
        sh->brk--;
        return true;
    }
    if (sh->cont && --sh->cont)
        return true;
    return sh_unwinding(sh);
}

static int exec_while(Shell *sh, Node *n)
{
    int st = 0;
    sh->loop_depth++;
    while (!sh_poll(sh)) {
        bool go = cond_true(sh, n->a) == (n->kind == N_WHILE);
        if (sh_unwinding(sh)) {
            if (loop_leave(sh))
                break;
            continue;
        }
        if (!go)
            break;
        st = exec_node(sh, n->b);
        if (loop_leave(sh))
            break;
    }
    sh->loop_depth--;
    return st;
}

static int exec_for(Shell *sh, Node *n)
{
    StrVec v = {0};
    int st = 0;
    if (n->has_in) {
        if (!expand_words(sh, n->words, &v)) {
            sv_free(&v);
            return 1;
        }
    } else {
        for (int i = 0; i < sh->nargs; i++)
            sv_push(&v, xstrdup(sh->args[i]));
    }
    sh->loop_depth++;
    for (size_t i = 0; i < v.n && !sh_poll(sh); i++) {
        if (!var_set(sh, n->name, v.v[i])) {
            st = 1;
            break;
        }
        st = exec_node(sh, n->a);
        if (loop_leave(sh))
            break;
    }
    sh->loop_depth--;
    sv_free(&v);
    return st;
}

static bool arith_step(Shell *sh, const Word *w, int64_t empty, int64_t *v)
{
    *v = empty;
    if (!w || !w->parts)
        return true;
    sh->exp_error = false;
    char *s = expand_string(sh, w, false);
    bool blank = !s[strspn(s, " \t\n")];
    bool good = !sh->exp_error && (blank || arith_eval(sh, s, v));
    free(s);
    return good;
}

static int exec_cfor(Shell *sh, Node *n)
{
    int64_t v;
    int st = 0;
    if (!arith_step(sh, n->expr[0], 0, &v))
        return 1;
    sh->loop_depth++;
    while (!sh_poll(sh)) {
        if (!arith_step(sh, n->expr[1], 1, &v)) {
            st = 1;
            break;
        }
        if (!v)
            break;
        st = exec_node(sh, n->a);
        if (loop_leave(sh))
            break;
        if (!arith_step(sh, n->expr[2], 0, &v)) {
            st = 1;
            break;
        }
    }
    sh->loop_depth--;
    return st;
}

static int exec_case(Shell *sh, Node *n)
{
    int st = 0;
    sh->exp_error = false;
    char *subject = expand_string(sh, n->words, false);
    for (CaseItem *it = n->items; it && !sh->exp_error; it = it->next)
        for (Word *w = it->patterns; w && !sh->exp_error; w = w->next) {
            char *pat = expand_pattern(sh, w, false);
            bool hit = !sh->exp_error && pattern_match(pat, subject);
            free(pat);
            if (hit) {
                st = it->body ? exec_node(sh, it->body) : 0;
                free(subject);
                return st;
            }
        }
    free(subject);
    return sh->exp_error ? 1 : st;
}

static int dispatch(Shell *sh, Node *n)
{
    int st = 0;
    switch (n->kind) {
    case N_SIMPLE: return exec_simple(sh, n);
    case N_PIPE: return exec_pipe(sh, n);
    case N_AND:
    case N_OR:
        sh->cond_depth++;
        st = exec_node(sh, n->a);
        sh->cond_depth--;
        if (!sh_unwinding(sh) && (st == 0) == (n->kind == N_AND))
            st = exec_node(sh, n->b);
        return st;
    case N_SEQ:
        for (Node *c = n->a; c && !sh_unwinding(sh); c = c->next)
            st = exec_node(sh, c);
        return st;
    case N_BG: return exec_background(sh, n);
    case N_SUBSHELL:
        if (sh->rt)
            return job_run(sh, &(Stage){.node = n}, 1, n->text, false);
        return run_external(sh, &(Stage){.node = n->a}, n->text);
    case N_BRACE: return exec_node(sh, n->a);
    case N_IF:
        if (cond_true(sh, n->a))
            return sh_unwinding(sh) ? sh->status : exec_node(sh, n->b);
        if (sh_unwinding(sh))
            return sh->status;
        return n->c ? (n->c->kind == N_IF ? dispatch(sh, n->c) : exec_node(sh, n->c)) : 0;
    case N_WHILE:
    case N_UNTIL: return exec_while(sh, n);
    case N_FOR: return exec_for(sh, n);
    case N_CFOR: return exec_cfor(sh, n);
    case N_CASE: return exec_case(sh, n);
    case N_FUNC:
        func_set(sh, n->name, n->a, sh->arena);
        return 0;
    case N_COND: {
        bool err = false;
        sh->exp_error = false;
        bool r = eval_cond(sh, n->cond, &err);
        return err ? 2 : sh->exp_error ? 1 : !r;
    }
    case N_ARITH: {
        int64_t v;
        return arith_step(sh, n->expr[0], 0, &v) ? v == 0 : 1;
    }
    }
    return 1;
}

int exec_node(Shell *sh, Node *n)
{
    if (!n || sh_unwinding(sh))
        return sh->status;
    int st;
    bool compound = n->kind != N_SIMPLE && n->kind != N_FUNC;
    SavedFd *saved = NULL;
    if (compound && n->redirs) {
        sh->exp_error = false;
        if (redir_apply(sh, n->redirs, &saved)) {
            Node *body = n;
            if (n->kind == N_SUBSHELL && !sh->rt)
                st = run_external(sh, &(Stage){.node = n->a}, n->text);
            else if (n->kind == N_SUBSHELL)
                st = job_run(sh, &(Stage){.node = n->a}, 1, n->text, false);
            else
                st = dispatch(sh, body);
        } else {
            st = 1;
        }
        restore_fds(sh, saved);
    } else {
        st = dispatch(sh, n);
    }
    /* exit, return and an interrupt have set the status themselves */
    if (!(sh->ret || sh->exiting || sh->interrupted))
        sh->status = st;
    else
        st = sh->status;
    if (st && sh->opt_errexit && !sh->cond_depth && !sh_unwinding(sh) &&
        (n->kind == N_SIMPLE || n->kind == N_SUBSHELL || n->kind == N_COND || n->kind == N_ARITH ||
         (n->kind == N_PIPE && !n->negate)))
        sh->exiting = true;
    if (sh->aborted && !sh->rt && !sh->exiting)
        sh->exiting = true;     /* fatal expansion errors end a script */
    if (trap_any && trap_run_pending(sh) && sh->exiting)
        st = sh->status;
    return st;
}
