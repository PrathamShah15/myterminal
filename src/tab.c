/* tab.c - main loop of a tab: receives lines, runs them, sends prompts. */
#include "tab.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void default_termios(struct termios *t)
{
    memset(t, 0, sizeof *t);
    t->c_iflag = ICRNL | IUTF8;
    t->c_oflag = OPOST | ONLCR;
    t->c_cflag = CS8 | CREAD | HUPCL;
    t->c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN;
    t->c_cc[VINTR] = 3;
    t->c_cc[VQUIT] = 28;
    t->c_cc[VERASE] = 127;
    t->c_cc[VKILL] = 21;
    t->c_cc[VEOF] = 4;
    t->c_cc[VSTART] = 17;
    t->c_cc[VSTOP] = 19;
    t->c_cc[VSUSP] = 26;
    t->c_cc[VREPRINT] = 18;
    t->c_cc[VWERASE] = 23;
    t->c_cc[VLNEXT] = 22;
    t->c_cc[VDISCARD] = 15;
    t->c_cc[VMIN] = 1;
    cfsetispeed(t, B38400);
    cfsetospeed(t, B38400);
}

/*
 * The kernel also turns some keys into signals. Keep it in step with the key
 * bindings, so that a key the user freed (say Ctrl+Z) really is free.
 */
void tab_apply_keys(Shell *sh)
{
    static const struct { Action a; int cc; } map[] = {
        {ACT_INTERRUPT, VINTR}, {ACT_SUSPEND, VSUSP}, {ACT_QUIT, VQUIT},
    };
    for (size_t i = 0; i < COUNT_OF(map); i++) {
        KeyCombo k = sh->cfg.keys[map[i].a];
        cc_t c = 0;                         /* 0 disables the character */
        if (k.mods == MOD_CTRL && ((k.key >= 'a' && k.key <= 'z') || k.key == '\\'))
            c = (cc_t)(k.key & 0x1F);
        sh->rt->tio.c_cc[map[i].cc] = c;
    }
}

/* ---- prompt ----------------------------------------------------------- */

/* A directory name may hold anything, including escape sequences. */
static void add_clean(Buf *b, const char *s)
{
    for (; *s; s++)
        buf_addc(b, (unsigned char)*s < 0x20 || *s == 0x7F ? '?' : *s);
}

static void add_cwd(Shell *sh, Buf *b, bool last_only)
{
    const char *pwd = var_get(sh, "PWD"), *home = var_get(sh, "HOME");
    if (!pwd)
        pwd = "?";
    size_t n = home ? strlen(home) : 0;
    bool in_home = n > 1 && strncmp(pwd, home, n) == 0 && (pwd[n] == '/' || !pwd[n]);
    if (last_only) {
        const char *base = strrchr(pwd, '/');
        add_clean(b, in_home && !pwd[n] ? "~" : base && base[1] ? base + 1 : pwd);
        return;
    }
    if (in_home) {
        buf_addc(b, '~');
        pwd += n;
    }
    add_clean(b, pwd);
}

static char *render_prompt(Shell *sh, const char *ps)
{
    Buf b = {0};
    char tmp[256];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    for (; *ps; ps++) {
        if (*ps != '\\' || !ps[1]) {
            buf_addc(&b, *ps);
            continue;
        }
        switch (*++ps) {
        case 'u': {
            const char *u = var_get(sh, "USER");
            buf_adds(&b, u && *u ? u : getuid() ? "user" : "root");
            break;
        }
        case 'h':
        case 'H':
            if (gethostname(tmp, sizeof tmp) == 0) {
                tmp[sizeof tmp - 1] = '\0';
                if (*ps == 'h')
                    tmp[strcspn(tmp, ".")] = '\0';
                buf_adds(&b, tmp);
            }
            break;
        case 'w': add_cwd(sh, &b, false); break;
        case 'W': add_cwd(sh, &b, true); break;
        case '$': buf_addc(&b, getuid() ? '$' : '#'); break;
        case '?': buf_printf(&b, "%d", sh->status); break;
        case 't': strftime(tmp, sizeof tmp, "%H:%M:%S", &tm); buf_adds(&b, tmp); break;
        case 'A': strftime(tmp, sizeof tmp, "%H:%M", &tm); buf_adds(&b, tmp); break;
        case 'd': strftime(tmp, sizeof tmp, "%a %b %d", &tm); buf_adds(&b, tmp); break;
        case 's': buf_adds(&b, "myterminal"); break;
        case 'n': buf_addc(&b, '\n'); break;
        case 'e': buf_addc(&b, '\033'); break;
        case '0':
            if (strncmp(ps, "033", 3) == 0) {
                buf_addc(&b, '\033');
                ps += 2;
            }
            break;
        case '[':
        case ']': break;    /* the GUI measures the prompt itself */
        default:
            if (*ps != '\\')
                buf_addc(&b, '\\');
            buf_addc(&b, *ps);
        }
    }
    return buf_steal(&b);
}

