/*
 * gui_test.c - drives the real MyTerminal window through X11 and checks what it
 * shows. Every scenario runs in thread mode and in process mode; both must give
 * the same results. Keys and clicks are X events; the screen text is read with
 * the SIGUSR1 dump that MyTerminal writes when MYTERMINAL_DUMP is set.
 *
 * usage: gui_test PATH_TO_MYTERMINAL [thread|process] [scenario]
 */
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static Display *dpy;
static Window win, mine;
static pid_t app;
static char bin[4096], home[64], dump_file[64], log_file[64];
static const char *mode = "thread", *scenario = "", *only;
static int passed, failed, slow = 1;
static char *dumped;            /* last dump */
static char out[1 << 20];       /* output of the last run() */

static void nap(int ms)
{
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

static double clock_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void check_(bool ok, int line, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void check_(bool ok, int line, const char *fmt, ...)
{
    if (ok) {
        passed++;
        return;
    }
    failed++;
    va_list ap;
    va_start(ap, fmt);
    printf("FAIL [%s/%s] line %d: ", mode, scenario, line);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}
#define CHECK(c) check_(c, __LINE__, "%s", #c)

static void has_(const char *hay, const char *needle, int line)
{
    size_t n = hay ? strlen(hay) : 0;
    check_(hay && strstr(hay, needle), line, "expected <<%s>> in <<%s>>", needle, hay ? hay + (n > 900 ? n - 900 : 0) : "(null)");
}
#define HAS(needle) has_(out, needle, __LINE__)
#define HASNT(needle) check_(!strstr(out, needle), __LINE__, "did not expect <<%s>> in <<%s>>", needle, out)
#define IS(want) check_(strcmp(out, want) == 0, __LINE__, "\n  want <<%s>>\n  got  <<%s>>", want, out)

/* ---- input ------------------------------------------------------------ */

static void send_key(KeySym sym, unsigned state)
{
    KeyCode code = XKeysymToKeycode(dpy, sym);
    if (!code) {                /* not on this keyboard: put it on a spare key */
        code = 255;
        XChangeKeyboardMapping(dpy, code, 1, &sym, 1);
        XSync(dpy, False);
        nap(30);
    }
    int per;
    KeySym *map = XGetKeyboardMapping(dpy, code, 1, &per);
    if (per > 1 && map[0] != sym && map[1] == sym)
        state |= ShiftMask;
    XFree(map);
    XKeyEvent e = {.type = KeyPress, .display = dpy, .window = win, .root = DefaultRootWindow(dpy),
                   .keycode = code, .state = state, .same_screen = True, .time = CurrentTime};
    XSendEvent(dpy, win, True, KeyPressMask, (XEvent *)&e);
    e.type = KeyRelease;
    XSendEvent(dpy, win, True, KeyReleaseMask, (XEvent *)&e);
}

/* "ctrl+shift+t", "Up", "alt+2" */
static void key(const char *spec)
{
    unsigned state = 0;
    char buf[64];
    snprintf(buf, sizeof buf, "%s", spec);
    char *p = buf, *plus;
    while ((plus = strchr(p, '+')) && plus[1]) {
        *plus = '\0';
        state |= strcmp(p, "ctrl") == 0 ? ControlMask : strcmp(p, "alt") == 0 ? Mod1Mask : ShiftMask;
        p = plus + 1;
    }
    KeySym k = XStringToKeysym(p);
    if ((state & ShiftMask) && k >= XK_a && k <= XK_z)
        k -= XK_a - XK_A;
    send_key(k, state);
    XFlush(dpy);
}

static void type(const char *s)
{
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '\n') {
            send_key(XK_Return, 0);
        } else if (c < 0x80) {
            send_key(c, 0);
        } else {                /* two- or three-byte UTF-8 */
            unsigned long u = c < 0xE0 ? (c & 0x1Ful) << 6 | (s[1] & 0x3Ful)
                                       : (c & 0x0Ful) << 12 | (s[1] & 0x3Ful) << 6 | (s[2] & 0x3Ful);
            s += c < 0xE0 ? 1 : 2;
            send_key(u < 0x100 ? u : 0x01000000 | u, 0);
            XSync(dpy, False);
            nap(60);            /* the spare key is remapped each time */
        }
    }
    XFlush(dpy);
}

static void button(int type_, unsigned b, int x, int y, unsigned state)
{
    static Time t = 1000;
    XButtonEvent e = {.type = type_, .display = dpy, .window = win, .root = DefaultRootWindow(dpy), .x = x, .y = y,
                      .button = b, .state = state, .same_screen = True, .time = t += 20};
    XSendEvent(dpy, win, True, type_ == ButtonPress ? ButtonPressMask : ButtonReleaseMask, (XEvent *)&e);
    XFlush(dpy);
}

static void motion(int x, int y)
{
    XMotionEvent e = {.type = MotionNotify, .display = dpy, .window = win, .root = DefaultRootWindow(dpy), .x = x, .y = y,
                      .state = Button1Mask, .same_screen = True};
    XSendEvent(dpy, win, True, PointerMotionMask, (XEvent *)&e);
    XFlush(dpy);
}

static void click(int x, int y)
{
    button(ButtonPress, 1, x, y, 0);
    button(ButtonRelease, 1, x, y, Button1Mask);
}

/* ---- reading the screen ----------------------------------------------- */

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return NULL;
    char *s = malloc(1 << 22);
    size_t n = fread(s, 1, (1 << 22) - 1, f);
    s[n] = '\0';
    fclose(f);
    return s;
}

static bool take_dump(void)
{
    unlink(dump_file);
    XSync(dpy, False);
    if (kill(app, SIGUSR1) < 0)
        return false;
    for (int i = 0; i < 4000; i++) {
        char *s = access(dump_file, R_OK) == 0 ? slurp(dump_file) : NULL;
        if (s) {
            free(dumped);
            dumped = s;
            return true;
        }
        if (waitpid(app, NULL, WNOHANG) != 0)
            return false;
        nap(1);
    }
    return false;
}

typedef struct { int number, prompts, pid, cols, rows, cx, cy, alt; char state[16], cwd[512], label[256]; char *text; } Info;

/* Parse the section of tab `number` (0 = active). `text` ends at the next one. */
static bool info(int number, Info *t)
{
    static char *text;
    if (!take_dump())
        return false;
    char act[16];
    for (char *p = dumped; (p = strstr(p, "=== tab ")); p += 4) {
        memset(t, 0, sizeof *t);
        sscanf(p, "=== tab %d %15s", &t->number, act);
        bool active = strcmp(act, "active") == 0;
        if (number ? t->number != number : !active)
            continue;
        sscanf(strstr(p, "state="), "state=%15s prompts=%d pid=%d size=%dx%d cursor=%d,%d alt=%d cwd=%511s label=%255[^\n]",
               t->state, &t->prompts, &t->pid, &t->cols, &t->rows, &t->cx, &t->cy, &t->alt, t->cwd, t->label);
        char *body = strchr(p, '\n') + 1, *end = strstr(body, "\n=== tab ");
        free(text);
        if (!end && *body)
            body[strlen(body) - 1] = '\0';           /* the final newline */
        t->text = text = end ? strndup(body, (size_t)(end - body)) : strdup(body);
        return true;
    }
    return false;
}

static int tab_count(void)
{
    int n = 0;
    if (take_dump())
        for (char *p = dumped; (p = strstr(p, "=== tab ")); p++)
            n++;
    return n;
}

