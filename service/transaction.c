#include "ipc.h"
#include <errno.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

/*
 * One process-shared robust mutex guards the ticket state. When its owner
 * dies holding it, the next locker gets EOWNERDEAD: it rolls back the
 * transaction the owner left half done (ticket_recover()), marks the mutex
 * consistent and carries on, so a crashed Worker no longer stops the service.
 */
static int acquired(int r)
{
    if (r == 0)
        return 0;
    if (r == EOWNERDEAD) {
        ticket_recover();
        if (pthread_mutex_consistent(&shared->lock) != 0) {
            errno = ENOTRECOVERABLE;
            return -1;
        }
        shared->recoveries++;
        fprintf(stderr, "ticket lock: previous owner died; state recovered (pid=%ld)\n",
                (long)getpid());
        return 0;
    }
    /* EDEADLK: this thread already holds the lock. Treat it like any lock
     * held too long, so callers answer BUSY rather than deadlock. */
    errno = r == EDEADLK ? ETIMEDOUT : r;
    return -1;
}

int tx_lock(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_REALTIME, &t) < 0)
        return -1;
    t.tv_nsec += 20000000;
    if (t.tv_nsec >= 1000000000) {
        t.tv_sec++;
        t.tv_nsec -= 1000000000;
    }
    int r;
    do {
        r = pthread_mutex_timedlock(&shared->lock, &t);
    } while (r == EINTR);
    return acquired(r);
}

int tx_trylock(void)
{
    return acquired(pthread_mutex_trylock(&shared->lock));
}

void tx_unlock(void)
{
    pthread_mutex_unlock(&shared->lock);
}
