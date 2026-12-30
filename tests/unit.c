/* unit.c - tests of the parts that need neither a display nor a terminal. */
#include <X11/keysym.h>
#include <locale.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "edit.h"
#include "proto.h"
#include "shell.h"
#include "vt.h"

static int passed, failed;
static const char *section;

#define CHECK(cond) check(cond, #cond, __LINE__)
static void check(bool ok, const char *what, int line)
{
    if (ok) {
        passed++;
    } else {
        failed++;
        printf("FAIL %s:%d: %s\n", section, line, what);
    }
}

#define STR(a, b) str_eq(a, b, __LINE__)
static void str_eq(const char *got, const char *want, int line)
{
    if (got && strcmp(got, want) == 0) {
        passed++;
    } else {
        failed++;
        printf("FAIL %s:%d\n  want: %s\n  got:  %s\n", section, line, want, got ? got : "(null)");
    }
}

/* ---- terminal emulator ------------------------------------------------ */

static char *screen(VT *vt)     /* rows joined by '|', trailing blanks dropped */
{
    static char *out;
    free(out);
    Buf b = {0};
    uint64_t top = vt_screen_top(vt);
    int last = vt->rows - 1;
    for (; last > 0; last--) {
        char *s = vt_text(vt, top + (uint64_t)last, 0, top + (uint64_t)last, vt->cols);
        bool empty = !*s;
        free(s);
        if (!empty)
            break;
    }
    for (int i = 0; i <= last; i++) {
        char *s = vt_text(vt, top + (uint64_t)i, 0, top + (uint64_t)i, vt->cols);
        if (i)
            buf_addc(&b, '|');
        buf_adds(&b, s);
        free(s);
    }
    return out = buf_steal(&b);
}

static VT *run(int cols, int rows, const char *s)
{
    static VT *vt;
    vt_free(vt);
    vt = vt_new(cols, rows, 100);
    vt_feed(vt, s, strlen(s));
    return vt;
}