static bool wait_prompts(int more_than, double seconds)
{
    Info t;
    for (double end = clock_s() + seconds * slow; clock_s() < end; nap(10))
        if (info(0, &t) && strcmp(t.state, "prompt") == 0 && t.prompts > more_than)
            return true;
    return false;
}

static bool wait_text(const char *needle, double seconds)
{
    Info t;
    for (double end = clock_s() + seconds * slow; clock_s() < end; nap(15))
        if (info(0, &t) && strstr(t.text, needle))
            return true;
    return false;
}

static bool wait_state(const char *state, double seconds)
{
    Info t;
    for (double end = clock_s() + seconds * slow; clock_s() < end; nap(10))
        if (info(0, &t) && strcmp(t.state, state) == 0)
            return true;
    return false;
}

static size_t mark_at;
static int mark_prompts;

/* Remember where the active tab's text ends now. */
static void mark(void)
{
    Info t = {0};
    if (info(0, &t)) {
        mark_at = strlen(t.text);
        mark_prompts = t.prompts;
    }
}

/* Text since mark() without the command echo and the final prompt line. */
static void collect(void)
{
    Info t = {0};
    out[0] = '\0';
    if (!info(0, &t) || strlen(t.text) < mark_at)
        return;
    char *s = t.text + mark_at, *nl = strchr(s, '\n');
    s = nl ? nl + 1 : s + strlen(s);
    snprintf(out, sizeof out, "%s", s);
    size_t n = strlen(out);
    while (n && out[n - 1] == '\n')
        out[--n] = '\0';
    char *last = strrchr(out, '\n');
    if (strcmp(t.state, "prompt") == 0)     /* drop the prompt */
        *(last ? last : out) = '\0';
}

/* Type a command, wait until it finished, and leave its output in `out`. */
static void run_(const char *cmd, int line)
{
    mark();
    type(cmd);
    type("\n");
    if (!wait_prompts(mark_prompts, 20))
        check_(false, line, "no prompt after <<%s>>", cmd);
    collect();
}
#define RUN(cmd) run_(cmd, __LINE__)

/* The text of the command line being edited (after the last prompt). */
static const char *editing(void)
{
    static char line[8192];
    Info t = {0};
    XSync(dpy, False);
    info(0, &t);
    char *p = t.text, *last = NULL;
    while (p && (p = strstr(p, "> "))) {
        last = p + 2;
        p += 2;
    }
    size_t n = t.text ? strlen(t.text) : 0;
    if (n && t.text[n - 1] == '>')
        last = t.text + n;
    snprintf(line, sizeof line, "%s", last ? last : "");
    return line;
}
#define EDIT(want) do { const char *e_ = editing(); check_(strcmp(e_, want) == 0, __LINE__, "command line is <<%s>>, want <<%s>>", e_, want); } while (0)

/* ---- starting and stopping -------------------------------------------- */

static bool find_window(Window w)
{
    XClassHint c;
    if (XGetClassHint(dpy, w, &c)) {
        bool hit = strcmp(c.res_class, "MyTerminal") == 0;
        XFree(c.res_name);
        XFree(c.res_class);
        XWindowAttributes a;
        if (hit && XGetWindowAttributes(dpy, w, &a) && a.map_state == IsViewable) {
            win = w;
            return true;
        }
    }
    Window root, parent, *kids;
    unsigned n;
    bool found = false;
    if (XQueryTree(dpy, w, &root, &parent, &kids, &n)) {
        for (unsigned i = 0; i < n && !found; i++)
            found = find_window(kids[i]);
        if (kids)
            XFree(kids);
    }
    return found;
}

static void launch(void)
{
    app = fork();
    if (app == 0) {
        setenv("HOME", home, 1);
        setenv("MYTERMINAL_DUMP", dump_file, 1);
        setenv("LC_ALL", "C.UTF-8", 1);
        setenv("USER", "user", 1);
        setenv("EDITOR", "vi", 1);
        unsetenv("MYTERMINALRC");
        umask(022);
        if (chdir(home) < 0)
            _exit(1);
        int fd = open(log_file, O_WRONLY | O_CREAT | O_APPEND, 0600);
        dup2(fd, 1);
        dup2(fd, 2);
        close(fd);
        close(ConnectionNumber(dpy));
        if (strcmp(mode, "process") == 0)
            execl(bin, bin, "useProcess=True", (char *)NULL);
        else
            execl(bin, bin, (char *)NULL);
        _exit(127);
    }
    win = None;
    for (int i = 0; i < 500 && !win; i++) {
        find_window(DefaultRootWindow(dpy));
        nap(10);
    }
    CHECK(win != None);
    CHECK(wait_prompts(0, 10));
}

/* Wait for the program to end; returns its exit status or -1. */
static int reap(double seconds)
{
    int st;
    for (double end = clock_s() + seconds * slow; clock_s() < end; nap(10))
        if (waitpid(app, &st, WNOHANG) == app) {
            app = 0;
            return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
        }
    return -1;
}

static void quit_app(void)
{
    if (!app)
        return;
    kill(app, SIGTERM);
    int st = reap(6);
    check_(st == 0, __LINE__, "exit status %d after SIGTERM", st);
    if (st < 0) {
        kill(app, SIGKILL);
        waitpid(app, NULL, 0);
        app = 0;
    }
}

static void write_file(const char *name, const char *text)
{
    char p[256];
    snprintf(p, sizeof p, "%s/%s", home, name);
    FILE *f = fopen(p, "w");
    fputs(text, f);
    fclose(f);
}

static bool begin(const char *name)
{
    scenario = name;
    if (only && strcmp(only, name) != 0)
        return false;
    char cmd[256];
    snprintf(cmd, sizeof cmd, "rm -rf %s; mkdir -p %s", home, home);
    if (system(cmd) != 0)
        exit(1);
    unlink(log_file);
    return true;
}

static void finish(void)
{
    quit_app();
    char *log = slurp(log_file);
    if (log && getenv("LOG_DIR")) {         /* judged later by tsan_filter.py */
        char p[512];
        snprintf(p, sizeof p, "%s/%s-%s.log", getenv("LOG_DIR"), mode, scenario);
        FILE *f = fopen(p, "a");
        if (f) {
            fputs(log, f);
            fclose(f);
        }
        free(log);
        return;
    }
    if (log && (strstr(log, "Sanitizer") || strstr(log, "runtime error") || strstr(log, "X error"))) {
        check_(false, __LINE__, "diagnostics from the program:\n%.6000s", log);
    }
    free(log);
}

/* Processes whose command line contains `needle`. */
static int processes(const char *needle)
{
    int n = 0;
    DIR *d = opendir("/proc");
    struct dirent *e;
    while ((e = readdir(d))) {
        char p[300], buf[1024];
        if (e->d_name[0] < '0' || e->d_name[0] > '9' || atoi(e->d_name) == getpid())
            continue;
        snprintf(p, sizeof p, "/proc/%s/cmdline", e->d_name);
        int fd = open(p, O_RDONLY);
        if (fd < 0)
            continue;
        ssize_t k = read(fd, buf, sizeof buf - 1);
        close(fd);
        for (ssize_t i = 0; i < k; i++)
            if (!buf[i])
                buf[i] = ' ';
        buf[k > 0 ? k : 0] = '\0';
        n += strstr(buf, needle) != NULL;
    }
    closedir(d);
    return n;
}

static bool gone(const char *needle, double seconds)
{
    for (double end = clock_s() + seconds * slow; clock_s() < end; nap(20))
        if (!processes(needle))
            return true;
    return false;
}

/* ---- scenarios -------------------------------------------------------- */

