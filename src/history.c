#include "history.h"

#include <errno.h>
#include <fcntl.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define TEXT_SIZE (64u << 20)   /* virtual; pages are committed when touched */
#define NL_CODE '\x1e'          /* a newline inside a command, in the file */

typedef struct {
    sem_t lock;                 /* process-shared, binary */
    atomic_int owner;           /* tid of the holder, 0 when free */
    uint64_t first, next;       /* sequence numbers of the live range */
    uint64_t head;              /* logical write position in text[] */
    uint64_t file_lines;
    struct { uint64_t pos; uint32_t len; } ent[HIST_MAX];
    char text[TEXT_SIZE];
} Shared;

struct History {
    Shared *s;
    char *path;
};

/* ---- locking ---------------------------------------------------------- */

static bool is_dead(int tid)
{
    if (kill(tid, 0) < 0 && errno == ESRCH)
        return true;
    /* a killed tab stays a zombie until the GUI reaps it */
    char path[64], buf[256];
    snprintf(path, sizeof path, "/proc/%d/stat", tid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0)
        return true;
    buf[n] = '\0';
    char *p = strrchr(buf, ')');
    return p && p[1] && (p[2] == 'Z' || p[2] == 'X');
}

/*
 * Plain semaphores are not robust: a tab killed inside the critical section
 * would block everyone forever. The holder therefore records its thread id, and
 * a waiter that times out inherits the lock from a dead holder.
 */
static void lock(Shared *s)
{
    int me = (int)syscall(SYS_gettid);
    for (int tries = 0;; tries++) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_nsec -= 1000000000L;
            ts.tv_sec++;
        }
        if (sem_timedwait(&s->lock, &ts) == 0) {
            atomic_store(&s->owner, me);
            return;
        }
        if (errno != ETIMEDOUT)
            continue;
        int owner = atomic_load(&s->owner);
        /* owner 0 this long: killed between sem_wait and the store above */
        bool dead = owner ? is_dead(owner) : tries > 50;
        if (dead && atomic_compare_exchange_strong(&s->owner, &owner, me))
            return;
    }
}

static void unlock(Shared *s)
{
    atomic_store(&s->owner, 0);
    sem_post(&s->lock);
}

void hist_lock_for_test(History *h) { lock(h->s); }

/* ---- ring ------------------------------------------------------------- */

static const char *entry(const Shared *s, uint64_t seq, size_t *len)
{
    *len = s->ent[seq % HIST_MAX].len;
    return s->text + s->ent[seq % HIST_MAX].pos % TEXT_SIZE;
}

/* Updates are ordered so that a crash at any point leaves a valid ring. */
static bool store(Shared *s, const char *cmd, size_t len)
{
    if (!len || len > HIST_LINE_MAX || memchr(cmd, '\0', len))
        return false;
    if (s->next > s->first) {
        size_t n;
        const char *last = entry(s, s->next - 1, &n);
        if (n == len && memcmp(last, cmd, n) == 0)
            return false;
    }
    uint64_t pos = s->head;
    if (pos % TEXT_SIZE + len > TEXT_SIZE)      /* keep entries contiguous */
        pos += TEXT_SIZE - pos % TEXT_SIZE;
    while (s->first < s->next &&
           (s->next - s->first >= HIST_MAX || pos + len - s->ent[s->first % HIST_MAX].pos > TEXT_SIZE))
        s->first++;
    memcpy(s->text + pos % TEXT_SIZE, cmd, len);
    s->ent[s->next % HIST_MAX].pos = pos;
    s->ent[s->next % HIST_MAX].len = (uint32_t)len;
    s->head = pos + len;
    s->next++;
    return true;
}

/* ---- file ------------------------------------------------------------- */

/* Open and flock the file, retrying if it was replaced in the meantime. */
static int open_locked(const char *path)
{
    for (int i = 0; i < 100; i++) {
        int fd = open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (fd < 0)
            return -1;
        struct stat a, b;
        if (flock(fd, LOCK_EX) == 0 && fstat(fd, &a) == 0 && stat(path, &b) == 0 &&
            a.st_ino == b.st_ino && a.st_dev == b.st_dev)
            return fd;
        close(fd);
    }
    return -1;
}

static uint64_t count_lines(const Buf *b)
{
    uint64_t n = 0;
    for (size_t i = 0; i < b->len; i++)
        n += b->s[i] == '\n';
    return n;
}

