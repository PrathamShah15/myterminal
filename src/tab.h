/* tab.h - runtime of an interactive tab: GUI pipes, PTYs and jobs. */
#ifndef MT_TAB_H
#define MT_TAB_H

#include <poll.h>
#include <termios.h>

#include "proto.h"
#include "shell.h"

/*
 * Every job owns a pseudo-terminal and a session. Its leader process holds the
 * controlling terminal, starts the pipeline in a process group of its own and
 * reports state changes to the tab through a pipe.
 */
struct Job {
    Job *next;
    int id;                 /* number shown by `jobs`, 0 while unlisted */
    int touched;            /* larger = more recently used */
    pid_t leader, pgid, last_pid;
    int master;             /* PTY master, -1 after end of file */
    int events;             /* status pipe from the leader, -1 when done */
    bool stopped, done, background;
    bool hidden;            /* $(...) or `read`: not a job the user manages */
    bool eof;               /* no process has the terminal open any more */
    bool notify;            /* tell the user about the new state */
    bool by_signal;
    int status;             /* exit status, or 128+signal */
    struct rusage usage;
    char *text;
    Buf input;              /* keys not yet accepted by the PTY */
};

typedef struct Pending {    /* message that only makes sense at a prompt */
    struct Pending *next;
    MsgType type;
    char *data;
    size_t n;
} Pending;

struct Tabrt {
    int in, out;            /* pipes from / to the GUI */
    Buf rx;
    Pending *queue;
    int cols, rows;
    struct termios tio;     /* carried from one job to the next */
    bool term[10];          /* fd N currently refers to the terminal */
    Job *jobs, *fg;
    int clock;
    Buf typeahead;
    uint64_t received;      /* M_INPUT bytes seen, see InputAck */
    bool hangup;            /* the GUI closed this tab */
    bool warned_jobs;       /* "there are stopped jobs" was shown */
    Buf partial;            /* lines of an incomplete command */
    struct timeval child_user, child_sys;   /* for `time` */
    struct { pid_t pid; int status; } reaped[32];   /* for a late `wait PID` */
    int nreaped;
    int64_t last_poll;
    bool idle;              /* at a prompt */
};

typedef struct {
    int in, out;            /* the tab's ends */
    int cols, rows;
    History *hist;
    char *cwd, *rc;
} TabArgs;

/* Run a tab until it exits. Takes ownership of `args`. */
void tab_main(TabArgs *args);

/*
 * Wait up to `timeout` ms (-1 = forever) for GUI messages, job output, job
 * state changes or the caller's descriptors, and service everything ready.
 */
void tab_pump(Shell *sh, int timeout, struct pollfd *extra, int nextra);
void tab_output(Shell *sh, const char *data, size_t n);
void tab_fresh_line(Shell *sh);
void tab_apply_keys(Shell *sh);        /* honour rebound Ctrl+C, Ctrl+Z, ... */
void jobs_hangup(Shell *sh);
void jobs_notify(Shell *sh);
int jobs_stopped(const Shell *sh);
/* Read one line from the terminal for a builtin such as `read`. */
int tab_read_line(Shell *sh, Buf *out, bool silent, char delim);

#endif