static void t_commands(void)
{
    if (!begin("commands")) return;
    launch();
    RUN("echo hello"); IS("hello");
    RUN("notacommand"); IS("myterminal: notacommand: command not found");
    RUN("echo $?"); IS("127");
    RUN("mkdir -p Downloads/mydir; cd Downloads/mydir; pwd; echo $?");
    char want[256];
    snprintf(want, sizeof want, "%s/Downloads/mydir\n0", home);
    IS(want);
    RUN("cd /nonexistent"); HAS("cd: /nonexistent: No such file or directory");
    RUN("echo $?"); IS("1");
    RUN("echo 'int main(void){return 3;}' > myprog.c; gcc -o myprog myprog.c; ./myprog; echo $?"); IS("3");
    RUN("sh -c 'kill -9 $$'"); HAS("Killed");
    RUN("sh -c 'kill -SEGV $$'; echo $?"); HAS("Segmentation fault"); HAS("139");
    RUN("type cd ls"); HAS("cd is a shell builtin"); HAS("ls is aliased to");
    RUN("printf 'no newline'"); IS("no newline");
    RUN("true; false; echo $?"); IS("1");
    RUN("echo $TERM; [ -t 0 ] && [ -t 1 ] && echo tty; sh -c '[ -t 0 ] && [ -t 2 ] && echo tty2'"); IS("xterm-256color\ntty\ntty2");
    RUN("echo to-tty > /dev/tty; sh -c 'echo child-tty > /dev/tty'"); IS("to-tty\nchild-tty");
    RUN("ls | cat; seq 3 | tail -1; x=$(tty); case $x in /dev/pts/*) echo pts;; esac"); HAS("myprog.c"); HAS("pts");
    finish();
}

static void t_multiline(void)
{
    if (!begin("multiline")) return;
    launch();
    /* the examples of the specification */
    RUN("mkdir mydir; cd mydir; touch a b c");
    mark();
    type("echo \"Files in $(basename $(pwd)): $(ls | \\\n");
    CHECK(wait_prompts(mark_prompts, 5));
    Info t;
    info(0, &t);
    char *last = strrchr(t.text, '\n');
    CHECK(last && strncmp(last, "\n>", 2) == 0);
    type("wc -l)\"\n");
    CHECK(wait_prompts(mark_prompts + 1, 5));
    collect();
    HAS("Files in mydir: 3");
    RUN("echo 'literal: $HOME' \"expanded: $HOME\"");
    HAS("literal: $HOME expanded: /tmp/");
    mark();
    type("if true; then\necho one\necho two\nfi\n");
    CHECK(wait_prompts(mark_prompts + 3, 5));
    collect();
    HAS("\none\ntwo");
    mark();
    type("echo 'a\nb'\n");
    CHECK(wait_prompts(mark_prompts + 1, 5));
    collect();
    HAS("a\nb");
    mark();
    type("cat <<EOF\nx $((1+2))\nEOF\n");
    CHECK(wait_prompts(mark_prompts + 2, 5));
    collect();
    HAS("x 3");
    /* one history entry, recalled and run again as a whole */
    mark();
    key("Up");
    key("Up");
    type("\n");
    CHECK(wait_prompts(mark_prompts, 5));
    collect();
    HAS("a\nb");
    /* Ctrl+C abandons an unfinished command */
    mark();
    type("echo \"never\n");
    CHECK(wait_prompts(mark_prompts, 5));
    key("ctrl+c");
    CHECK(wait_prompts(mark_prompts + 1, 5));
    RUN("echo clean"); IS("clean");
    RUN("echo a | | b"); HAS("syntax error near unexpected token `|'");
    finish();
    begin("multiline");
    write_file(".myterminalrc", "set quoted_newline keep\n");
    launch();
    mark();
    type("echo \"Isn't process creation exciting?\\\nFork, exec, repeat!\"\n");
    CHECK(wait_prompts(mark_prompts + 1, 5));
    collect();
    HAS("Isn't process creation exciting?\nFork, exec, repeat!");
    finish();
}

static void t_pipes(void)
{
    if (!begin("pipes")) return;
    launch();
    RUN("touch 1.txt 2.txt; ls *.txt | wc -l"); IS("2");
    RUN("printf 'c\\nb\\na\\n' > abc.c; cat abc.c | sort | head -5"); IS("a\nb\nc");
    RUN("ls *.txt | xargs rm; ls"); IS("abc.c");
    RUN("sort < abc.c > sorted; cat < sorted"); IS("a\nb\nc");
    RUN("sort < missing; echo $?"); HAS("myterminal: missing: No such file or directory"); HAS("1");
    RUN("sort < abc.c > s1 & sort < abc.c > s2 & wait; cmp s1 s2 && echo same"); HAS("same");
    RUN("echo hi | cat | cat | cat | cat | cat | cat | cat | cat"); IS("hi");
    RUN("{ echo out; echo err >&2; } 2>/dev/null"); IS("out");
    RUN("echo x > /nodir/f"); HAS("/nodir/f: No such file or directory");
    RUN("yes | head -2; seq 5 | while read i; do echo -n $i; done; echo"); IS("y\ny\n12345");
    RUN("for i in a b; do echo $i; done | tr a-z A-Z"); IS("A\nB");
    finish();
}

static void t_isolation(void)
{
    if (!begin("isolation")) return;
    launch();
    RUN("mkdir d1 d2; cd d1; X=one; umask 077");
    key("ctrl+shift+t");
    CHECK(wait_state("prompt", 5) && tab_count() == 2);
    RUN("cd ../d2; pwd; echo \"[$X]\"; umask"); HAS("/d2\n[]\n0022");
    RUN("exec 2>errs; nosuch; exec 2>/dev/tty; cat errs"); HAS("nosuch: command not found");
    /* the history is shared at once */
    type("echo from-two\n");
    key("alt+1");
    nap(100 * slow);
    RUN("pwd; echo $X; umask"); HAS("/d1\none\n0077");
    RUN("nosuch"); HAS("nosuch: command not found");
    key("alt+2");
    RUN("echo from-two-again");
    key("alt+1");
    nap(100 * slow);
    key("Up");
    EDIT("echo from-two-again");
    key("ctrl+u");
    /* Ctrl+C in one tab leaves the jobs of the other alone */
    type("sleep 4321\n");
    CHECK(wait_state("running", 5));
    key("alt+2");
    type("sleep 4322\n");
    CHECK(wait_state("running", 5));
    nap(200 * slow);
    CHECK(processes("sleep 4321") == 1 && processes("sleep 4322") == 1);
    key("ctrl+c");
    CHECK(wait_state("prompt", 5));
    CHECK(processes("sleep 4321") == 1 && gone("sleep 4322", 3));
    RUN("jobs"); IS("");
    key("alt+1");
    key("ctrl+c");
    CHECK(wait_state("prompt", 5) && gone("sleep 4321", 3));
    /* a tab keeps running while another one is shown */
    type("for i in 1 2 3; do sleep 0.2; echo tick$i; done\n");
    key("alt+2");
    nap(1200 * slow);
    key("alt+1");
    CHECK(wait_text("tick3", 5));
    finish();
}