/* Rewrite the file with only its last HIST_MAX lines. Caller holds the lock. */
static void compact(History *h)
{
    int fd = open_locked(h->path);
    if (fd < 0)
        return;
    Buf all = {0};
    if (read_file(h->path, &all)) {
        uint64_t lines = count_lines(&all);
        size_t off = 0;
        for (uint64_t drop = lines > HIST_MAX ? lines - HIST_MAX : 0; drop; drop--)
            off = (size_t)((char *)memchr(all.s + off, '\n', all.len - off) - all.s) + 1;
        if (off) {
            Buf tmp = {0};
            buf_printf(&tmp, "%s.%d.tmp", h->path, (int)getpid());
            int out = open(tmp.s, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (out >= 0) {
                bool good = write_all(out, all.s + off, all.len - off);
                good = close(out) == 0 && good;
                if (!good || rename(tmp.s, h->path) != 0)
                    unlink(tmp.s);
                else
                    lines = HIST_MAX;
            }
            buf_free(&tmp);
        }
        h->s->file_lines = lines;
    }
    buf_free(&all);
    close(fd);
}

static void load(History *h)
{
    Buf all = {0};
    if (!read_file(h->path, &all)) {
        buf_free(&all);
        return;
    }
    h->s->file_lines = count_lines(&all);
    for (size_t i = 0; i < all.len;) {
        char *nl = memchr(all.s + i, '\n', all.len - i);
        size_t end = nl ? (size_t)(nl - all.s) : all.len;
        for (size_t k = i; k < end; k++)
            if (all.s[k] == NL_CODE)
                all.s[k] = '\n';
        store(h->s, all.s + i, end - i);
        i = end + 1;
    }
    buf_free(&all);
}

static void append(History *h, const char *cmd, size_t len)
{
    int fd = open_locked(h->path);
    if (fd < 0)
        return;
    Buf line = {0};
    buf_add(&line, cmd, len);
    for (size_t i = 0; i < line.len; i++)
        if (line.s[i] == '\n')
            line.s[i] = NL_CODE;
    buf_addc(&line, '\n');
    if (write_all(fd, line.s, line.len))
        h->s->file_lines++;
    buf_free(&line);
    close(fd);
}

/* ---- interface -------------------------------------------------------- */

History *hist_open(const char *path)
{
    Shared *s = mmap(NULL, sizeof *s, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (s == MAP_FAILED)
        return NULL;
    if (sem_init(&s->lock, 1, 1) != 0) {
        munmap(s, sizeof *s);
        return NULL;
    }
    History *h = xcalloc(1, sizeof *h);
    h->s = s;
    h->path = path ? xstrdup(path) : NULL;
    if (path) {
        lock(s);
        load(h);
        if (s->file_lines > HIST_MAX)
            compact(h);
        unlock(s);
    }
    return h;
}

void hist_close(History *h)
{
    if (!h)
        return;
    if (h->path) {
        lock(h->s);
        if (h->s->file_lines > HIST_MAX)
            compact(h);
        unlock(h->s);
    }
    munmap(h->s, sizeof *h->s);
    free(h->path);
    free(h);
}

void hist_add(History *h, const char *cmd)
{
    size_t len = strlen(cmd);
    while (len && (cmd[len - 1] == '\n' || cmd[len - 1] == ' '))
        len--;
    lock(h->s);
    if (store(h->s, cmd, len) && h->path) {
        append(h, cmd, len);
        if (h->s->file_lines > HIST_MAX + 1000)
            compact(h);
    }
    unlock(h->s);
}

void hist_clear(History *h)
{
    lock(h->s);
    h->s->first = h->s->next;
    if (h->path) {
        int fd = open_locked(h->path);
        if (fd >= 0) {
            if (ftruncate(fd, 0) == 0)
                h->s->file_lines = 0;
            close(fd);
        }
    }
    unlock(h->s);
}

void hist_range(History *h, uint64_t *first, uint64_t *next)
{
    lock(h->s);
    *first = h->s->first;
    *next = h->s->next;
    unlock(h->s);
}

char *hist_get(History *h, uint64_t seq)
{
    char *r = NULL;
    lock(h->s);
    if (seq >= h->s->first && seq < h->s->next) {
        size_t len;
        const char *p = entry(h->s, seq, &len);
        r = xstrndup(p, len);
    }
    unlock(h->s);
    return r;
}

/* ---- search ----------------------------------------------------------- */

/*
 * Suffix automaton of the search term. It recognises every substring of the
 * term, so the longest common substring with a command of length n is found in
 * a single O(n) scan instead of the usual O(n * m) table.
 */
typedef struct { uint32_t sym; int to, next; } Edge;
typedef struct { int len, link, edges; } State;
typedef struct { State *st; Edge *ed; int ns, ne, last; } Sam;

static int sam_go(const Sam *a, int s, uint32_t sym)
{
    for (int e = a->st[s].edges; e >= 0; e = a->ed[e].next)
        if (a->ed[e].sym == sym)
            return e;
    return -1;
}

static void sam_edge(Sam *a, int s, uint32_t sym, int to)
{
    a->ed[a->ne] = (Edge){sym, to, a->st[s].edges};
    a->st[s].edges = a->ne++;
}

static void sam_add(Sam *a, uint32_t sym)
{
    int cur = a->ns++, p = a->last;
    a->st[cur] = (State){a->st[p].len + 1, 0, -1};
    while (p >= 0 && sam_go(a, p, sym) < 0) {
        sam_edge(a, p, sym, cur);
        p = a->st[p].link;
    }
    if (p >= 0) {
        int q = a->ed[sam_go(a, p, sym)].to;
        if (a->st[q].len == a->st[p].len + 1) {
            a->st[cur].link = q;
        } else {
            int c = a->ns++;
            a->st[c] = (State){a->st[p].len + 1, a->st[q].link, -1};
            for (int e = a->st[q].edges; e >= 0; e = a->ed[e].next)
                sam_edge(a, c, a->ed[e].sym, a->ed[e].to);
            for (int e; p >= 0 && (e = sam_go(a, p, sym)) >= 0 && a->ed[e].to == q; p = a->st[p].link)
                a->ed[e].to = c;
            a->st[q].link = a->st[cur].link = c;
        }
    }
    a->last = cur;
}

static int sam_lcs(const Sam *a, const char *s, size_t n)
{
    int state = 0, len = 0, best = 0;
    for (size_t i = 0; i < n;) {
        uint32_t c;
        i += (size_t)utf8_decode(s + i, n - i, &c);
        int e;
        while ((e = sam_go(a, state, c)) < 0 && state) {
            state = a->st[state].link;
            len = a->st[state].len;
        }
        if (e >= 0) {
            state = a->ed[e].to;
            len++;
        } else {
            len = 0;
        }
        if (len > best)
            best = len;
    }
    return best;
}

/* Set of result strings, so that duplicates are dropped in constant time. */
typedef struct { int *slot; size_t cap; } Seen;

static bool seen_before(Seen *seen, const StrVec *v, const char *s, size_t n)
{
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < n; i++)
        hash = (hash ^ (unsigned char)s[i]) * 16777619u;
    for (size_t i = hash % seen->cap;; i = (i + 1) % seen->cap) {
        if (seen->slot[i] < 0) {
            seen->slot[i] = (int)v->n;
            return false;
        }
        const char *old = v->v[seen->slot[i]];
        if (strlen(old) == n && memcmp(old, s, n) == 0)
            return true;
    }
}

size_t hist_search(History *h, const char *term, StrVec *out)
{
    size_t n = strlen(term);
    if (!n)
        return 0;
    if (n > 1024)
        n = 1024;
    Sam a = {.st = xmalloc((2 * n + 2) * sizeof(State)), .ns = 1};
    a.ed = xmalloc((4 * n + 4) * sizeof(Edge));   /* at most 3n-4 live edges */
    a.st[0] = (State){0, -1, -1};
    for (size_t i = 0; i < n;) {
        uint32_t c;
        i += (size_t)utf8_decode(term + i, n - i, &c);
        sam_add(&a, c);
    }
    Seen seen = {.cap = 2 * HIST_MAX + 1};
    seen.slot = xmalloc(seen.cap * sizeof *seen.slot);
    memset(seen.slot, 0xFF, seen.cap * sizeof *seen.slot);
    int best = 2;               /* a match must be longer than two characters */
    Shared *s = h->s;
    lock(s);
    for (uint64_t seq = s->next; seq-- > s->first;) {
        size_t len;
        const char *cmd = entry(s, seq, &len);
        if (len == strlen(term) && memcmp(cmd, term, len) == 0) {
            sv_free(out);
            sv_push(out, xstrndup(cmd, len));
            break;
        }
        int l = sam_lcs(&a, cmd, len);
        if (l < best || l <= 2)
            continue;
        if (l > best) {
            sv_free(out);
            memset(seen.slot, 0xFF, seen.cap * sizeof *seen.slot);
            best = l;
        }
        if (!seen_before(&seen, out, cmd, len))
            sv_push(out, xstrndup(cmd, len));
    }
    unlock(s);
    free(seen.slot);
    free(a.st);
    free(a.ed);
    return out->n;
}
