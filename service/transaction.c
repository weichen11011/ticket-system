#include "ipc.h"
#include <time.h>
#include <errno.h>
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
        r = sem_timedwait(&shared->lock, &t);
    } while (r < 0 && errno == EINTR);
    return r;
}
void tx_unlock(void)
{
    sem_post(&shared->lock);
}
