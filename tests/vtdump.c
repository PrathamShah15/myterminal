/* vtdump.c - feed stdin to the emulator and print the final screen. */
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "vt.h"

int main(int argc, char **argv)
{
    setlocale(LC_ALL, "C.UTF-8");
    VT *vt = vt_new(argc > 1 ? atoi(argv[1]) : 80, argc > 2 ? atoi(argv[2]) : 24, 1000);
    char buf[65536];
    ssize_t n;
    while ((n = read(0, buf, sizeof buf)) > 0)
        vt_feed(vt, buf, (size_t)n);
    for (int y = 0; y < vt->rows; y++) {
        uint64_t l = vt_screen_top(vt) + (uint64_t)y;
        char *s = vt_text(vt, l, 0, l, vt->cols);
        puts(s);
        free(s);
    }
    vt_free(vt);
    return 0;
}
