#ifndef IPC_H
#define IPC_H
#include <semaphore.h>
#include <mqueue.h>
#include <stdint.h>
#include <sys/types.h>
#define CAP 4096
#define STOCK 50
typedef struct { uint32_t id, account; int active; } Order;
typedef struct { sem_t lock; unsigned remaining, count; Order orders[CAP]; } Shared;
typedef struct { unsigned id, account; int cancel; } Event;
extern Shared *shared;
extern mqd_t queue;
int ipc_init(void);
void ipc_cleanup(void);
int tx_lock(void);
void tx_unlock(void);
pid_t writer_start(const char *path);
int writer_stop(pid_t pid);
void publish(Event e);
#endif
