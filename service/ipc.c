#include "ipc.h"
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdio.h>
Shared *shared;
mqd_t queue = (mqd_t)-1;
static char sn[64], qn[64];
int ipc_init(void)
{
    return ipc_init_date(TICKET_DEFAULT_DATE);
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
    if (sem_init(&shared->lock, 1, 1) < 0) {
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
        sem_destroy(&shared->lock);
        munmap(shared, sizeof *shared);
        shared = NULL;
        shm_unlink(sn);
    }
}
