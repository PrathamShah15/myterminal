/* util.h - allocation, strings, arenas and small syscall helpers. */
#ifndef MT_UTIL_H
#define MT_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))

/* Allocation that aborts on exhaustion: callers never see NULL. */
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t size);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);

/* Growable byte buffer. `s` is always NUL-terminated once non-NULL. */
typedef struct {
    char *s;
    size_t len, cap;
} Buf;

void buf_reserve(Buf *b, size_t extra);
void buf_add(Buf *b, const void *data, size_t n);
void buf_addc(Buf *b, char c);
void buf_adds(Buf *b, const char *s);
void buf_printf(Buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void buf_consume(Buf *b, size_t n);     /* drop n bytes from the front */
void buf_free(Buf *b);
char *buf_steal(Buf *b);                /* never NULL; resets the buffer */
const char *buf_str(const Buf *b);      /* never NULL */

/* NULL-terminated vector of owned strings. */
typedef struct {
    char **v;
    size_t n, cap;
} StrVec;

void sv_push(StrVec *v, char *owned);
void sv_free(StrVec *v);

/* Bump allocator with a reference count; an AST lives in exactly one arena. */
typedef struct Arena Arena;
Arena *arena_new(void);
void *arena_alloc(Arena *a, size_t n);  /* zeroed */
char *arena_strndup(Arena *a, const char *s, size_t n);
void arena_ref(Arena *a);
void arena_unref(Arena *a);

int64_t now_ms(void);
bool write_all(int fd, const void *data, size_t n);
bool read_file(const char *path, Buf *out);
void close_from(int low);               /* close every fd >= low */
int fd_high(int fd);                    /* move fd to >= 10, close-on-exec */
bool pipe_high(int p[2]);               /* pipe() with both ends moved high */
void set_nonblock(int fd, bool on);

/* UTF-8 */
int utf8_decode(const char *s, size_t n, uint32_t *out); /* bytes used, >=1 */
int utf8_encode(uint32_t cp, char out[4]);
int char_width(uint32_t cp);            /* 0, 1 or 2 columns */

#endif
