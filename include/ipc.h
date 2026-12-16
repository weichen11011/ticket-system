#ifndef IPC_H
#define IPC_H
#include <semaphore.h>
#include <mqueue.h>
#include <stdint.h>
#include <sys/types.h>
#include "ticket.h"
#define CAP 4096
#define STOCK TICKET_SEAT_COUNT
typedef struct { TicketOrder ticket; uint32_t account; uint8_t seat_index,legs; } Order;
typedef struct { unsigned id,account; int cancel; TicketOrder ticket; } Event;
typedef struct { sem_t lock; uint32_t date; uint8_t seats[TICKET_TRAIN_COUNT][STOCK]; unsigned count,event_count; Order orders[CAP]; Event events[2*CAP]; } Shared;
extern Shared *shared;
extern mqd_t queue;
int ipc_init(void);
int ipc_init_date(uint32_t date);
void ipc_cleanup(void);
int tx_lock(void);
void tx_unlock(void);
pid_t writer_start(const char *path);
int writer_stop(pid_t pid);
void publish(Event e);
#endif