static void test_vt(void)
{
    section = "vt";
    STR(screen(run(10, 3, "hello\r\nworld")), "hello|world");
    STR(screen(run(5, 3, "abcdefgh")), "abcde|fgh");
    STR(screen(run(5, 3, "abcde\r\nx")), "abcde|x");        /* pending wrap */
    STR(screen(run(5, 2, "1\r\n2\r\n3\r\n4")), "3|4");
    STR(screen(run(10, 3, "abc\bX\rY")), "YbX");
    STR(screen(run(20, 2, "a\tb\tc")), "a       b       c");
    STR(screen(run(10, 4, "\033[2;3Hx\033[1;1Hy\033[3Bz")), "y|  x|| z");
    STR(screen(run(10, 3, "abcdef\033[1;3H\033[K")), "ab");
    STR(screen(run(10, 3, "abcdef\033[1;3H\033[1K")), "   def");
    STR(screen(run(10, 3, "a\r\nb\r\nc\033[2;1H\033[J")), "a");
    STR(screen(run(10, 3, "a\r\nb\r\nc\033[2J\033[Hd")), "d");
    STR(screen(run(10, 3, "abcdef\033[1;3H\033[2P")), "abef");
    STR(screen(run(10, 3, "abcdef\033[1;3H\033[2@")), "ab  cdef");
    STR(screen(run(10, 3, "abcdef\033[1;3H\033[2X")), "ab  ef");
    STR(screen(run(10, 3, "abc\033[1;2H\033[4hX\033[4lY")), "aXYc");
    STR(screen(run(10, 4, "a\r\nb\r\nc\r\nd\033[2;1H\033[L")), "a||b|c");
    STR(screen(run(10, 4, "a\r\nb\r\nc\r\nd\033[2;1H\033[M")), "a|c|d");
    STR(screen(run(10, 4, "a\r\nb\r\nc\r\nd\033[2;3r\033[3;1H\nX")), "a|c|X|d");
    STR(screen(run(10, 4, "a\r\nb\r\nc\r\nd\033[2;3r\033[2;1H\033MX")), "a|X|b|d");
    STR(screen(run(10, 3, "\0337\033[2;2Hx\0338y")), "y| x");
    STR(screen(run(10, 2, "x\033[3by")), "xxxxy");
    STR(screen(run(10, 2, "\033(0lqk\033(B lqk")), "\u250c\u2500\u2510 lqk");
    STR(screen(run(10, 2, "\033]0;title\aok")), "ok");
    STR(run(10, 2, "\033]2;my title\033\\")->title, "my title");
    STR(screen(run(10, 2, "\033Pjunk\033\\ok\033_apc\033\\!")), "ok!");
    STR(screen(run(10, 2, "\033[31;1mred\033[0m")), "red");
    CHECK(run(10, 2, "\033[31;1mr")->screen[0].c[0].fg == (COL_INDEX | 1));
    CHECK(run(10, 2, "\033[38;5;200mr")->screen[0].c[0].fg == (COL_INDEX | 200));
    CHECK(run(10, 2, "\033[38;2;1;2;3mr")->screen[0].c[0].fg == (COL_RGB | 0x010203));
    CHECK(run(10, 2, "\033[38:2::1:2:3mr")->screen[0].c[0].fg == (COL_RGB | 0x010203));
    CHECK(run(10, 2, "\033[38:2:1:2:3mr")->screen[0].c[0].fg == (COL_RGB | 0x010203));
    CHECK(run(10, 2, "\033[4:3mr")->screen[0].c[0].attr == AT_UNDER);
    CHECK(run(10, 2, "\033[38;5mr")->screen[0].c[0].fg == 0);
    /* wide and combining characters */
    STR(screen(run(4, 3, "a\u65e5\u672cb")), "a\u65e5|\u672cb");
    STR(screen(run(6, 2, "\u65e5\u672c\033[1;2Hx")), " x\u672c");
    STR(screen(run(6, 2, "e\u0301x")), "e\u0301x");
    STR(screen(run(9, 2, "\xff\xc3(\xe2\x82")), "\ufffd\ufffd(");
    /* alternate screen */
    VT *vt = run(10, 3, "main\033[?1049hALT");
    CHECK(vt->is_alt);
    STR(screen(vt), "    ALT");
    vt_feed(vt, "\033[?1049l!", 9);
    STR(screen(vt), "main!");
    /* replies */
    STR(buf_str(&run(10, 5, "\033[3;4H\033[6n")->reply), "\033[3;4R");
    STR(buf_str(&run(10, 5, "\033[c")->reply), "\033[?62;22c");
    /* scrollback and text extraction */
    vt = run(5, 2, "one\r\ntwo\r\nabcdefgh\r\nend");
    char *s = vt_text(vt, 0, 0, vt_screen_top(vt) + 1, 5);
    STR(s, "one\ntwo\nabcdefgh\nend");
    free(s);
    /* reflow: narrower, then back */
    vt = run(10, 4, "0123456789abcdef\r\nxy");
    vt_resize(vt, 4, 4);
    s = vt_text(vt, vt_first(vt), 0, vt_screen_top(vt) + 3, 4);
    STR(s, "0123456789abcdef\nxy");
    free(s);
    CHECK(vt->cur.x == 2 && vt->cur.y == 3);
    vt_resize(vt, 20, 4);
    s = vt_text(vt, vt_first(vt), 0, vt_screen_top(vt) + 3, 20);
    STR(s, "0123456789abcdef\nxy\n\n");
    free(s);
    CHECK(vt->cur.x == 2);
    vt_feed(vt, "Z", 1);
    CHECK(strstr(screen(vt), "xyZ") != NULL);
    /* nonsense must not hurt */
    run(3, 2, "\033[999999999;99999999H\033[99999S\033[99999T\033[99999L\033[99999M\033[99999@\033[99999P\033[;;;;;;;;;;;"
              ";;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;m\033[-5A\033[?m\033[1;0r\033[5;2r\033[99999b\033[99999X");
}

