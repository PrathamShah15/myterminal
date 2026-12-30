/* config.h - ~/.myterminalrc: appearance, shell options and key bindings. */
#ifndef MT_CONFIG_H
#define MT_CONFIG_H

#include "util.h"

typedef enum {
    /* active at any time */
    ACT_COPY, ACT_PASTE, ACT_NEW_TAB, ACT_CLOSE_TAB, ACT_NEXT_TAB, ACT_PREV_TAB,
    ACT_SCROLL_UP, ACT_SCROLL_DOWN, ACT_FONT_BIGGER, ACT_FONT_SMALLER, ACT_FONT_RESET,
    ACT_INTERRUPT, ACT_SUSPEND, ACT_QUIT,
    /* active while a command line is being edited */
    ACT_EDIT_FIRST,
    ACT_LEFT = ACT_EDIT_FIRST, ACT_RIGHT, ACT_LINE_START, ACT_LINE_END,
    ACT_WORD_LEFT, ACT_WORD_RIGHT, ACT_HIST_PREV, ACT_HIST_NEXT,
    ACT_KILL_START, ACT_KILL_END, ACT_DELETE_WORD, ACT_YANK, ACT_CLEAR, ACT_EOF,
    ACT_SEARCH, ACT_COMPLETE,
    ACT_COUNT
} Action;

#define MOD_CTRL 1u
#define MOD_ALT 2u
#define MOD_SHIFT 4u

typedef struct {
    unsigned mods;
    unsigned long key;      /* X11 keysym, letters in lower case; 0 = unbound */
} KeyCombo;

typedef struct {
    char *font;
    double font_size;
    int scrollback, cols, rows;
    uint32_t fg, bg, cursor, palette[16];
    char *prompt;
    double watch_interval;
    bool keep_quoted_newline;
    KeyCombo keys[ACT_COUNT];
} Config;

void config_init(Config *c);                /* defaults */
void config_free(Config *c);
/* Reset to defaults and apply the file. Problems are described in `report`. */
void config_load(Config *c, const char *path, Buf *report);
char *config_path(void);                    /* $MYTERMINALRC or ~/.myterminalrc */

const char *action_name(Action a);
const char *action_help(Action a);
int action_find(const char *name);          /* -1 when unknown */
KeyCombo action_default(Action a);
bool key_parse(const char *spec, KeyCombo *out, const char **why);
void key_format(KeyCombo k, char *out, size_t cap);
KeyCombo key_normalize(unsigned mods, unsigned long keysym);
int config_action(const Config *c, KeyCombo k, bool editing);   /* -1 if none */
/* Write `bind action key` into the rc file, replacing an earlier line. */
bool config_save_binding(const char *path, const char *action, const char *key);

#endif