static void t_jobs(void)
{
    if (!begin("jobs")) return;
    launch();
    mark();
    type("sleep 100\n");
    CHECK(wait_state("running", 5));
    nap(150 * slow);
    key("ctrl+z");
    CHECK(wait_prompts(mark_prompts, 5));
    collect();
    IS("^Z\n[1]+ Stopped sleep 100");               /* as in the specification */
    RUN("echo $?"); IS("148");
    RUN("bg %1"); IS("[1]+ sleep 100 &");
    RUN("jobs"); IS("[1]+ Running sleep 100 &");
    mark();
    type("fg %1\n");
    CHECK(wait_state("running", 5));
    nap(100 * slow);
    key("ctrl+c");
    CHECK(wait_prompts(mark_prompts, 5));
    collect();
    IS("sleep 100\n^C");
    RUN("echo $?; jobs"); IS("130");
    RUN("sleep 201 & sleep 202 | cat & jobs"); HAS("Running sleep 201 &"); HAS("Running sleep 202 | cat &");
    RUN("kill %1; kill %2; sleep 0.3; jobs"); HAS("Terminated sleep 201");
    RUN("jobs"); IS("");
    CHECK(gone("sleep 201", 3) && gone("sleep 202", 3));
    /* a pipeline stops, continues and dies as one */
    mark();
    type("sleep 301 | sleep 302\n");
    CHECK(wait_state("running", 5));
    nap(150 * slow);
    key("ctrl+z");
    CHECK(wait_prompts(mark_prompts, 5));
    mark();
    type("fg\n");
    CHECK(wait_state("running", 5));
    nap(150 * slow);
    key("ctrl+c");
    CHECK(wait_prompts(mark_prompts, 5));
    CHECK(gone("sleep 301", 3) && gone("sleep 302", 3));
    /* a job reading the terminal in the background is stopped */
    RUN("cat &"); nap(300 * slow);
    RUN("jobs"); HAS("Stopped cat");
    type("fg\n");
    CHECK(wait_state("running", 5));
    nap(100 * slow);
    mark();
    type("typed\n");
    nap(100 * slow);
    key("ctrl+d");
    CHECK(wait_prompts(mark_prompts, 5));
    collect(); HAS("typed");
    /* Ctrl+C in loops, scripts and lists */
    mark();
    type("while true; do sleep 0.01; done; echo not-reached\n");
    nap(300 * slow);
    key("ctrl+c");
    CHECK(wait_prompts(mark_prompts, 5));
    collect(); HASNT("not-reached");
    mark();
    type("while :; do :; done\n");                  /* no child at all */
    nap(200 * slow);
    key("ctrl+c");
    CHECK(wait_prompts(mark_prompts, 5));
    RUN("sh -c 'trap \"echo trapped; exit 5\" INT; sleep 5 & wait' & sleep 0.2; kill -INT %1; wait %1; echo st=$?"); HAS("trapped"); HAS("st=5");
    RUN("(sleep 0.1; echo late) & wait; echo end"); HAS("late\n"); HAS("end");
    /* background output does not disturb the line being typed */
    RUN("(sleep 0.6; echo surprise) &");
    type("echo part");
    CHECK(wait_text("surprise", 5));
    nap(200 * slow);
    EDIT("echo part");
    type("ial\n");
    CHECK(wait_text("\npartial", 5));
    mark();
    type("x=$(sleep 333); echo not-reached\n");
    nap(300 * slow);
    key("ctrl+c");
    CHECK(wait_prompts(mark_prompts, 5));
    collect(); HASNT("not-reached"); CHECK(gone("sleep 333", 3));
    /* a builtin waiting for a FIFO can be interrupted, and works */
    RUN("mkfifo ff");
    static const char *const fifo[] = {"echo hi > ff", "read x < ff", "x=$(< ff)", "while read x; do :; done < ff"};
    for (int i = 0; i < 4; i++) {
        mark();
        type(fifo[i]); type("\n");
        nap(200 * slow);
        check_(wait_state("running", 1), __LINE__, "%s did not wait", fifo[i]);
        key("ctrl+c");
        CHECK(wait_prompts(mark_prompts, 5));
    }
    RUN("cat ff & echo through-fifo > ff; wait"); HAS("through-fifo");
    RUN("(sleep 0.2; echo late-writer > ff) & read x < ff; echo \"[$x]\""); HAS("[late-writer]");
    RUN("seq 30000 > nums; (sleep 0.3; wc -l < ff) & for i in 1 2 3; do cat nums; done > ff; wait"); HAS("90000");
    /* closing with stopped jobs asks first */
    mark();
    type("sleep 400\n");
    CHECK(wait_state("running", 5));
    nap(150 * slow);
    key("ctrl+z");
    CHECK(wait_prompts(mark_prompts, 5));
    RUN("exit"); HAS("There are stopped jobs");
    type("exit\n");
    CHECK(reap(5) == 0);
    CHECK(gone("sleep 400", 3));
    finish();
}

static void t_multiwatch(void)
{
    if (!begin("multiwatch")) return;
    launch();
    RUN("touch f1 f2 f3");
    static const char rule[] = "----------------------------------------------------\n";
    mark();
    type("multiWatch [\"echo $((40+2))\", \"ls | wc -l\", 'sleep 0.2; echo \"q u\"']\n");
    CHECK(wait_text("\"ls | wc -l\", ", 5));
    CHECK(wait_text("q u\n----", 5));
    nap(2300 * slow);
    key("ctrl+c");
    CHECK(wait_prompts(mark_prompts, 5));
    collect();
    char want[512];
    char *p = strstr(out, "\"ls | wc -l\", ");
    long stamp = p ? atol(p + 14) : 0;
    CHECK(labs(stamp - time(NULL)) < 60);
    snprintf(want, sizeof want, "\"ls | wc -l\", %ld:\n%s3\n%s", stamp, rule, rule);
    HAS(want);
    int rounds = 0;
    for (p = out; (p = strstr(p, "\"ls | wc -l\", ")); p++)
        rounds++;
    CHECK(slow > 1 ? rounds >= 2 : rounds == 2);    /* repeated after 2 s */
    HAS("\"echo 42\", ");
    HAS("^C");
    /* in parallel: two commands of 1 s finish together */
    mark();
    double t0 = clock_s();
    type("multiWatch [\"sleep 1; echo first\", \"sleep 1; echo second\", \"sleep 777\"]\n");
    CHECK(wait_text("first\n", 5) && wait_text("second\n", 5));
    CHECK(clock_s() - t0 < 1.8 * slow);
    CHECK(processes("sleep 777") == 1);
    key("ctrl+c");
    CHECK(wait_prompts(mark_prompts, 5));
    CHECK(gone("sleep 777", 3));                    /* every child is terminated */
    /* output appears while the command is still running */
    mark();
    type("multiWatch -n 0.5 [\"echo early; sleep 888\", \"trap '' TERM; sleep 889\"]\n");
    CHECK(wait_text("early\n----", 3));
    key("ctrl+c");
    CHECK(wait_prompts(mark_prompts, 5));
    CHECK(gone("sleep 888", 3) && gone("sleep 889", 3));
    RUN("multiWatch [\"ls\" \"pwd\"]"); HAS("usage: multiWatch");
    RUN("multiWatch [\"ls |\"]"); HAS("syntax error");
    RUN("multiWatch"); HAS("usage: multiWatch");
    RUN("echo alive"); IS("alive");
    finish();
}

