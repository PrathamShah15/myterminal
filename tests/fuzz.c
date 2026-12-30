/*
 * fuzz.c - libFuzzer target for the code that digests untrusted bytes: the
 * terminal emulator, the shell parser, expansion helpers and the message
 * decoder. The first byte selects the target. Build and run with `make fuzz`.
 */
#include <locale.h>
#include <stdlib.h>
#include <string.h>

#include "edit.h"
#include "proto.h"
#include "shell.h"
#include "vt.h"

int LLVMFuzzerInitialize(int *argc, char ***argv);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    (void)argc, (void)argv;
    setlocale(LC_ALL, "C.UTF-8");
    return 0;
}

static void fuzz_vt(const uint8_t *d, size_t n)
{
    if (n < 4)
        return;
    VT *vt = vt_new(1 + d[0] % 90, 1 + d[1] % 30, d[2] % 40);
    for (size_t i = 3; i < n;) {
        size_t k = 1 + d[i] % 64;       /* resize between chunks */
        if (k > n - i)
            k = n - i;
        vt_feed(vt, (const char *)d + i, k);
        i += k;
        if (i + 1 < n && d[i] % 7 == 0)
            vt_resize(vt, 1 + d[i] % 90, 1 + d[i + 1] % 30);
    }
    /* every row must be a valid grid of whole characters */
    for (int y = 0; y < vt->rows; y++)
        for (int x = 0; x < vt->cols; x++) {
            const Cell *c = &vt->screen[y].c[x];
            if ((c->attr & AT_WIDE) && (x + 1 >= vt->cols || !(c[1].attr & AT_SPACER)))
                abort();
            if ((c->attr & AT_SPACER) && (x == 0 || !(c[-1].attr & AT_WIDE)))
                abort();
        }
    if (vt->cur.x < 0 || vt->cur.x >= vt->cols || vt->cur.y < 0 || vt->cur.y >= vt->rows ||
        vt->top < 0 || vt->top > vt->bot || vt->bot >= vt->rows)
        abort();
    free(vt_text(vt, vt_first(vt), 0, vt_screen_top(vt) + (uint64_t)vt->rows, vt->cols));
    vt_free(vt);
}

static const char *alias(void *ctx, const char *name)
{
    (void)ctx;
    return strcmp(name, "a") == 0 ? "a b" : strcmp(name, "l") == 0 ? "a; l |" : NULL;
}

static void fuzz_parse(const char *s, bool interactive)
{
    ParseOpts o = {.interactive = interactive, .alias = interactive ? alias : NULL};
    ParseResult r;
    sh_parse(s, &o, &r);
    if ((r.status == PARSE_OK) == (r.err[0] != '\0'))
        abort();
    arena_unref(r.arena);
}

static void fuzz_arith(const char *s)
{
    static Shell sh;
    static bool ready;
    if (!ready) {
        sh_init(&sh, "fuzz", NULL);
        ready = true;
    }
    int64_t v;
    arith_eval(&sh, s, &v);
    var_unset(&sh, "a");
    var_unset(&sh, "b");
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1)
        return 0;
    char *s = malloc(size);
    memcpy(s, data + 1, size - 1);
    s[size - 1] = '\0';
    switch (data[0] % 6) {
    case 0:
    case 1: fuzz_vt(data + 1, size - 1); break;
    case 2: fuzz_parse(s, true); break;
    case 3: fuzz_parse(s, false); break;
    case 4: fuzz_arith(s); break;
    case 5: {
        Completion c;
        complete(s, strlen(s), "/usr/share", "/root", NULL, &c);
        completion_free(&c);
        Buf in = {.s = s, .len = size - 1, .cap = size};
        size_t off = 0, n;
        MsgType t;
        const char *d;
        while (msg_next(&in, &off, &t, &d, &n) == 1) { }
        break;
    }
    }
    free(s);
    return 0;
}
