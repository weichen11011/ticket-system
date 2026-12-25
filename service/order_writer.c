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
 *   BOOK|CANCEL id account date train from to car row seat [k/n]
 *
 * k/n marks seat k of an n-seat BOOK (n >= 2). Its n lines are consecutive,
 * and replay applies them only once all n are there: a crash cannot restore
 * half of an all-or-nothing BOOK.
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
    enum { FIELDS = 10, MAX_FIELDS = 11 };
    char *field[MAX_FIELDS];
    unsigned n = 0;
    for (char *p = line;;) {
        if (n == MAX_FIELDS)
            return -1;
        field[n++] = p;
        char *sp = strchr(p, ' ');
        if (!sp)
            break;
        *sp = '\0';
        p = sp + 1;
    }
    if (n != FIELDS && n != MAX_FIELDS)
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
    if (n == MAX_FIELDS) {
        const char *k = field[10];
        if (cancel || strlen(k) != 3 || k[1] != '/' || k[0] < '1' || k[0] > '9' || k[2] < '2' ||
            k[2] > '9' || k[0] > k[2])
            return -1;
        e->part = (uint8_t)(k[0] - '0');
        e->parts = (uint8_t)(k[2] - '0');
    }
    return 0;
}

static int format_line(char *buf, size_t cap, const Event *e)
{
    char part[16] = "";
    if (e->parts > 1)
        snprintf(part, sizeof part, " %u/%u", e->part, e->parts);
    return snprintf(buf, cap, "%s %u %u %u %u %u %u %u %u %c%s\n", e->cancel ? "CANCEL" : "BOOK",
                    e->id, e->account, e->ticket.date, e->ticket.train_id, e->ticket.from,
                    e->ticket.to, e->ticket.seat.car, e->ticket.seat.row, e->ticket.seat.seat,
                    part);
}

/* Line k + 1 of the multi-seat BOOK whose first k lines are in group. */
static int continues(const Event *group, unsigned k, const Event *e)
{
    const Event *last = &group[k - 1];
    return !e->cancel && e->parts == group[0].parts && e->part == k + 1 && e->id == last->id + 1 &&
           e->account == last->account && e->ticket.date == last->ticket.date &&
           e->ticket.train_id == last->ticket.train_id && e->ticket.from == last->ticket.from &&
           e->ticket.to == last->ticket.to;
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

/* Applies one event, or reports line `lineno` as the reason for refusing. */
static int apply(const Event *e, unsigned lineno, uint32_t *max_id, const char *path,
                 JournalStats *st)
{
    const char *why = "invalid event";
    int r = ticket_replay(e, max_id, &why);
    if (r < 0) {
        fail(st, "%s:%u: %s", path, lineno, why);
        return -1;
    }
    if (r == 0)
        st->applied++;
    else
        st->skipped++;
    return 0;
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
    /* Lines of a multi-seat BOOK wait here until all of them have been read. */
    Event group[TICKET_QTY_MAX];
    unsigned group_lines[TICKET_QTY_MAX], grouped = 0;
    off_t offset = 0, group_offset = 0;
    int rc = 0;
    while (rc == 0 && fgets(line, sizeof line, f)) {
        st->lines++;
        size_t len = strlen(line);
        if (len == 0 || line[len - 1] != '\n') { /* len 0: the line starts with a NUL byte */
            fail(st, "%s:%u: %s", path, st->lines, len ? "line too long" : "malformed line");
            rc = -1;
            break;
        }
        off_t line_offset = offset;
        offset += (off_t)len;
        line[len - 1] = '\0';
        Event e;
        if (parse_line(line, &e) < 0) {
            fail(st, "%s:%u: malformed line", path, st->lines);
            rc = -1;
            break;
        }
        if (grouped) {
            if (continues(group, grouped, &e)) {
                group[grouped] = e;
                group_lines[grouped++] = st->lines;
                if (grouped == group[0].parts) {
                    for (unsigned k = 0; k < grouped && rc == 0; k++)
                        rc = apply(&group[k], group_lines[k], &max_id, path, st);
                    grouped = 0;
                }
                continue;
            }
            /* The writer died part way through this BOOK and wrote it again
             * later: drop the incomplete copy. */
            st->dropped += grouped;
            grouped = 0;
        }
        if (e.parts > 1) {
            if (e.part != 1) {
                fail(st, "%s:%u: seat %u/%u of a BOOK without its first seat", path, st->lines,
                     e.part, e.parts);
                rc = -1;
                break;
            }
            group[0] = e;
            group_lines[0] = st->lines;
            group_offset = line_offset;
            grouped = 1;
            continue;
        }
        rc = apply(&e, st->lines, &max_id, path, st);
    }
    if (!rc && ferror(f)) {
        fail(st, "%s: read error", path);
        rc = -1;
    }
    fclose(f);
    if (rc)
        return -1;
    if (grouped) {
        /* Like a half-written line: cut the unfinished BOOK off the end, so
         * new lines are not appended after it. */
        if (ftruncate(fd, group_offset) < 0 || fdatasync(fd) < 0) {
            fail(st, "%s: cannot cut an unfinished BOOK: %s", path, strerror(errno));
            return -1;
        }
        st->dropped += grouped;
    }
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
        /* Keep each multi-seat BOOK inside one write(): a batch cut short by
         * WRITE_BATCH stops before the BOOK that would not fit. BOOK records
         * all its seats under one lock, so a batch cut by event_count holds
         * every seat already. */
        if (n == WRITE_BATCH && batch[n - 1].parts > 1 && batch[n - 1].part < batch[n - 1].parts)
            n -= batch[n - 1].part;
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