static void send_prompt(Shell *sh, bool continuation)
{
    Tabrt *rt = sh->rt;
    if (!continuation)
        jobs_notify(sh);
    const char *cwd = var_get(sh, "PWD"), *ps = var_get(sh, continuation ? "PS2" : "PS1");
    char *text = render_prompt(sh, ps ? ps : continuation ? "> " : sh->cfg.prompt);
    Buf b = {0};
    InputAck ack = {.received = rt->received, .more = rt->typeahead.len > 0};
    buf_add(&b, &ack, sizeof ack);
    buf_addc(&b, continuation ? '2' : '1');
    buf_adds(&b, cwd ? cwd : "/");
    buf_addc(&b, '\0');
    buf_adds(&b, text);
    free(text);
    msg_send(rt->out, M_PROMPT, b.s, b.len);
    buf_free(&b);
}

/* ---- commands --------------------------------------------------------- */

static void run_line(Shell *sh, const char *line)
{
    Tabrt *rt = sh->rt;
    buf_adds(&rt->partial, line);
    buf_addc(&rt->partial, '\n');
    ParseOpts opts = sh_parse_opts(sh, true);
    ParseResult r;
    sh_parse(rt->partial.s, &opts, &r);
    if (r.status == PARSE_INCOMPLETE) {
        arena_unref(r.arena);
        send_prompt(sh, true);
        return;
    }
    rt->partial.len--;                      /* the final newline */
    rt->partial.s[rt->partial.len] = '\0';
    if (rt->partial.s[strspn(rt->partial.s, " \t\n")])
        hist_add(sh->hist, rt->partial.s);
    buf_free(&rt->partial);
    if (r.status == PARSE_ERROR) {
        sh_err(sh, "%s", r.err);
        sh->status = 2;
    } else if (r.node) {
        bool warned = rt->warned_jobs;
        rt->idle = false;
        rt->last_poll = 0;
        sh->arena = r.arena;
        exec_node(sh, r.node);
        sh->arena = NULL;
        rt->idle = true;
        sh->brk = sh->cont = sh->loop_depth = sh->cond_depth = 0;
        sh->ret = sh->interrupted = sh->aborted = sh->exp_error = false;
        if (warned && !sh->exiting)
            rt->warned_jobs = false;
    }
    arena_unref(r.arena);
    if (!sh->exiting)
        send_prompt(sh, false);
}

static void search(Shell *sh, const char *term)
{
    StrVec v = {0};
    if (!hist_search(sh->hist, term, &v))
        sh_printf(sh, STDOUT_FILENO, "No match for search term in history\n");
    for (size_t i = 0; i < v.n; i++)
        sh_printf(sh, STDOUT_FILENO, "%s\n", v.v[i]);
    sv_free(&v);
}

static void handle(Shell *sh, const Pending *m)
{
    Tabrt *rt = sh->rt;
    switch (m->type) {
    case M_LINE:
        run_line(sh, m->data);
        break;
    case M_CANCEL:
        buf_free(&rt->partial);
        sh->status = 130;
        send_prompt(sh, false);
        break;
    case M_EOF:
        if (rt->partial.len) {
            buf_free(&rt->partial);
            sh_err(sh, "syntax error: unexpected end of file");
            sh->status = 2;
            send_prompt(sh, false);
        } else {
            char *argv[] = {"exit", NULL};
            bool warned = rt->warned_jobs;
            rt->idle = false;
            builtin_find("exit")(sh, 1, argv);
            rt->idle = true;
            if (!sh->exiting) {
                send_prompt(sh, false);
                rt->warned_jobs = !warned;
            }
        }
        break;
    case M_SEARCH:
        search(sh, m->data);
        send_prompt(sh, false);
        break;
    default:
        break;
    }
}

