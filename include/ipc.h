#ifndef IPC_H
#define IPC_H
#include <semaphore.h>
#include <mqueue.h>
#include <stdint.h>
#include <sys/types.h>
#include "ticket.h"
#define STOCK TICKET_SEAT_COUNT
#define TICKET_LEG_COUNT 6u /* 7 stations, 6 legs between them */
/*
 * Order slots. Every active order holds at least one seat-leg nobody else
 * holds, so at most TRAIN x SEAT x LEG orders are active at once. With more
 * slots than that, a cancelled slot is always free for reuse once every slot
 * has been used, and booking never runs out of room.
 */
#define ORDER_SLOTS 16384u
#define ACTIVE_MAX (TICKET_TRAIN_COUNT * STOCK * TICKET_LEG_COUNT)
_Static_assert(ORDER_SLOTS > ACTIVE_MAX, "ORDER_SLOTS must exceed the most active orders");
/* Journal events waiting for the order writer; BOOK/CANCEL answer BUSY when full. */
#define EVENT_RING 32768u
typedef struct {
    TicketOrder ticket;
    uint32_t account;
    uint8_t seat_index, legs;
} Order;
typedef struct {
    unsigned id, account;
    int cancel;
    TicketOrder ticket;
} Event;
/*
 * count: slots used so far (0..ORDER_SLOTS). next_id: last order ID handed out;
 * IDs only grow, and before slots are reused order N sits in orders[N-1].
 * cursor: where the search for a cancelled slot to reuse starts.
 * event_count / event_done: events recorded / written to the journal so far;
 * event N lives in events[N % EVENT_RING].
 */
typedef struct {
    sem_t lock;
    uint32_t date;
    uint8_t seats[TICKET_TRAIN_COUNT][STOCK];
    unsigned count, next_id, cursor, event_count, event_done;
    Order orders[ORDER_SLOTS];
    Event events[EVENT_RING];
} Shared;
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
/* Newest orders first (by order ID), at most cap. account 0 = every account,
 * date 0 = every date. The caller must hold the lock. */
unsigned orders_newest(Order *out, unsigned cap, uint32_t account, uint32_t date);
#endif
