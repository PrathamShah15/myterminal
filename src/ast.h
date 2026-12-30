/* ast.h - syntax tree produced by parse.c and walked by exec.c. */
#ifndef MT_AST_H
#define MT_AST_H

#include "util.h"

typedef struct Word Word;
typedef struct Node Node;

typedef enum { P_LIT, P_PARAM, P_CMD, P_ARITH } PartKind;

/* Operators of ${name<op>arg}. */
typedef enum {
    PO_NONE, PO_LENGTH, PO_DEFAULT, PO_ASSIGN, PO_ERROR, PO_ALT,
    PO_TRIM_PRE, PO_TRIM_PRE_LONG, PO_TRIM_SUF, PO_TRIM_SUF_LONG,
    PO_SUBST, PO_SUBST_ALL, PO_SUBST_PRE, PO_SUBST_SUF, PO_SUBSTR,
    PO_UPPER, PO_UPPER_ALL, PO_LOWER, PO_LOWER_ALL,
} ParamOp;

typedef struct Part {
    struct Part *next;
    PartKind kind;
    bool quoted;            /* inside quotes: no splitting, no globbing */
    bool colon;             /* ${x:-..} rather than ${x-..} */
    ParamOp op;
    char *text;             /* P_LIT text or P_PARAM name */
    Word *arg, *arg2;       /* operand(s); P_ARITH expression in arg */
    Node *cmd;              /* P_CMD body, NULL when empty */
} Part;

struct Word {
    Word *next;
    Part *parts;            /* NULL only for an empty here-doc or operand */
};

typedef enum {
    R_IN, R_OUT, R_APPEND, R_RDWR, R_DUP, R_OUTERR, R_APPERR, R_HEREDOC, R_HERESTR,
} RedirOp;

typedef struct Redir {
    struct Redir *next;
    RedirOp op;
    int fd;
    Word *target;
} Redir;

typedef struct Assign {
    struct Assign *next;
    char *name;
    bool append;
    Word *value;
} Assign;

typedef struct CaseItem {
    struct CaseItem *next;
    Word *patterns;
    Node *body;
} CaseItem;

typedef enum {
    N_SIMPLE, N_PIPE, N_AND, N_OR, N_SEQ, N_BG, N_SUBSHELL, N_BRACE,
    N_IF, N_WHILE, N_UNTIL, N_FOR, N_CFOR, N_CASE, N_FUNC, N_COND, N_ARITH,
} NodeKind;

/* [[ ... ]] expression tree. */
typedef struct Cond {
    enum { C_AND, C_OR, C_NOT, C_UNARY, C_BINARY } kind;
    struct Cond *l, *r;
    char *op;
    Word *a, *b;
} Cond;

struct Node {
    NodeKind kind;
    Node *next;             /* sibling inside N_SEQ / N_PIPE lists */
    char *text;             /* source text, shown by `jobs` */
    Redir *redirs;
    Node *a, *b, *c;        /* children; meaning depends on kind */
    /* N_SIMPLE */
    Assign *assigns;
    Word *words;
    /* N_PIPE */
    int count;
    bool negate, timed;
    /* N_FOR (name, words, has_in) / N_CASE (words) / N_FUNC (name) */
    char *name;
    bool has_in;
    CaseItem *items;
    Word *expr[3];          /* N_CFOR init;cond;step - N_ARITH uses [0] */
    Cond *cond;
};

typedef enum { PARSE_OK, PARSE_INCOMPLETE, PARSE_ERROR } ParseStatus;

typedef struct {
    ParseStatus status;
    Node *node;             /* NULL when the source holds no command */
    Arena *arena;           /* owns node; release with arena_unref() */
    int line;
    char err[200];
} ParseResult;

typedef struct {
    bool interactive;       /* unterminated input is "incomplete" */
    bool keep_quoted_newline; /* "a\<newline>b" keeps the newline */
    const char *(*alias)(void *ctx, const char *name);
    void *alias_ctx;
} ParseOpts;

void sh_parse(const char *src, const ParseOpts *opts, ParseResult *out);
bool is_name(const char *s, size_t n);

#endif