/* Text must survive any sequence of resizes. */
static void test_reflow_random(void)
{
    section = "reflow";
    srand(7);
    for (int round = 0; round < 300; round++) {
        VT *vt = vt_new(20 + rand() % 40, 3 + rand() % 10, 1000);
        Buf want = {0};
        for (int l = 0, n = 1 + rand() % 25; l < n; l++) {
            Buf line = {0};
            for (int k = rand() % 90; k > 0; k--) {
                int r = rand() % 20;
                buf_adds(&line, r == 0 ? "\u65e5" : r == 1 ? "e\u0301" : r < 5 && line.len && k > 1 ? " " : "x");
            }
            if (line.len && line.s[line.len - 1] == ' ')
                buf_addc(&line, '.');
            buf_add(&want, buf_str(&line), line.len);
            vt_feed(vt, buf_str(&line), line.len);
            if (l + 1 < n) {
                buf_addc(&want, '\n');
                vt_feed(vt, "\r\n", 2);
            }
            buf_free(&line);
        }
        for (int k = 0; k < 6; k++)
            vt_resize(vt, 2 + rand() % 80, 1 + rand() % 14);
        vt_feed(vt, "END", 3);
        buf_adds(&want, "END");
        char *got = vt_text(vt, vt_first(vt), 0, vt_screen_top(vt) + (uint64_t)vt->rows - 1, vt->cols);
        size_t n = strlen(got);
        while (n && got[n - 1] == '\n')
            got[--n] = '\0';
        if (strcmp(got, want.s) != 0) {
            STR(got, want.s);
            free(got);
            buf_free(&want);
            vt_free(vt);
            return;
        }
        passed++;
        free(got);
        buf_free(&want);
        vt_free(vt);
    }
}

/* ---- parser ----------------------------------------------------------- */

static ParseStatus parse(const char *s)
{
    ParseOpts o = {.interactive = true};
    ParseResult r;
    sh_parse(s, &o, &r);
    arena_unref(r.arena);
    return r.status;
}

static void test_parse(void)
{
    section = "parse";
    static const char *const more[] = {
        "echo \"abc", "echo 'abc", "echo a \\\n", "echo $(ls", "echo `ls", "echo \"`a", "echo \"x`y\"", "echo \"$(ls | \\\nwc -l)", "if true",
        "if true; then", "if true; then echo a; else", "for i in a b", "for i in a; do", "while true; do echo",
        "case x in", "case x in a) echo;;", "{ echo", "( echo", "f() {", "a |", "a &&", "a ||", "cat <<E\nbody",
        "cat <<E", "echo ${x", "echo ${x:-", "echo $((1+", "echo $(echo $(echo", "[[ a == b", "[[ a &&", "((1+",
        "function f", "echo $'a", "a | \n\n", "multiWatch [\"a\", \"b",
    };
    for (size_t i = 0; i < COUNT_OF(more); i++)
        if (parse(more[i]) != PARSE_INCOMPLETE) {
            failed++;
            printf("FAIL parse: should be incomplete: %s\n", more[i]);
        } else {
            passed++;
        }
    static const char *const good[] = {
        "", "\n\n", "# only a comment", "echo a\n", "a;b;c", "a & b &", "! a | b && c || d", "x=1 y=2", "> f",
        "cat <<E\nbody\nE", "cat <<E <<F\na\nE\nb\nF\n", "f() { :; }", "f() ( : )", "for ((i=0;i<3;i++)); do :; done",
        "case x in (a|b) ;; *) :; esac", "[[ a == b && ( -f x || ! y ) ]]", "echo ${x:-${y:-z}} ${x/a/b} ${#x}",
        "echo \"`echo \\\"a\\\"`\"", "echo $((1+(2*3)))", "echo $( (a); (b) )", "if a; then b; elif c; then d; else e; fi",
        "{ a; } > f 2>&1 | b", "time a | b", "echo a\\ b", "echo {a,b", "echo }", "echo a=b [x", "a |& b", "echo \"a\\\nb\"",
    };
    for (size_t i = 0; i < COUNT_OF(good); i++)
        if (parse(good[i]) != PARSE_OK) {
            failed++;
            printf("FAIL parse: should be accepted: %s\n", good[i]);
        } else {
            passed++;
        }
    static const char *const bad[] = {
        "a | | b", "; a", "a ;; b", "&& a", ")", "a )", "}", "fi", "if a; fi", "if then", "for 1x in a; do :; done",
        "f( a", "f() echo", "echo > ", "echo >\n", "case x in ) ;; esac", "( )", "{ }", "echo ${}", "echo ${x!}",
        "a & ; b", "for ((1;2)); do :; done", "x=(1 2)", "[[ a b ]]", "[[ ]]", "while do", "done", "echo $(fi)",
    };
    for (size_t i = 0; i < COUNT_OF(bad); i++)
        if (parse(bad[i]) != PARSE_ERROR) {
            failed++;
            printf("FAIL parse: should be rejected: %s\n", bad[i]);
        } else {
            passed++;
        }
    Buf deep = {0};
    for (int i = 0; i < 100000; i++)
        buf_adds(&deep, "( ");
    CHECK(parse(deep.s) == PARSE_ERROR);
    deep.len = 0;
    for (int i = 0; i < 50000; i++)
        buf_adds(&deep, "$(");
    CHECK(parse(deep.s) == PARSE_ERROR);
    buf_free(&deep);
}

