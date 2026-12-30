/* edit.h - the command-line editor and file-name completion (no X11). */
#ifndef MT_EDIT_H
#define MT_EDIT_H

#include "history.h"
#include "util.h"

typedef struct {
    Buf text;               /* UTF-8 */
    size_t cur;             /* byte offset of the cursor */
    char *killed;           /* last deleted text, for yank */
    uint64_t hist_pos;      /* entry being shown; only valid while browsing */
    bool browsing;
    char *stash;            /* the unfinished line while browsing history */
} Editor;

void ed_free(Editor *e);
void ed_clear(Editor *e);
void ed_set(Editor *e, const char *s);
void ed_insert(Editor *e, const char *s, size_t n);
void ed_left(Editor *e);
void ed_right(Editor *e);
void ed_word_left(Editor *e);
void ed_word_right(Editor *e);
void ed_backspace(Editor *e);
void ed_delete(Editor *e);
void ed_kill_start(Editor *e);
void ed_kill_end(Editor *e);
void ed_kill_word(Editor *e);
void ed_yank(Editor *e);
void ed_history(Editor *e, History *h, int dir);    /* -1 older, +1 newer */

typedef struct {
    size_t start;           /* the word being completed is text[start, cur) */
    StrVec show;            /* names as listed */
    StrVec insert;          /* the word that replaces it, quoted as needed */
    char *common;           /* longest common prefix, ready to insert */
} Completion;

/*
 * Complete the word before the cursor from the files in `cwd`. The first word
 * of a command falls back to builtins and programs in `path`.
 */
void complete(const char *text, size_t cur, const char *cwd, const char *home,
              const char *path, Completion *out);
void completion_free(Completion *c);

#endif
