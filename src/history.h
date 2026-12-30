/*
 * history.h - command history shared by every tab.
 *
 * The store is one anonymous MAP_SHARED mapping created before any tab exists,
 * so threads and forked processes use the same code: a process-shared POSIX
 * semaphore guards a ring of the last HIST_MAX commands.
 */
#ifndef MT_HISTORY_H
#define MT_HISTORY_H

#include "util.h"

#define HIST_MAX 10000          /* commands kept in memory and on disk */
#define HIST_SHOW 1000          /* commands printed by `history` */
#define HIST_LINE_MAX 65536     /* longer commands are not recorded */

typedef struct History History;

History *hist_open(const char *path);       /* path may be NULL (memory only) */
void hist_close(History *h);
void hist_add(History *h, const char *cmd);
void hist_clear(History *h);

/* Commands have increasing sequence numbers; valid ones are [first, next). */
void hist_range(History *h, uint64_t *first, uint64_t *next);
char *hist_get(History *h, uint64_t seq);   /* malloc'd, NULL if gone */

/*
 * Most recent exact match, else every command sharing the longest common
 * substring with `term` when that is longer than two characters (most recent
 * first, duplicates removed). Returns the number of results.
 */
size_t hist_search(History *h, const char *term, StrVec *out);

/* Exposed for tests: take the lock and never release it. */
void hist_lock_for_test(History *h);

#endif