/* ---- history ---------------------------------------------------------- */

static size_t naive_lcs(const char *a, const char *b)
{
    size_t best = 0;
    for (size_t i = 0; a[i]; i++)
        for (size_t j = 0; b[j]; j++) {
            size_t k = 0;
            while (a[i + k] && a[i + k] == b[j + k])
                k++;
            if (k > best)
                best = k;
        }
    return best;
}

static void test_history(const char *dir)
{
    section = "history";
    char path[512];
    snprintf(path, sizeof path, "%s/hist", dir);
    History *h = hist_open(path);
    hist_add(h, "gcc -o myprog myprog.c");
    hist_add(h, "./myprog < in.txt");
    hist_add(h, "ls");
    hist_add(h, "ls");                          /* repeated: stored once */
    hist_add(h, "echo \"a\nb\"");               /* several lines */
    StrVec v = {0};
    CHECK(hist_search(h, "myprog", &v) == 2);
    STR(v.v[0], "./myprog < in.txt");           /* the example of the spec */
    STR(v.v[1], "gcc -o myprog myprog.c");
    sv_free(&v);
    CHECK(hist_search(h, "xyz", &v) == 0);
    CHECK(hist_search(h, "ls", &v) == 1 && strcmp(v.v[0], "ls") == 0);
    sv_free(&v);
    CHECK(hist_search(h, "xx", &v) == 0);       /* needs more than 2 characters */
    CHECK(hist_search(h, "lsx", &v) == 0);
    uint64_t a, b;
    hist_range(h, &a, &b);
    CHECK(b - a == 4);
    hist_close(h);
    h = hist_open(path);                        /* survives a restart */
    hist_range(h, &a, &b);
    CHECK(b - a == 4);
    char *s = hist_get(h, b - 1);
    STR(s, "echo \"a\nb\"");
    free(s);

    /* the limit of 10,000, in memory and on disk */
    char tmp[64];
    for (int i = 0; i < 12500; i++) {
        snprintf(tmp, sizeof tmp, "command number %d", i);
        hist_add(h, tmp);
    }
    hist_range(h, &a, &b);
    CHECK(b - a == HIST_MAX);
    s = hist_get(h, a);
    STR(s, "command number 2500");
    free(s);
    CHECK(hist_get(h, a - 1) == NULL && hist_get(h, b) == NULL);
    hist_close(h);
    Buf file = {0};
    read_file(path, &file);
    int lines = 0;
    for (size_t i = 0; i < file.len; i++)
        lines += file.s[i] == '\n';
    CHECK(lines == HIST_MAX);
    buf_free(&file);
    unlink(path);

    /* suffix automaton against the obvious algorithm */
    srand(3);
    for (int round = 0; round < 400; round++) {
        h = hist_open(NULL);
        char cmds[12][24], term[16];
        int n = 1 + rand() % 12;
        size_t best = 0;
        bool exact = false;
        for (int i = 0; i < (int)sizeof term - 1; i++)
            term[i] = (char)('a' + rand() % 3);
        term[1 + rand() % 14] = '\0';
        for (int i = 0; i < n; i++) {
            int len = 1 + rand() % 22;
            for (int k = 0; k < len; k++)
                cmds[i][k] = (char)('a' + rand() % 3);
            cmds[i][len] = '\0';
            hist_add(h, cmds[i]);
            size_t l = naive_lcs(cmds[i], term);
            if (l > best)
                best = l;
            exact = exact || strcmp(cmds[i], term) == 0;
        }
        size_t got = hist_search(h, term, &v);
        bool good = true;
        if (exact) {
            good = got == 1 && strcmp(v.v[0], term) == 0;
        } else if (best <= 2) {
            good = got == 0;
        } else {
            for (size_t i = 0; i < got; i++)
                good = good && naive_lcs(v.v[i], term) == best;
            for (int i = 0; i < n; i++) {
                bool found = false;
                for (size_t k = 0; k < got; k++)
                    found = found || strcmp(v.v[k], cmds[i]) == 0;
                good = good && found == (naive_lcs(cmds[i], term) == best);
            }
        }
        check(good, "search result", __LINE__);
        sv_free(&v);
        hist_close(h);
    }

    /* many processes at once, one of them dying with the lock held */
    h = hist_open(path);
    pid_t kids[8];
    for (int k = 0; k < 8; k++) {
        kids[k] = fork();
        if (kids[k] == 0) {
            for (int i = 0; i < 400; i++) {
                snprintf(tmp, sizeof tmp, "proc %d item %d", k, i);
                hist_add(h, tmp);
            }
            _exit(0);
        }
    }
    pid_t victim = fork();
    if (victim == 0) {
        hist_lock_for_test(h);
        kill(getpid(), SIGKILL);
    }
    for (int k = 0; k < 8; k++)
        waitpid(kids[k], NULL, 0);
    hist_range(h, &a, &b);
    CHECK(b - a == 3200);
    int seen[8] = {0};
    for (uint64_t q = a; q < b; q++) {
        int k, i;
        s = hist_get(h, q);
        if (s && sscanf(s, "proc %d item %d", &k, &i) == 2 && seen[k] == i)
            seen[k]++;                          /* each writer stays in order */
        free(s);
    }
    int total = 0;
    for (int k = 0; k < 8; k++)
        total += seen[k];
    CHECK(total == 3200);
    waitpid(victim, NULL, 0);
    hist_close(h);
    read_file(path, &file);
    lines = 0;
    for (size_t i = 0; i < file.len; i++)
        lines += file.s[i] == '\n';
    CHECK(lines == 3200);
    buf_free(&file);
}