static void t_hotkeys(void)
{
    if (!begin("hotkeys")) return;
    launch();
    type("bcd");
    key("ctrl+a"); type("a");
    key("ctrl+e"); type("e");
    EDIT("abcde");
    key("Left"); key("Left"); type("X"); key("Right"); type("Y");
    EDIT("abcXdYe");
    key("ctrl+k"); EDIT("abcXdY");
    key("Left"); key("ctrl+u"); EDIT("Y");
    key("ctrl+y"); EDIT("abcXdY");
    key("End"); type(" word two"); key("ctrl+w"); EDIT("abcXdY word");
    key("ctrl+Left"); type("+"); EDIT("abcXdY +word");
    key("Home"); key("Delete"); key("End"); key("BackSpace"); key("BackSpace"); EDIT("bcXdY +wor");
    key("ctrl+c");
    nap(100 * slow);
    RUN("echo one"); RUN("echo two");
    type("draft");
    key("Up"); EDIT("echo two");
    key("Up"); EDIT("echo one");
    key("Down"); key("Down"); EDIT("draft");
    key("ctrl+l");
    EDIT("draft");
    Info t;
    info(0, &t);
    CHECK(t.cy == 0);
    key("ctrl+u");
    /* a line longer than the window, edited in the middle */
    for (int i = 0; i < 25; i++)
        type("0123456789");
    key("Home");
    info(0, &t);
    CHECK(t.cy == 0);
    for (int i = 0; i < 150; i++)
        key("Right");
    type("|");
    const char *e = editing();
    CHECK(strlen(e) == 251 && e[150] == '|');
    info(0, &t);
    CHECK(t.cy == 1);
    key("ctrl+u"); key("ctrl+k");
    EDIT("");
    type("caf\u00e9 \u00fc"); key("BackSpace"); key("BackSpace"); key("BackSpace"); type("e"); EDIT("cafe");
    key("ctrl+u");
    /* Ctrl+D: delete under the cursor, end of file for a program, close a tab */
    type("ab"); key("Home"); key("ctrl+d"); EDIT("b"); key("ctrl+u"); key("ctrl+k");
    mark();
    type("cat\n");
    CHECK(wait_state("running", 5));
    nap(100 * slow);
    type("line\n");
    key("ctrl+d");
    CHECK(wait_prompts(mark_prompts, 5));
    key("ctrl+shift+t");
    CHECK(wait_state("prompt", 5) && tab_count() == 2);
    key("ctrl+d");
    for (int i = 0; i < 100 && tab_count() != 1; i++)
        nap(20);
    CHECK(tab_count() == 1);
    key("ctrl+d");
    CHECK(reap(5) == 0);
    finish();
}

static void t_rebinding(void)
{
    if (!begin("rebinding")) return;
    write_file(".myterminalrc", "bind line-start ctrl+g\nbind yank ctrl+e\nbind copy nonsense\nset prompt \"custom> \"\n");
    launch();
    CHECK(wait_text("invalid key `nonsense' for copy", 5));
    CHECK(wait_text("ctrl+e for yank conflicts with line-end; using the default ctrl+y", 5));
    type("bc"); key("ctrl+g"); type("a"); EDIT("abc");
    key("ctrl+a"); type("x"); EDIT("axbc");         /* the old key does nothing now */
    key("ctrl+e"); type("d"); EDIT("axbcd");        /* fell back to its default */
    key("ctrl+u");
    RUN("hotkeys set kill-to-start ctrl+j"); RUN("hotkeys | grep kill-to-start"); HAS("ctrl+j");
    type("gone"); key("ctrl+j"); EDIT("");
    RUN("hotkeys set yank ctrl+k"); HAS("already used for kill-to-end");
    RUN("hotkeys set yank q"); HAS("needs ctrl or alt");
    RUN("hotkeys set interrupt ctrl+x");
    mark();
    type("sleep 55\n");
    CHECK(wait_state("running", 5));
    nap(200 * slow);
    key("ctrl+c");                                  /* no longer special */
    nap(200 * slow);
    CHECK(wait_state("running", 1));
    key("ctrl+x");
    CHECK(wait_prompts(mark_prompts, 5));
    quit_app();
    launch();                                       /* still there after a restart */
    type("gone"); key("ctrl+j"); EDIT("");
    type("bc"); key("ctrl+g"); type("a"); EDIT("abc");
    finish();
}

static void t_history(void)
{
    if (!begin("history")) return;
    write_file(".myterminal_history", "gcc -o myprog myprog.c\n./myprog < in.txt\nls\n");
    launch();
    key("ctrl+r");
    CHECK(wait_text("Enter search term:", 5));
    mark();
    type("myprog\n");
    CHECK(wait_prompts(mark_prompts, 5));
    collect(); IS("./myprog < in.txt\ngcc -o myprog myprog.c");
    key("ctrl+r"); mark(); type("xyz\n");
    CHECK(wait_prompts(mark_prompts, 5));
    collect(); IS("No match for search term in history");
    key("ctrl+r"); mark(); type("ls\n");
    CHECK(wait_prompts(mark_prompts, 5));
    collect(); IS("ls");
    type("kept"); key("ctrl+r"); type("zz"); key("Escape"); EDIT("kept"); key("ctrl+u");
    RUN("history"); HAS("    1  gcc -o myprog myprog.c\n    2  ./myprog < in.txt\n    3  ls\n    4  history");
    quit_app();
    launch();
    RUN("history 2"); HAS("    4  history\n    5  history 2");
    quit_app();
    /* only the last 1,000 are shown, the last 10,000 are kept */
    char path[256];
    snprintf(path, sizeof path, "%s/.myterminal_history", home);
    FILE *f = fopen(path, "w");
    for (int i = 0; i < 10500; i++)
        fprintf(f, "echo old%d\n", i);
    fclose(f);
    launch();
    RUN("history | wc -l; history | head -1; history 99999 | wc -l"); HAS("1000\n"); HAS("echo old9501\n"); HAS("10000");
    finish();
    char *s = slurp(path);
    int lines = 0;
    for (char *p = s; p && *p; p++)
        lines += *p == '\n';
    CHECK(lines <= 10000 + 1000 && lines >= 10000);
    free(s);
}

static void t_completion(void)
{
    if (!begin("completion")) return;
    launch();
    RUN("touch abc.txt abcd.txt def.txt 'two words'; mkdir dir; touch dir/inside");
    type("./myprog de"); key("Tab");
    EDIT("./myprog def.txt");
    type("abc"); key("Tab");
    CHECK(wait_text("1. abc.txt  2. abcd.txt", 5));
    type("1");
    EDIT("./myprog def.txt abc.txt");
    Info t;
    info(0, &t);
    CHECK(!strstr(t.text, "1. abc.txt"));           /* the list is removed */
    key("ctrl+u");
    type("a"); key("Tab");                          /* extends to the common prefix */
    type("d"); EDIT("abcd"); key("Tab"); EDIT("abcd.txt"); key("ctrl+u");
    type("cat zzz"); key("Tab"); EDIT("cat zzz"); key("ctrl+u");
    type("cat two"); key("Tab"); EDIT("cat two\\ words"); key("ctrl+u");
    type("cat dir/i"); key("Tab"); EDIT("cat dir/inside"); key("ctrl+u");
    type("cat def -n"); key("Left"); key("Left"); key("Left"); key("Tab");
    EDIT("cat def.txt -n"); key("ctrl+e"); key("ctrl+u");
    RUN("cd dir");
    type("cat i"); key("Tab"); EDIT("cat inside"); key("ctrl+u");
    RUN("for i in 1 2 3 4 5 6 7 8 9 10 11 12; do touch n$i; done");
    type("ls n"); key("Tab");
    CHECK(wait_text("12. ", 5));
    type("1"); type("2");                           /* numbers of two digits */
    CHECK(strncmp(editing(), "ls n", 4) == 0 && !strstr(editing(), "12."));
    finish();
}

