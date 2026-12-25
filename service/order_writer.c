#include "ipc.h"
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <sys/wait.h>
#include <time.h>
void publish(Event e)
{
    if (mq_send(queue, (char *)&e, sizeof e, 0) < 0 && errno != EAGAIN)
        perror("mq notification");
}
static int drain(FILE *f, unsigned *cursor)
{
    for (;;) {
        if (tx_lock())
            return errno == ETIMEDOUT ? 0 : -1;
        shared->event_done =
            *cursor; /* everything before cursor is in the file: its ring slots may be reused */
        if (*cursor == shared->event_count) {
            tx_unlock();
            return 0;
        }
        Event e = shared->events[*cursor % EVENT_RING];
        tx_unlock();
        if (fprintf(f, "%s %u %u %u %u %u %u %u %u %c\n", e.cancel ? "CANCEL" : "BOOK", e.id,
                    e.account, e.ticket.date, e.ticket.train_id, e.ticket.from, e.ticket.to,
                    e.ticket.seat.car, e.ticket.seat.row, e.ticket.seat.seat) < 0 ||
            fflush(f) < 0)
            return -1;
        (*cursor)++;
    }
}
pid_t writer_start(const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f)
        return -1;
    pid_t p = fork();
    if (p != 0) {
        fclose(f);
        return p;
    }
    Event e;
    struct timespec delay = {0, 1000000};
    unsigned cursor = 0;
    int failed = 0;
    for (;;) {
        ssize_t n = mq_receive(queue, (char *)&e, sizeof e, NULL);
        if (n < 0 && errno != EAGAIN && errno != EINTR) {
            failed = 1;
            break;
        }
        if (drain(f, &cursor) < 0) {
            failed = 1;
            break;
        }
        if (n >= 0 && !e.id) {
            if (cursor != shared->event_count)
                failed = 1;
            break;
        }
        if (n < 0)
            nanosleep(&delay, NULL);
    }
    if (fclose(f))
        failed = 1;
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