/* ---- configuration ---------------------------------------------------- */

static char *load(Config *c, const char *dir, const char *text)
{
    static char *report;
    char path[512];
    snprintf(path, sizeof path, "%s/rc", dir);
    FILE *f = fopen(path, "w");
    fputs(text, f);
    fclose(f);
    Buf b = {0};
    config_load(c, path, &b);
    free(report);
    return report = buf_steal(&b);
}

static bool bound(const Config *c, Action a, const char *key)
{
    char s[64];
    key_format(c->keys[a], s, sizeof s);
    return strcmp(s, key) == 0;
}

static void test_config(const char *dir)
{
    section = "config";
    Config c;
    config_init(&c);
    STR(load(&c, dir, "# comment\n\nbind line-start ctrl+g\nset font_size 14\nset prompt \"my prompt> \"\n"), "");
    CHECK(bound(&c, ACT_LINE_START, "ctrl+g") && c.font_size == 14);
    STR(c.prompt, "my prompt> ");
    CHECK(config_action(&c, key_normalize(MOD_CTRL, XK_g), true) == ACT_LINE_START);
    CHECK(config_action(&c, key_normalize(MOD_CTRL, XK_a), true) == -1);
    CHECK(config_action(&c, key_normalize(MOD_CTRL, XK_g), false) == -1);   /* editing only */
    /* swapping two keys is not a conflict */
    STR(load(&c, dir, "bind line-start ctrl+e\nbind line-end ctrl+a\n"), "");
    CHECK(bound(&c, ACT_LINE_START, "ctrl+e") && bound(&c, ACT_LINE_END, "ctrl+a"));
    /* conflict with a default */
    CHECK(strstr(load(&c, dir, "bind yank ctrl+a\n"), "conflicts with line-start"));
    CHECK(bound(&c, ACT_YANK, "ctrl+y") && bound(&c, ACT_LINE_START, "ctrl+a"));
    /* conflict between two custom bindings: the later one loses */
    CHECK(strstr(load(&c, dir, "bind yank ctrl+g\nbind search-history ctrl+g\n"), "rc:2: ctrl+g for search-history"));
    CHECK(bound(&c, ACT_YANK, "ctrl+g") && bound(&c, ACT_SEARCH, "ctrl+r"));
    /* a chain: falling back to a default that somebody else took */
    char *r = load(&c, dir, "bind yank ctrl+r\nbind search-history ctrl+a\n");
    CHECK(strstr(r, "search-history") && strstr(r, "yank"));
    for (int i = 0; i < ACT_COUNT; i++)
        for (int j = i + 1; j < ACT_COUNT; j++)
            if (c.keys[i].key == c.keys[j].key && c.keys[i].mods == c.keys[j].mods)
                CHECK(!"two actions share a key");
    static const char *const invalid[] = {"bogus", "ctrl+", "hyper+a", "a", "shift+b", "enter", "ctrl+foo", "+", "alt+3"};
    for (size_t i = 0; i < COUNT_OF(invalid); i++) {
        char line[64];
        snprintf(line, sizeof line, "bind yank %s\n", invalid[i]);
        CHECK(strstr(load(&c, dir, line), "invalid key") && bound(&c, ACT_YANK, "ctrl+y"));
    }
    CHECK(strstr(load(&c, dir, "bind fly ctrl+g\n"), "unknown action"));
    CHECK(strstr(load(&c, dir, "\n\nset color3 red\n"), "rc:3:") && strstr(load(&c, dir, "set nope 1\n"), "unknown setting"));
    CHECK(strstr(load(&c, dir, "frob\n"), "expected `set' or `bind'"));
    STR(load(&c, dir, "bind font-bigger ctrl+plus\nbind copy CTRL+SHIFT+C\nset background #010203\n"), "");
    CHECK(c.bg == 0x010203);
    /* saving keeps the rest of the file and replaces an old line */
    char path[512];
    snprintf(path, sizeof path, "%s/rc", dir);
    load(&c, dir, "# keep me\nbind yank ctrl+g\nset rows 40");
    CHECK(config_save_binding(path, "yank", "ctrl+t"));
    Buf b = {0};
    config_load(&c, path, &b);
    CHECK(b.len == 0 && bound(&c, ACT_YANK, "ctrl+t") && c.rows == 40);
    b.len = 0;
    read_file(path, &b);
    STR(b.s, "# keep me\nset rows 40\nbind yank ctrl+t\n");
    buf_free(&b);
    config_free(&c);
    /* Shift is part of a symbol but a modifier for letters */
    CHECK(key_normalize(MOD_CTRL | MOD_SHIFT, XK_C).key == XK_c && key_normalize(MOD_CTRL | MOD_SHIFT, XK_C).mods == (MOD_CTRL | MOD_SHIFT));
    CHECK(key_normalize(MOD_CTRL | MOD_SHIFT, XK_plus).mods == MOD_CTRL);
}