static void t_scripts(void)
{
    if (!begin("scripts")) return;
    write_file("check.sh", "#!/bin/bash\nif [ -f \"$1\" ]; then\necho \"File exists, compiling...\"\ngcc \"$1\" -o myprog\nelse\necho \"Source file missing!\"\nfi\n");
    write_file("myprog.c", "int main(void){return 0;}\n");
    write_file("bad.sh", "echo must-not-run\nif true; then\necho x\n");
    write_file("vars.sh", "SRC=set-by-source\ncd /tmp\necho \"$# $1 $0\"\nexit_code=$?\n");
    write_file("code.sh", "#!/bin/sh\nread -p 'who? ' w\necho \"hi $w\"\nexit 7\n");
    launch();
    RUN("chmod +x *.sh; ./check.sh myprog.c; echo $?"); IS("File exists, compiling...\n0");
    RUN("bash check.sh nothere.c"); IS("Source file missing!");
    RUN("./bad.sh; echo $?"); HAS("syntax error: unexpected end of file"); HASNT("must-not-run"); HAS("2");
    mark();
    type("./code.sh\n");
    CHECK(wait_text("who?", 5));
    type("Ada\n");
    CHECK(wait_prompts(mark_prompts, 5));
    collect(); HAS("hi Ada");
    RUN("echo $?"); IS("7");
    RUN("source vars.sh arg; echo $SRC; pwd"); IS("1 arg myterminal\nset-by-source\n/tmp");
    RUN("cd; ./vars.sh a b; pwd"); HAS("2 a ./vars.sh\n/tmp/mt-gui");
    mark();
    type("echo 'sleep 666; echo after' > s.sh; bash s.sh\n");
    nap(400 * slow);
    key("ctrl+z");
    CHECK(wait_prompts(mark_prompts, 5));
    mark();
    type("fg\n");
    nap(200 * slow);
    key("ctrl+c");                                  /* ends the script, not just sleep */
    CHECK(wait_prompts(mark_prompts, 5));
    collect(); HASNT("after");
    CHECK(gone("sleep 666", 3));
    finish();
}

static char *get_selection(const char *name, int ms)
{
    Atom sel = XInternAtom(dpy, name, False), utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    Atom prop = XInternAtom(dpy, "TESTSEL", False);
    XEvent ev;
    while (XCheckTypedEvent(dpy, SelectionNotify, &ev)) { }
    XConvertSelection(dpy, sel, utf8, prop, mine, CurrentTime);
    for (int i = 0; i < ms; i += 5) {
        if (XCheckTypedWindowEvent(dpy, mine, SelectionNotify, &ev)) {
            Atom type_;
            int fmt;
            unsigned long n, left;
            unsigned char *d = NULL;
            if (ev.xselection.property == None)
                return NULL;
            XGetWindowProperty(dpy, mine, prop, 0, 1 << 20, True, AnyPropertyType, &type_, &fmt, &n, &left, &d);
            char *s = strndup((char *)d, n);
            XFree(d);
            return s;
        }
        nap(5);
    }
    return NULL;
}

/* Own CLIPBOARD and answer one paste request, in pieces when it is large. */
static void serve_selection(const char *text, bool incremental)
{
    Atom clip = XInternAtom(dpy, "CLIPBOARD", False), incr = XInternAtom(dpy, "INCR", False);
    Atom utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    XSetSelectionOwner(dpy, clip, mine, CurrentTime);
    XSync(dpy, False);
    key("ctrl+shift+v");
    XEvent ev;
    for (int i = 0; i < 400; i++, nap(5)) {
        if (!XCheckTypedWindowEvent(dpy, mine, SelectionRequest, &ev))
            continue;
        XSelectionRequestEvent *r = &ev.xselectionrequest;
        XSelectionEvent re = {.type = SelectionNotify, .display = dpy, .requestor = r->requestor, .selection = r->selection,
                              .target = r->target, .property = r->property, .time = r->time};
        size_t n = strlen(text);
        if (incremental) {
            long total = (long)n;
            XEvent old;             /* window IDs are reused between runs */
            XSync(dpy, False);
            while (XCheckTypedEvent(dpy, PropertyNotify, &old)) { }
            XSelectInput(dpy, r->requestor, PropertyChangeMask);
            XChangeProperty(dpy, r->requestor, r->property, incr, 32, PropModeReplace, (unsigned char *)&total, 1);
        } else {
            XChangeProperty(dpy, r->requestor, r->property, utf8, 8, PropModeReplace, (const unsigned char *)text, (int)n);
        }
        XSendEvent(dpy, r->requestor, False, 0, (XEvent *)&re);
        XFlush(dpy);
        size_t off = 0;
        for (int k = 0; incremental && k < 2000; k++, nap(2)) {
            XEvent pe;
            if (!XCheckTypedWindowEvent(dpy, r->requestor, PropertyNotify, &pe) || pe.xproperty.state != PropertyDelete ||
                pe.xproperty.atom != r->property)
                continue;
            size_t piece = n - off > 4000 ? 4000 : n - off;
            XChangeProperty(dpy, r->requestor, r->property, utf8, 8, PropModeReplace, (const unsigned char *)text + off, (int)piece);
            XFlush(dpy);
            off += piece;
            if (!piece)
                break;
        }
        if (incremental)
            XSelectInput(dpy, r->requestor, 0);
        return;
    }
    CHECK(!"the paste request never came");
}

/* Pixel position of a cell, from the window size and the grid size. */
static void cell_px(int col, int row, int *x, int *y)
{
    Info t;
    XWindowAttributes a;
    info(0, &t);
    XGetWindowAttributes(dpy, win, &a);
    int cw = (a.width - 12) / t.cols, ch = (a.height - 12) / (t.rows + 1);
    while (a.height - 12 - (ch + 14) < ch * t.rows)
        ch--;
    *x = 6 + col * cw + 1;
    *y = ch + 14 + 6 + row * ch + ch / 2;
}

static void t_clipboard(void)
{
    if (!begin("clipboard")) return;
    launch();
    key("ctrl+l");
    RUN("echo 'alpha beta gamma'; echo second line");
    int x1, y1, x2, y2;
    cell_px(6, 1, &x1, &y1);
    cell_px(6, 2, &x2, &y2);
    button(ButtonPress, 1, x1, y1, 0);
    motion(x1 + 20, y1);
    motion(x2, y2);
    button(ButtonRelease, 1, x2, y2, Button1Mask);
    nap(100 * slow);
    char *s = get_selection("PRIMARY", 3000);
    check_(s && strcmp(s, "beta gamma\nsecond") == 0, __LINE__, "PRIMARY is <<%s>>", s ? s : "(none)");
    free(s);
    key("ctrl+shift+c");
    nap(100 * slow);
    s = get_selection("CLIPBOARD", 3000);
    check_(s && strcmp(s, "beta gamma\nsecond") == 0, __LINE__, "CLIPBOARD is <<%s>>", s ? s : "(none)");
    free(s);
    cell_px(7, 1, &x1, &y1);                        /* double click: a word */
    nap(400);
    button(ButtonPress, 1, x1, y1, 0); button(ButtonRelease, 1, x1, y1, Button1Mask);
    button(ButtonPress, 1, x1, y1, 0); button(ButtonRelease, 1, x1, y1, Button1Mask);
    nap(100 * slow);
    s = get_selection("PRIMARY", 3000);
    check_(s && strcmp(s, "beta") == 0, __LINE__, "PRIMARY is <<%s>>", s ? s : "(none)");
    free(s);
    /* pasting several lines edits them; nothing runs until Enter */
    mark();
    serve_selection("echo p1\necho p2 \u00e9\n", false);
    CHECK(wait_text("echo p2 \u00e9", 5));
    Info t;
    info(0, &t);
    CHECK(strcmp(t.state, "prompt") == 0 && t.prompts == mark_prompts);
    type("\n");
    CHECK(wait_prompts(mark_prompts, 5));
    collect(); HAS("p1\np2 \u00e9");
    /* a large incremental paste into a running program */
    char *big = malloc(100001);
    for (int i = 0; i < 100000; i++)
        big[i] = i % 100 == 99 ? '\n' : (char)('a' + i % 26);
    big[100000] = '\0';
    mark();
    type("cat > big\n");
    CHECK(wait_state("running", 5));
    nap(150 * slow);
    serve_selection(big, true);
    nap(1500 * slow);
    key("ctrl+d");
    CHECK(wait_prompts(mark_prompts, 10));
    free(big);
    RUN("wc -c < big"); IS("100000");
    finish();
}

