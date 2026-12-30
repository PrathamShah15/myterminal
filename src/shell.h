/* shell.h - state of one shell and the functions that operate on it. */
#ifndef MT_SHELL_H
#define MT_SHELL_H

#include <sys/resource.h>
#include <termios.h>

#include "ast.h"
#include "config.h"
#include "history.h"
#include "util.h"

typedef struct Var {
    struct Var *next;
    char *name;
    char *value;            /* NULL: declared but unset */
    bool exported, readonly;
    bool absent;            /* in Frame.shadowed: did not exist before */
} Var;

typedef struct Func {
    struct Func *next;
    char *name;
    Node *body;
    Arena *arena;
} Func;

typedef struct Alias {
    struct Alias *next;
    char *name, *value;
} Alias;

/* A function call: positional parameters and variables shadowed by `local`. */
typedef struct Frame {
    struct Frame *up;
    Var *shadowed;          /* previous state, restored on return */
} Frame;

typedef struct Job Job;
typedef struct Tabrt Tabrt;

typedef struct Shell {
    Var *vars[64];
    Func *funcs;
    Alias *aliases;
    Frame *frame;
    char *arg0;
    char **args;            /* $1.. ; owned, NULL-terminated */
    int nargs;
    int func_depth, source_depth;

    int status;             /* $? */
    int sub_status;         /* status of the last $(...) in this command */
    pid_t pid, last_bg;
    int64_t start_ms;
    unsigned rand_state;

    bool opt_errexit, opt_nounset, opt_xtrace, opt_pipefail, opt_noglob;

    /* pending control flow; anything non-zero unwinds the executor */
    int loop_depth, brk, cont;
    bool ret, exiting, interrupted, aborted;
    int cond_depth;         /* >0: set -e is suspended */
    bool exp_error;         /* the current expansion failed */

    Arena *arena;           /* owner of the tree being executed */

    bool subshell;          /* forked copy: no job control, signals default */
    bool tail_exec;         /* the next simple command may exec in place */
    char *traps[32];        /* by signal number, 0 = EXIT; "" = ignore */
    pid_t *kids;            /* background children outside job control */
    int nkids;

    Tabrt *rt;              /* tab runtime (PTYs, jobs, GUI pipes) or NULL */
    History *hist;
    Config cfg;
} Shell;

/* ---- shell.c: life cycle, variables, I/O ---- */
void sh_init(Shell *sh, const char *arg0, History *hist);
void sh_free(Shell *sh);
Var *var_find(Shell *sh, const char *name);
const char *var_get(Shell *sh, const char *name);           /* or NULL */
bool var_set(Shell *sh, const char *name, const char *value);
void var_export(Shell *sh, const char *name, bool on);
bool var_unset(Shell *sh, const char *name);
void var_make_local(Shell *sh, const char *name);
void frame_push(Shell *sh, Frame *f);
void frame_pop(Shell *sh, Frame *f);
void sh_keep_exported_only(Shell *sh);
char **sh_envp(Shell *sh);                                  /* malloc'd */
void sh_set_args(Shell *sh, char *const *argv, int argc);
Func *func_find(Shell *sh, const char *name);
void func_set(Shell *sh, const char *name, Node *body, Arena *arena);
bool func_unset(Shell *sh, const char *name);
Alias *alias_find(Shell *sh, const char *name);
void alias_set(Shell *sh, const char *name, const char *value);
bool alias_unset(Shell *sh, const char *name);

bool sh_write(Shell *sh, int fd, const char *data, size_t n);
void sh_printf(Shell *sh, int fd, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void sh_err(Shell *sh, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
bool sh_isatty(Shell *sh, int fd);
ParseOpts sh_parse_opts(Shell *sh, bool interactive);
int sh_run_string(Shell *sh, const char *src, const char *name);
int sh_run_file(Shell *sh, const char *path, const char *shown);
static inline bool sh_unwinding(const Shell *sh)
{
    return sh->brk || sh->cont || sh->ret || sh->exiting || sh->interrupted || sh->aborted;
}

/* ---- expand.c ---- */
bool expand_words(Shell *sh, const Word *list, StrVec *out);
char *expand_string(Shell *sh, const Word *w, bool assignment);
char *expand_pattern(Shell *sh, const Word *w, bool regex);
char *expand_masked(Shell *sh, const Word *list, char **mask);  /* for multiWatch */
bool pattern_match(const char *pat, const char *s);
bool ifs_split_read(const char *ifs, const char *line, const char *mask, int max, StrVec *out);

/* ---- arith.c ---- */
bool arith_eval(Shell *sh, const char *expr, int64_t *out);

/* ---- exec.c ---- */
typedef struct Stage {      /* one process of a pipeline */
    Node *node;             /* run this in the child, or ... */
    char **argv;            /* ... exec these already expanded words */
    char **assigns;         /* NAME, value, NAME, value, ..., NULL */
    Redir *redirs;
} Stage;

int exec_node(Shell *sh, Node *n);
char *exec_capture(Shell *sh, Node *n);
void exec_stage(Shell *sh, const Stage *st) __attribute__((noreturn));
int exec_call(Shell *sh, char **argv, int argc);    /* function or builtin, or -1 */
char *find_command(Shell *sh, const char *name);
void child_signals(void);
int wait_status(int st);
pid_t sh_fork(Shell *sh);
int signal_number(const char *name);        /* also understands SIGxxx; -1 */
void trap_set(Shell *sh, int sig, const char *action);      /* NULL = default */
void trap_reset_child(Shell *sh);
bool trap_run_pending(Shell *sh);           /* true if any handler ran */
int trap_exit(Shell *sh, int status);       /* run the EXIT trap */

/* ---- builtin.c / test.c / printf.c / multiwatch.c ---- */
typedef int (*BuiltinFn)(Shell *sh, int argc, char **argv);
BuiltinFn builtin_find(const char *name);
const char *builtin_name(size_t i);         /* NULL past the end */
int bi_test(Shell *sh, int argc, char **argv);
int bi_printf(Shell *sh, int argc, char **argv);
void unescape(const char *s, Buf *out, bool octal_needs_zero, bool *stop);
bool eval_cond(Shell *sh, const Cond *c, bool *error);
bool test_binary(Shell *sh, const char *a, const char *op, const char *b, bool *error);
int multiwatch_run(Shell *sh, const Word *args);
char *shell_quote(const char *s);

/* ---- job.c: only meaningful when sh->rt is set ---- */
int job_run(Shell *sh, const Stage *stages, int count, const char *text, bool background);
char *job_capture(Shell *sh, Node *n);
bool sh_poll(Shell *sh);                    /* service events; true if unwinding */
int bi_jobs(Shell *sh, int argc, char **argv);
int bi_fg(Shell *sh, int argc, char **argv);
int bi_bg(Shell *sh, int argc, char **argv);
int bi_wait(Shell *sh, int argc, char **argv);
int bi_kill(Shell *sh, int argc, char **argv);

#endif