/* ---- editor and completion -------------------------------------------- */

static void touch(const char *dir, const char *name)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (f)
        fclose(f);
}

static void test_editor(const char *dir)
{
    section = "editor";
    Editor e = {0};
    ed_insert(&e, "hello world", 11);
    ed_word_left(&e);
    CHECK(e.cur == 6);
    ed_insert(&e, "big ", 4);
    STR(e.text.s, "hello big world");
    ed_kill_word(&e);
    STR(e.text.s, "hello world");
    ed_kill_end(&e);
    STR(e.text.s, "hello ");
    ed_yank(&e);
    STR(e.text.s, "hello world");
    e.cur = 5;
    ed_kill_start(&e);
    STR(e.text.s, " world");
    CHECK(e.cur == 0);
    ed_set(&e, "a\u00e9e\u0301\u65e5");
    ed_left(&e);
    ed_left(&e);
    CHECK(e.cur == 3);                          /* the accent moves with its letter */
    ed_delete(&e);
    STR(e.text.s, "a\u00e9\u65e5");
    ed_backspace(&e);
    STR(e.text.s, "a\u65e5");
    ed_backspace(&e);
    ed_backspace(&e);
    CHECK(e.cur == 0);
    History *h = hist_open(NULL);
    hist_add(h, "first");
    hist_add(h, "second");
    ed_set(&e, "draft");
    ed_history(&e, h, -1);
    STR(e.text.s, "second");
    ed_history(&e, h, -1);
    ed_history(&e, h, -1);
    STR(e.text.s, "first");
    ed_history(&e, h, 1);
    ed_history(&e, h, 1);
    STR(e.text.s, "draft");
    ed_history(&e, h, 1);
    STR(e.text.s, "draft");
    hist_close(h);
    ed_free(&e);

    section = "completion";
    char sub[600];
    snprintf(sub, sizeof sub, "%s/comp", dir);
    mkdir(sub, 0755);
    touch(sub, "abc.txt");
    touch(sub, "abcd.txt");
    touch(sub, "def.txt");
    touch(sub, "sp ace.txt");
    touch(sub, "qu'ote$x");
    touch(sub, ".hidden");
    snprintf(sub, sizeof sub, "%s/comp/subdir", dir);
    mkdir(sub, 0755);
    touch(sub, "inner");
    snprintf(sub, sizeof sub, "%s/comp", dir);
    static const struct { const char *line, *insert; int n; } one[] = {
        {"./myprog de", "def.txt ", 1}, {"./myprog def.txt abc", "abc", 2}, {"x sp", "sp\\ ace.txt ", 1},
        {"x \"sp", "\"sp ace.txt\" ", 1}, {"x 'sp", "'sp ace.txt' ", 1}, {"x sp\\ a", "sp\\ ace.txt ", 1},
        {"x qu", "qu\\'ote\\$x ", 1}, {"x \"qu", "\"qu'ote\\$x\" ", 1}, {"cat sub", "subdir/", 1},
        {"cat subdir/", "subdir/inner ", 1}, {"cat ./subdir/i", "./subdir/inner ", 1}, {"x .h", ".hidden ", 1},
        {"cat <de", "def.txt ", 1}, {"a;b de", "def.txt ", 1}, {"cat ~/de", "~/def.txt ", 1}, {"x zzz", NULL, 0},
        {"multiWa", "multiWatch ", 1}, {"echo multiWa", NULL, 0}, {"ls | multiWa", "multiWatch ", 1},
    };
    for (size_t i = 0; i < COUNT_OF(one); i++) {
        Completion k;
        complete(one[i].line, strlen(one[i].line), sub, sub, "/nonexistent", &k);
        const char *got = k.show.n == 1 ? k.insert.v[0] : k.common;
        if ((int)k.show.n != one[i].n || (one[i].insert && (!got || strcmp(got, one[i].insert)))) {
            failed++;
            printf("FAIL completion of `%s': %zu matches, `%s'\n", one[i].line, k.show.n, got ? got : "");
        } else {
            passed++;
        }
        completion_free(&k);
    }
    Completion k;
    complete("x ", 2, sub, sub, NULL, &k);
    CHECK(k.show.n == 6);                       /* everything but the hidden file */
    completion_free(&k);
}

