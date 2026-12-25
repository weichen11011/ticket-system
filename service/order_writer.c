#include "ipc.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/*
 * orders.log holds one event per line, oldest first, appended by the order writer:
 *
 *   BOOK|CANCEL id account date train from to car row seat
 *
 * At startup journal_open() replays the file into shared memory, so seats,
 * orders and the next order ID survive a restart. ticket_replay() holds the
 * rules every line has to follow.
 */

#define WRITE_BATCH 256u
#define LINE_MAX_LEN 96u
#define ORPHAN_IDLE_MS 300u
#define LOCK_WAIT_MS 3000u

void publish(Event e)
{
    if (mq_send(queue, (char *)&e, sizeof e, 0) < 0 && errno != EAGAIN)
        perror("mq notification");
}

static void fail(JournalStats *st, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(st->error, sizeof st->error, fmt, ap);
    va_end(ap);
}

/* Digits only: no sign, no spaces, nothing past 32 bits. */
static int parse_u32(const char *s, uint32_t *out)
{
    if (!*s)
        return -1;
    uint64_t v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (unsigned)(*s - '0');
        if (v > UINT32_MAX)
            return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

/* Splits one line (newline already removed) on single spaces into an Event. */
static int parse_line(char *line, Event *e)
{
    enum { FIELDS = 10 };
    char *field[FIELDS];
    unsigned n = 0;
    for (char *p = line;;) {
        if (n == FIELDS)
            return -1;
        field[n++] = p;
        char *sp = strchr(p, ' ');
        if (!sp)
            break;
        *sp = '\0';
        p = sp + 1;
    }
    if (n != FIELDS)
        return -1;
    int cancel;
    if (!strcmp(field[0], "BOOK"))
        cancel = 0;
    else if (!strcmp(field[0], "CANCEL"))
        cancel = 1;
    else
        return -1;
    uint32_t v[8];
    for (unsigned i = 0; i < 8; i++)
        if (parse_u32(field[i + 1], &v[i]) < 0)
            return -1;
    if (strlen(field[9]) != 1 || v[6] > UINT8_MAX || v[7] > UINT8_MAX)
        return -1;
    *e = (Event){.id = v[0],
                 .account = v[1],
                 .cancel = cancel,
                 .ticket = {.order_id = v[0],
                            .date = v[2],
                            .train_id = v[3],
                            .from = v[4],
                            .to = v[5],
                            .state = cancel ? ORDER_CANCELLED : ORDER_ACTIVE,
                            .seat = {(uint8_t)v[6], (uint8_t)v[7], field[9][0], 1}}};
    return 0;
}

static int format_line(char *buf, size_t cap, const Event *e)
{
    return snprintf(buf, cap, "%s %u %u %u %u %u %u %u %u %c\n", e->cancel ? "CANCEL" : "BOOK",
                    e->id, e->account, e->ticket.date, e->ticket.train_id, e->ticket.from,
                    e->ticket.to, e->ticket.seat.car, e->ticket.seat.row, e->ticket.seat.seat);
}

/*
 * A crash can leave the last line half written. Cut the file back to the end
 * of the last complete line; everything before it is replayed as usual.
 */
static int trim_partial_tail(int fd, JournalStats *st)
{
    struct stat sb;
    if (fstat(fd, &sb) < 0)
        return -1;
    off_t end = sb.st_size;
    char buf[4096];
    while (end > 0) {
        off_t start = end > (off_t)sizeof buf ? end - (off_t)sizeof buf : 0;
        ssize_t n = pread(fd, buf, (size_t)(end - start), start);
        if (n != end - start)
            return -1;
        ssize_t i = n;
        while (i > 0 && buf[i - 1] != '\n')
            i--;
        if (i > 0) {
            end = start + i;
            break;
        }
        end = start;
    }
    if (end == sb.st_size)
        return 0;
    if (ftruncate(fd, end) < 0 || fdatasync(fd) < 0)
        return -1;
    st->trimmed = (unsigned long)(sb.st_size - end);
    return 0;
}

int journal_repair(int fd)
{
    JournalStats st;
    memset(&st, 0, sizeof st);
    return trim_partial_tail(fd, &st);
}

static int replay(int fd, const char *path, JournalStats *st)
{
    int copy = dup(fd);
    FILE *f = copy < 0 ? NULL : fdopen(copy, "r");
    if (!f) {
        if (copy >= 0)
            close(copy);
        fail(st, "%s: %s", path, strerror(errno));
        return -1;
    }
    rewind(f);
    char line[LINE_MAX_LEN + 2];
    uint32_t max_id = 0;
    int rc = 0;
    while (fgets(line, sizeof line, f)) {
        st->lines++;
        size_t len = strlen(line);
        if (len == 0 || line[len - 1] != '\n') { /* len 0: the line starts with a NUL byte */
            fail(st, "%s:%u: %s", path, st->lines, len ? "line too long" : "malformed line");
            rc = -1;
            break;
        }
        line[len - 1] = '\0';
        Event e;
        if (parse_line(line, &e) < 0) {
            fail(st, "%s:%u: malformed line", path, st->lines);
            rc = -1;
            break;
        }
        const char *why = "invalid event";
        int r = ticket_replay(&e, &max_id, &why);
        if (r < 0) {
            fail(st, "%s:%u: %s", path, st->lines, why);
            rc = -1;
            break;
        }
        if (r == 0)
            st->applied++;
        else
            st->skipped++;
    }
    if (!rc && ferror(f)) {
        fail(st, "%s: read error", path);
        rc = -1;
    }
    fclose(f);
    if (rc)
        return -1;
    shared->next_id = max_id;
    const char *why = "";
    if (ticket_check(&why) < 0) {
        fail(st, "%s: replayed state is inconsistent: %s", path, why);
        return -1;
    }
    st->active = ticket_active_orders();
    return 0;
}

int journal_open(const char *path, int reset, JournalStats *st)
{
    JournalStats unused;
    if (!st)
        st = &unused;
    memset(st, 0, sizeof *st);
    if (!shared) {
        fail(st, "shared memory is not initialised");
        return -1;
    }
    int fd = open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) {
        fail(st, "%s: %s", path, strerror(errno));
        return -1;
    }
    /* One server per journal: a second one would interleave its lines with ours. */
    /* A crashed server's writer may still be finishing its last lines: wait a little. */
    int locked;
    struct timespec pause = {0, 20000000};
    for (unsigned waited = 0; (locked = flock(fd, LOCK_EX | LOCK_NB)) < 0 && errno == EWOULDBLOCK &&
                              waited < LOCK_WAIT_MS;
         waited += 20)
        nanosleep(&pause, NULL);
    if (locked < 0) {
        if (errno == EWOULDBLOCK)
            fail(st, "%s is in use by another server", path);
        else
            fail(st, "%s: lock failed: %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    int rc;
    if (reset) {
        rc = ftruncate(fd, 0) == 0 && fdatasync(fd) == 0 ? 0 : -1;
        if (rc)
            fail(st, "%s: cannot clear: %s", path, strerror(errno));
    } else {
        rc = trim_partial_tail(fd, st);
        if (rc)
            fail(st, "%s: cannot repair the last line: %s", path, strerror(errno));
        else
            rc = replay(fd, path, st);
    }
    if (rc) {
        close(fd);
        return -1;
    }
    return fd;
}

static int write_all(int fd, const char *buf, size_t len)
{
    while (len) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/*
 * Copies up to WRITE_BATCH events out of the ring under the lock, writes and
 * syncs them without it, and only then marks them done, so a writer that dies
 * part way leaves its unwritten events in the ring for the next writer. The
 * worst case is a batch written twice, which replay applies once.
 */
static int drain(int fd, unsigned *cursor)
{
    static Event batch[WRITE_BATCH];
    static char text[WRITE_BATCH * LINE_MAX_LEN];
    for (;;) {
        if (tx_lock())
            return errno == ETIMEDOUT ? 0 : -1;
        shared->event_done = *cursor;
        unsigned n = shared->event_count - *cursor;
        if (n > WRITE_BATCH)
            n = WRITE_BATCH;
        for (unsigned i = 0; i < n; i++)
            batch[i] = shared->events[(*cursor + i) % EVENT_RING];
        tx_unlock();
        if (!n)
            return 0;
        size_t len = 0;
        for (unsigned i = 0; i < n; i++) {
            int w = format_line(text + len, sizeof text - len, &batch[i]);
            if (w < 0 || (size_t)w >= sizeof text - len)
                return -1;
            len += (size_t)w;
        }
        if (write_all(fd, text, len) < 0 || fdatasync(fd) < 0)
            return -1;
        *cursor += n;
    }
}

pid_t writer_start(int fd)
{
    if (fd < 0 || !shared)
        return -1;
    pid_t parent = getpid();
    pid_t p = fork();
    if (p != 0)
        return p;
    Event e;
    struct timespec delay = {0, 1000000};
    unsigned cursor = shared->event_done; /* a restarted writer picks up where the last stopped */
    unsigned idle_ms = 0, seen = shared->event_count;
    int failed = 0;
    for (;;) {
        /* The Master is gone: its Workers got SIGTERM and stop taking requests.
         * Keep writing until no new event has come for ORPHAN_IDLE_MS, then exit,
         * which also releases the journal lock for the next server. */
        if (getppid() != parent) {
            if (drain(fd, &cursor) < 0) {
                failed = 1;
                break;
            }
            unsigned now = shared->event_count;
            if (now != seen || cursor != now) {
                seen = now;
                idle_ms = 0;
            } else if (++idle_ms >= ORPHAN_IDLE_MS) {
                break;
            }
            nanosleep(&delay, NULL);
            continue;
        }
        ssize_t n = mq_receive(queue, (char *)&e, sizeof e, NULL);
        if (n < 0 && errno != EAGAIN && errno != EINTR) {
            failed = 1;
            break;
        }
        if (drain(fd, &cursor) < 0) {
            failed = 1;
            break;
        }
        if (n >= 0 && !e.id) { /* stop request: everything recorded so far must be on disk */
            for (int tries = 0; tries < 100 && cursor != shared->event_count; tries++)
                if (drain(fd, &cursor) < 0)
                    break;
            if (cursor != shared->event_count || tx_lock())
                failed = 1;
            else {
                shared->event_done = cursor;
                tx_unlock();
            }
            break;
        }
        if (n < 0)
            nanosleep(&delay, NULL);
    }
    _exit(failed);
}

int writer_stop(pid_t p)
{
    if (p <= 0)
        return -1;
    Event e = {0};
    struct timespec d = {0, 10000000};
    int status;
    for (int i = 0; i < 500; i++) {
        if (waitpid(p, &status, WNOHANG) != 0)
            return -1;
        if (mq_send(queue, (char *)&e, sizeof e, 0) == 0) {
            for (int j = 0; j < 500; j++) {
                pid_t r = waitpid(p, &status, WNOHANG);
                if (r == p)
                    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
                if (r < 0)
                    return -1;
                nanosleep(&d, NULL);
            }
            return -1;
        }
        if (errno != EAGAIN && errno != EINTR)
            return -1;
        nanosleep(&d, NULL);
    }
    return -1;
}
