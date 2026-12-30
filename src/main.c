/* main.c - command line: the terminal window, or the shell on its own. */
#include <locale.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "gui.h"
#include "shell.h"

#define VERSION "1.0"

static int usage(FILE *f)
{
    fputs("usage: myterminal [useProcess=True]        open the terminal window\n"
          "       myterminal SCRIPT [ARG]...          run a script without a window\n"
          "       myterminal -c COMMANDS [NAME ARG..] run commands without a window\n"
          "       myterminal --help | --version\n\n"
          "By default every tab is a thread; with useProcess=True it is a process.\n", f);
    return f == stdout ? 0 : 2;
}

static int run_headless(int argc, char **argv, bool text)
{
    if (text && argc < 1) {
        fprintf(stderr, "myterminal: -c: option requires an argument\n");
        return 2;
    }
    const char *home = getenv("HOME");
    Buf path = {0};
    if (home)
        buf_printf(&path, "%s/.myterminal_history", home);
    History *h = hist_open(path.s);
    buf_free(&path);
    if (!h) {
        perror("myterminal");
        return 1;
    }
    Shell sh;
    const char *name = text ? (argc > 1 ? argv[1] : "myterminal") : argv[0];
    int skip = text ? 2 : 1;
    sh_init(&sh, name, h);
    sh.subshell = true;                 /* no job control without a window */
    for (int s = 1; s < 32; s++) {      /* like bash, `trap` lists inherited ones */
        struct sigaction sa;
        if (sigaction(s, NULL, &sa) == 0 && sa.sa_handler == SIG_IGN)
            sh.traps[s] = xstrdup("");
    }
    if (argc > skip)
        sh_set_args(&sh, argv + skip, argc - skip);
    int st = text ? sh_run_string(&sh, argv[0], "-c") : sh_run_file(&sh, argv[0], argv[0]);
    st = trap_exit(&sh, st);
    sh_free(&sh);
    hist_close(h);
    return st & 0xFF;
}

int main(int argc, char **argv)
{
    if (!setlocale(LC_ALL, "") || strcmp(setlocale(LC_CTYPE, NULL), "C") == 0)
        setlocale(LC_CTYPE, "C.UTF-8");
    if (argc == 1)
        return gui_main(false);
    const char *a = argv[1];
    if (strncasecmp(a, "useProcess=", 11) == 0) {
        if (argc > 2 || (strcasecmp(a + 11, "true") && strcasecmp(a + 11, "false")))
            return usage(stderr);
        return gui_main(strcasecmp(a + 11, "true") == 0);
    }
    if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0)
        return usage(stdout);
    if (strcmp(a, "--version") == 0) {
        puts("MyTerminal " VERSION);
        return 0;
    }
    if (strcmp(a, "-c") == 0)
        return run_headless(argc - 2, argv + 2, true);
    if (*a == '-')
        return usage(stderr);
    return run_headless(argc - 1, argv + 1, false);
}
