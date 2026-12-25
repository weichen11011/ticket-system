#include "ipc.h"
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <dirent.h>
#include <limits.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
Shared *shared;
mqd_t queue = (mqd_t)-1;
static char sn[64], qn[64];
int ipc_init(void)
{
    return ipc_init_date(TICKET_DEFAULT_DATE);
}
/*
 * Names are /ticket_shm_<master pid> and /ticket_mq_<master pid>. A server
 * killed with SIGKILL never unlinks them; remove those whose Master is gone.
 * Processes still mapping them keep their copy until they exit.
 */
static void remove_stale(const char *dir, const char *prefix, int queue_name)
{
    DIR *d = opendir(dir);
    if (!d)
        return;
    size_t len = strlen(prefix);
    for (struct dirent *e; (e = readdir(d));) {
        if (strncmp(e->d_name, prefix, len))
            continue;
        char *end;
        long pid = strtol(e->d_name + len, &end, 10);
        if (*end || pid <= 0 || pid == (long)getpid())
            continue;
        if (kill((pid_t)pid, 0) == 0 || errno != ESRCH)
            continue; /* still running, or not ours to judge */
        char name[NAME_MAX + 2];
        snprintf(name, sizeof name, "/%s", e->d_name);
        if (queue_name)
            mq_unlink(name);
        else
            shm_unlink(name);
    }
    closedir(d);
}
void ipc_remove_stale(void)
{
    remove_stale("/dev/shm", "ticket_shm_", 0);
    remove_stale("/dev/mqueue", "ticket_mq_", 1);
}
int ipc_init_date(uint32_t date)
{
    if (!ticket_date_valid(date) || shared)
        return -1;
    snprintf(sn, sizeof sn, "/ticket_shm_%ld", (long)getpid());
    snprintf(qn, sizeof qn, "/ticket_mq_%ld", (long)getpid());
    int fd = shm_open(sn, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, sizeof(Shared)) < 0) {
        close(fd);
        shm_unlink(sn);
        return -1;
    }
    shared = mmap(NULL, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (shared == MAP_FAILED) {
        shared = NULL;
        shm_unlink(sn);
        return -1;
    }
    /* Process-shared and robust: see transaction.c. */
    pthread_mutexattr_t attr;
    int have_attr = pthread_mutexattr_init(&attr) == 0;
    int ok = have_attr && pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED) == 0 &&
             pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST) == 0 &&
             pthread_mutex_init(&shared->lock, &attr) == 0;
    if (have_attr)
        pthread_mutexattr_destroy(&attr);
    if (!ok) {
        munmap(shared, sizeof *shared);
        shared = NULL;
        shm_unlink(sn);
        return -1;
    }
    shared->date = date;
    struct mq_attr a = {.mq_maxmsg = 10, .mq_msgsize = sizeof(Event)};
    queue = mq_open(qn, O_CREAT | O_EXCL | O_RDWR | O_NONBLOCK, 0600, &a);
    if (queue == (mqd_t)-1) {
        ipc_cleanup();
        return -1;
    }
    return 0;
}
void ipc_cleanup(void)
{
    if (queue != (mqd_t)-1) {
        mq_close(queue);
        mq_unlink(qn);
        queue = (mqd_t)-1;
    }
    if (shared) {
        pthread_mutex_destroy(&shared->lock);
        munmap(shared, sizeof *shared);
        shared = NULL;
        shm_unlink(sn);
    }
}