static void test_proto(void)
{
    section = "proto";
    Buf b = {0}, part = {0};
    msg_append(&b, M_LINE, "hello", 5);
    msg_append(&b, M_CANCEL, NULL, 0);
    size_t off = 0, n;
    MsgType t;
    const char *d;
    for (size_t i = 0; i < 9; i++) {            /* every truncation waits for more */
        part.len = 0;
        buf_add(&part, b.s, i);
        off = 0;
        CHECK(msg_next(&part, &off, &t, &d, &n) == 0 && off == 0);
    }
    off = 0;
    CHECK(msg_next(&b, &off, &t, &d, &n) == 1 && t == M_LINE && n == 5 && !memcmp(d, "hello", 5));
    CHECK(msg_next(&b, &off, &t, &d, &n) == 1 && t == M_CANCEL && n == 0);
    CHECK(msg_next(&b, &off, &t, &d, &n) == 0 && off == b.len);
    memset(b.s + 1, 0xFF, 4);
    off = 0;
    CHECK(msg_next(&b, &off, &t, &d, &n) == -1);
    buf_free(&b);
    buf_free(&part);
}

int main(void)
{
    setlocale(LC_ALL, "C.UTF-8");
    char dir[] = "/tmp/mt-unit-XXXXXX";
    if (!mkdtemp(dir))
        return 1;
    test_vt();
    test_reflow_random();
    test_parse();
    test_history(dir);
    test_config(dir);
    test_editor(dir);
    test_proto();
    run(1, 1, "");
    char cmd[128];
    snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
    if (system(cmd) != 0)
        return 1;
    printf("unit tests: %d passed, %d failed\n", passed, failed);
    return failed != 0;
}
