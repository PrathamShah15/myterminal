/*
 * proto.h - messages between the GUI and a tab.
 *
 * Each tab, thread or process, is connected to the GUI by two pipes. Both
 * directions carry frames of a one-byte type, a 32-bit length and a payload.
 */
#ifndef MT_PROTO_H
#define MT_PROTO_H

#include "util.h"

typedef enum {
    /* GUI -> tab */
    M_LINE = 1,             /* an edited line, submitted with Enter */
    M_CANCEL,               /* Ctrl+C while editing */
    M_EOF,                  /* Ctrl+D on an empty line */
    M_SEARCH,               /* history search term */
    M_INPUT,                /* raw keyboard bytes for the running command */
    M_SIGNAL,               /* one byte: SIGINT, SIGTSTP or SIGQUIT */
    M_RESIZE,               /* two ints: columns, rows */
    M_RELOAD,               /* re-read the configuration file */
    /* tab -> GUI */
    M_OUTPUT,               /* bytes for the terminal emulator */
    M_FRESH,                /* move to a new line unless already on one */
    M_PROMPT,               /* InputAck, kind ('1' or '2'), cwd, NUL, prompt text */
    M_TYPEAHEAD,            /* InputAck, keys typed too early, to be edited after all */
    M_CONFIG,               /* the user asked for a configuration reload */
    M_EXIT,                 /* the shell is done; close the tab */
} MsgType;

/*
 * Keys typed while a command runs travel to the tab and may come back. The GUI
 * must not edit newer keys before those, so the tab says how much it has seen.
 */
typedef struct {
    uint64_t received;      /* M_INPUT bytes that have reached the tab so far */
    uint32_t more;          /* an M_TYPEAHEAD message follows this one */
} InputAck;

#define MSG_HEADER 5
#define MSG_MAX (16u << 20)      /* anything larger means a corrupt stream */
#define MSG_CHUNK (1u << 20)     /* byte streams are cut into such pieces */

bool msg_send(int fd, MsgType type, const void *data, size_t n);
void msg_append(Buf *out, MsgType type, const void *data, size_t n);
/*
 * Decode the frame at offset *off of `in`. Returns 1 and advances *off, 0 when
 * more bytes are needed, -1 on a corrupt stream.
 */
int msg_next(const Buf *in, size_t *off, MsgType *type, const char **data, size_t *n);

#endif