void tab_main(TabArgs *args)
{
    /*
     * All signals stay blocked: they are meant for the GUI thread or for jobs,
     * and the leader of a job relies on inheriting this mask.
     */
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, NULL);

    int nul = open("/dev/null", O_RDWR);
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
    enum { STD_FDS = 2 };       /* keep stderr for sanitizer reports */
#else
    enum { STD_FDS = 3 };
#endif
    for (int fd = 0; fd < STD_FDS && nul >= 0; fd++)
        dup2(nul, fd);
    if (nul > 2)
        close(nul);

    Tabrt rt = {.in = args->in, .out = args->out, .cols = args->cols, .rows = args->rows, .idle = true};
    rt.term[0] = rt.term[1] = rt.term[2] = true;
    default_termios(&rt.tio);

    Shell sh;
    if (args->cwd && chdir(args->cwd) != 0) { /* stay where we are */ }
    sh_init(&sh, "myterminal", args->hist);
    sh.rt = &rt;
    Buf report = {0};
    config_load(&sh.cfg, args->rc, &report);
    tab_apply_keys(&sh);
    buf_free(&report);
    static const char *const env[][2] = {
        {"TERM", "xterm-256color"}, {"COLORTERM", "truecolor"}, {"TERM_PROGRAM", "myterminal"},
    };
    for (size_t i = 0; i < COUNT_OF(env); i++) {
        var_set(&sh, env[i][0], env[i][1]);
        var_export(&sh, env[i][0], true);
    }
    char num[16];
    snprintf(num, sizeof num, "%d", rt.cols);
    var_set(&sh, "COLUMNS", num);
    var_export(&sh, "COLUMNS", false);
    snprintf(num, sizeof num, "%d", rt.rows);
    var_set(&sh, "LINES", num);
    var_export(&sh, "LINES", false);
    alias_set(&sh, "ls", "ls --color=auto");
    alias_set(&sh, "grep", "grep --color=auto");
    const char *home = var_get(&sh, "HOME");
    if (home) {
        Buf p = {0};
        buf_printf(&p, "%s/.myterminal_profile", home);
        if (access(p.s, R_OK) == 0) {
            rt.idle = false;
            sh.source_depth++;
            sh_run_file(&sh, p.s, p.s);
            sh.source_depth--;
            rt.idle = true;
            sh.ret = sh.interrupted = sh.aborted = false;
        }
        buf_free(&p);
    }
    if (!sh.exiting)
        send_prompt(&sh, false);

    while (!sh.exiting) {
        if (!rt.queue) {
            tab_pump(&sh, -1, NULL, 0);
            jobs_notify(&sh);
        }
        if (rt.queue) {
            Pending *m = rt.queue;
            rt.queue = m->next;
            handle(&sh, m);
            free(m->data);
            free(m);
        }
        if (rt.typeahead.len && !sh.exiting) {
            Buf b = {0};
            InputAck ack = {.received = rt.received};
            buf_add(&b, &ack, sizeof ack);
            buf_add(&b, rt.typeahead.s, rt.typeahead.len);
            msg_send(rt.out, M_TYPEAHEAD, b.s, b.len);
            buf_free(&b);
            rt.typeahead.len = 0;
        }
    }
    if (!rt.hangup)
        trap_exit(&sh, sh.status);
    jobs_hangup(&sh);
    if (!rt.hangup)
        msg_send(rt.out, M_EXIT, NULL, 0);
    while (rt.queue) {
        Pending *m = rt.queue;
        rt.queue = m->next;
        free(m->data);
        free(m);
    }
    buf_free(&rt.rx);
    buf_free(&rt.typeahead);
    buf_free(&rt.partial);
    close(rt.in);
    close(rt.out);
    sh_free(&sh);
    free(args->cwd);
    free(args->rc);
    free(args);
}