static void t_fullscreen(void)
{
    if (!begin("fullscreen")) return;
    launch();
    if (access("/usr/bin/vim", X_OK) == 0) {
        RUN("printf 'one\\ntwo\\n' > v.txt; echo before-vim");
        mark();
        type("vim -u NONE v.txt\n");
        CHECK(wait_text("~\n~", 8));
        Info t;
        info(0, &t);
        CHECK(t.alt == 1);
        type("dwiHELLO ");
        key("Escape");
        key("ctrl+z");                              /* raw mode: vim itself suspends */
        CHECK(wait_prompts(mark_prompts, 5));
        CHECK(wait_text("before-vim", 5));          /* the main screen is back */
        CHECK(wait_text("[1]+ Stopped vim", 5));
        mark();
        type("fg\n");
        CHECK(wait_text("HELLO", 5));
        type(":wq\n");
        CHECK(wait_prompts(mark_prompts, 5));
        RUN("cat v.txt"); IS("HELLO\ntwo");
    }
    if (access("/usr/bin/less", X_OK) == 0) {
        mark();
        type("seq 1000 | less\n");
        CHECK(wait_text("\n29\n:", 5));
        type("G");
        CHECK(wait_text("1000\n(END)", 5));
        type("q");
        CHECK(wait_prompts(mark_prompts, 5));
    }
    if (access("/usr/bin/top", X_OK) == 0) {
        mark();
        type("top\n");
        CHECK(wait_text("load average", 8));
        type("q");
        CHECK(wait_prompts(mark_prompts, 5));
    }
    if (access("/usr/bin/python3", X_OK) == 0) {
        mark();
        type("python3 -q\n");
        CHECK(wait_text(">>>", 10));
        type("1+41\n");
        CHECK(wait_text("\n42", 5));
        key("ctrl+d");
        CHECK(wait_prompts(mark_prompts, 5));
    }
    mark();
    type("bash --norc\n");                          /* a job-control shell inside */
    CHECK(wait_text("bash-", 5));
    type("sleep 50\n");
    nap(300 * slow);
    key("ctrl+c");
    nap(200 * slow);
    type("echo inner=$?\n");
    CHECK(wait_text("\ninner=130", 5));
    type("exit\n");
    CHECK(wait_prompts(mark_prompts, 5));
    /* resizing reaches programs and re-wraps text */
    RUN("stty size"); IS("30 100");
    mark();
    type("sh -c 'trap \"stty size; exit\" WINCH; while :; do sleep 0.1; done'\n");
    nap(300 * slow);
    XWindowAttributes a;
    XGetWindowAttributes(dpy, win, &a);
    XResizeWindow(dpy, win, (unsigned)(12 + (a.width - 12) / 100 * 60), (unsigned)a.height);
    XFlush(dpy);
    CHECK(wait_prompts(mark_prompts, 5));
    CHECK(wait_text("\n30 60", 5));
    RUN("stty size; echo $COLUMNS"); IS("30 60\n60");
    /* a program that dies badly must not leave the terminal broken */
    RUN("printf '\\033[?1049h\\033[?25l\\033[31mjunk\\033(0'"); RUN("echo fine"); IS("fine");
    Info t;
    info(0, &t);
    CHECK(t.alt == 0);
    finish();
}

static void t_stress(void)
{
    if (!begin("stress")) return;
    launch();
    /* a flood of output stays interruptible */
    mark();
    type("yes\n");
    nap(700);
    double t0 = clock_s();
    key("ctrl+c");
    CHECK(wait_prompts(mark_prompts, 10));
    check_(clock_s() - t0 < 1.5 * slow, __LINE__, "Ctrl+C took %.2f s", clock_s() - t0);
    RUN("seq 1 100000 | tail -2; seq 1 60000"); HAS("59999\n60000");
    RUN("dd if=/dev/zero bs=1M count=20 2>/dev/null | tr '\\0' x | wc -c"); IS("20971520");
    /* descriptors do not leak */
    RUN("ls /proc/self/fd | wc -l");
    char first[64] = "";
    if (strlen(out) < sizeof first)
        strcpy(first, out);
    RUN("for i in {1..150}; do x=$(echo $i | cat); ls > /dev/null; done; echo $x"); IS("150");
    RUN("ls /proc/self/fd | wc -l");
    CHECK(strcmp(first, out) == 0);
    int fds = 0;
    char p[320];
    snprintf(p, sizeof p, "/proc/%d/fd", app);
    DIR *d = opendir(p);
    while (d && readdir(d))
        fds++;
    if (d)
        closedir(d);
    CHECK(fds > 0 && fds < 30);
    /* nothing to do: nothing is done */
    nap(300);
    long ticks[2] = {0, 0};
    for (int i = 0; i < 2; i++) {
        snprintf(p, sizeof p, "/proc/%d/stat", app);
        char *s = slurp(p), *q = s ? strrchr(s, ')') : NULL;
        long ut = 0, st = 0;
        if (q)
            sscanf(q + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld", &ut, &st);
        ticks[i] = ut + st;
        free(s);
        if (!i)
            nap(1500);
    }
    check_(ticks[1] - ticks[0] <= 1, __LINE__, "%ld CPU ticks used while idle", ticks[1] - ticks[0]);
    /* many tabs at once */
    for (int i = 0; i < 15; i++)
        key("ctrl+shift+t");
    for (int i = 0; i < 300 && tab_count() < 16; i++)
        nap(20);
    CHECK(tab_count() == 16 && wait_state("prompt", 10));
    for (int i = 0; i < 16; i++) {
        type("for i in {1..30}; do echo $i >> all; ls > /dev/null; done; echo fin >> done\n");
        key("ctrl+Page_Down");
    }
    for (int i = 0; i < 600; i++) {
        struct stat st;
        snprintf(p, sizeof p, "%s/done", home);
        if (stat(p, &st) == 0 && st.st_size == 16 * 4)
            break;
        nap(50);
    }
    CHECK(wait_state("prompt", 20));
    RUN("wc -l < all; wc -l < done"); IS("480\n16");
    for (int i = 0; i < 14; i++)
        key("ctrl+shift+w");
    for (int i = 0; i < 300 && tab_count() != 2; i++)
        nap(20);
    CHECK(tab_count() == 2);
    RUN("echo still here"); IS("still here");
    finish();
}

static void t_tabs(void)
{
    if (!begin("tabs")) return;
    launch();
    XWindowAttributes a;
    XGetWindowAttributes(dpy, win, &a);
    click(230 + 15, 15);                            /* the + button */
    CHECK(wait_state("prompt", 5) && tab_count() == 2);
    RUN("cd /tmp");
    Info t;
    CHECK(info(0, &t) && t.number == 2 && strcmp(t.label, "2: /tmp") == 0);
    click(30, 15);                                  /* a tab */
    CHECK(info(0, &t) && t.number == 1);
    key("ctrl+Page_Down");
    CHECK(info(0, &t) && t.number == 2);
    /* closing a tab ends its jobs, the others go on */
    type("sleep 501 & sleep 502\n");
    nap(400 * slow);
    CHECK(processes("sleep 501") == 1 && processes("sleep 502") == 1);
    click(2 * 230 - 15, 15);                        /* its x */
    for (int i = 0; i < 100 && tab_count() != 1; i++)
        nap(20);
    CHECK(tab_count() == 1 && gone("sleep 501", 3) && gone("sleep 502", 3));
    RUN("echo survivor"); IS("survivor");
    if (strcmp(mode, "process") == 0) {
        key("ctrl+shift+t");
        CHECK(wait_state("prompt", 5));
        RUN("sleep 503 &");
        CHECK(info(0, &t) && t.pid > 0 && t.pid != app);
        kill(t.pid, SIGKILL);                       /* a crash */
        CHECK(wait_text("this tab was killed by signal 9", 5));
        CHECK(gone("sleep 503", 3));
        key("alt+1");
        RUN("echo unaffected"); IS("unaffected");
        key("alt+2");
        type("\n");
        for (int i = 0; i < 100 && tab_count() != 1; i++)
            nap(20);
        CHECK(tab_count() == 1);
    }
    /* a tab that is stuck on something cannot freeze the window */
    key("ctrl+shift+t");
    CHECK(wait_state("prompt", 5));
    type("mkfifo stuck; exec 3<>stuck; while :; do printf '%4000s' x; done >&3\n");
    nap(400 * slow);
    double t0 = clock_s();
    key("ctrl+shift+w");
    for (int i = 0; i < 100 && tab_count() != 1; i++)
        nap(20);
    CHECK(tab_count() == 1 && clock_s() - t0 < 2 * slow);
    /* escape codes in a directory name stay harmless */
    RUN("mkdir $'evil\\e]0;pwned\\a\\e[31mdir' && cd evil*; pwd | wc -l"); IS("1");
    CHECK(info(0, &t) && strstr(t.text, "evil?]0;pwned??[31mdir"));
    RUN("cd ..");
    /* resizing at the prompt keeps the unfinished command and draws it once */
    type("echo 1234567890 1234567890 1234567890 1234567890 unfinished");
    for (int w = 400; w <= 1000; w += 200) {
        XResizeWindow(dpy, win, (unsigned)w, 500);
        XSync(dpy, False);
        nap(150 * slow);
    }
    info(0, &t);
    int copies = 0;
    for (char *p = t.text; (p = strstr(p, "unfinished")); p++)
        copies++;
    CHECK(copies == 1);
    mark();
    type("\n");
    CHECK(wait_prompts(mark_prompts, 5));
    CHECK(wait_text("\n1234567890 1234567890 1234567890 1234567890 unfinished", 3));
    /* very long output of one builtin */
    RUN("x=$(head -c 20000000 /dev/zero | tr '\\0' y); echo ${#x}"); IS("20000000");
    RUN("echo $x | wc -c; echo \"$x\" > /dev/null; echo $x | tail -c 5"); IS("20000001\nyyyy");
    mark();
    type("echo $x; clear; echo done-long\n");
    CHECK(wait_prompts(mark_prompts, 20) && wait_text("done-long", 5));
    /* keys typed while a command runs are not lost */
    mark();
    type("sleep 0.5\necho typed-ahead\n");
    CHECK(wait_prompts(mark_prompts + 1, 5));
    CHECK(wait_text("\ntyped-ahead", 3));
    /* fast typing across many prompts: every key arrives, in order */
    for (int round = 0; round < 6; round++) {
        mark();
        type("rm -f typed\n");
        for (int i = 0; i < 25; i++)
            type("echo a b c d e f g h >> typed\n");
        CHECK(wait_prompts(mark_prompts + 25, 20));
        RUN("sort typed | uniq -c | tr -s ' '; tail -n +1 typed | wc -l"); IS(" 25 a b c d e f g h\n25");
    }
    /* scrolling back and forth */
    RUN("seq 200");
    key("shift+Page_Up");
    button(ButtonPress, 4, 100, 200, 0);
    button(ButtonPress, 5, 100, 200, 0);
    RUN("echo bottom"); IS("bottom");
    finish();
}

static void t_read(void)
{
    if (!begin("read")) return;
    launch();
    mark();
    type("read -p 'name? ' first rest; echo \"<$first|$rest>\"\n");
    CHECK(wait_text("name? ", 5));
    nap(100 * slow);
    type("Ada  of Lovelace\n");
    CHECK(wait_prompts(mark_prompts, 5));
    collect(); HAS("<Ada|of Lovelace>");
    mark();
    type("read -s pw; echo \"len=${#pw}\"\n");
    nap(300 * slow);
    type("secret\n");
    CHECK(wait_prompts(mark_prompts, 5));
    collect(); HAS("len=6"); HASNT("secret");
    mark();
    type("read x; echo unreachable\n");
    nap(200 * slow);
    key("ctrl+c");
    CHECK(wait_prompts(mark_prompts, 5));
    collect(); HASNT("unreachable");
    mark();
    type("while read l; do echo \"got $l\"; done\n");
    nap(200 * slow);
    type("a\nb\n");
    nap(200 * slow);
    key("ctrl+d");
    CHECK(wait_prompts(mark_prompts, 5));
    collect(); HAS("got a"); HAS("got b");
    RUN("time sleep 0.2"); HAS("real"); HAS("0m0.2");
    RUN("help"); HAS("multiWatch");
    RUN("alias hi='echo hello'; hi there"); HAS("hi: command not found");   /* like bash: from the next line on */
    RUN("hi there"); IS("hello there");
    finish();
}

static int on_x_error(Display *d, XErrorEvent *e)
{
    (void)d;
    if (e->error_code != BadWindow)     /* the window may just have closed */
        printf("X error %d\n", e->error_code);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2 || !realpath(argv[1], bin)) {
        fprintf(stderr, "usage: gui_test MYTERMINAL [thread|process|both] [scenario]\n");
        return 2;
    }
    const char *want = argc > 2 ? argv[2] : "both";
    only = argc > 3 ? argv[3] : NULL;
    if (getenv("SLOW"))
        slow = atoi(getenv("SLOW"));
    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "gui_test: no display\n");
        return 2;
    }
    XSetErrorHandler(on_x_error);
    mine = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 1, 1, 0, 0, 0);
    snprintf(home, sizeof home, "/tmp/mt-gui-%d", (int)getpid());
    snprintf(dump_file, sizeof dump_file, "/tmp/mt-dump-%d", (int)getpid());
    snprintf(log_file, sizeof log_file, "/tmp/mt-log-%d", (int)getpid());
    static const char *const modes[] = {"thread", "process"};
    for (int m = 0; m < 2; m++) {
        if (strcmp(want, "both") && strcmp(want, modes[m]))
            continue;
        mode = modes[m];
        int p0 = passed, f0 = failed;
        t_commands();
        t_multiline();
        t_pipes();
        t_isolation();
        t_jobs();
        t_multiwatch();
        t_hotkeys();
        t_rebinding();
        t_history();
        t_completion();
        t_scripts();
        t_clipboard();
        t_fullscreen();
        t_read();
        t_tabs();
        t_stress();
        printf("GUI tests, %s mode: %d passed, %d failed\n", mode, passed - p0, failed - f0);
        fflush(stdout);
    }
    char cmd[400];
    snprintf(cmd, sizeof cmd, "rm -rf %s %s %s %s.tmp", home, dump_file, log_file, dump_file);
    if (system(cmd) != 0)
        return 1;
    XCloseDisplay(dpy);
    return failed != 0;
}
