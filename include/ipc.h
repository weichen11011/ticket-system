#ifndef IPC_H
#define IPC_H
#include <pthread.h>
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
/* part / parts: seat k of n in one multi-seat BOOK (journaled as "k/n"),
 * 0 / 0 for a single-seat BOOK and for CANCEL. */
typedef struct {
    unsigned id, account;
    int cancel;
    TicketOrder ticket;
    uint8_t part, parts;
} Event;
/*
 * Undo record of the BOOK / CANCEL in progress. ticket.c fills it before it
 * changes anything; if the lock owner dies with active set, the next locker
 * restores the saved counters and slots (ticket_recover()) and rebuilds the
 * seat map from the active orders. The client never got OK for a rolled-back
 * transaction, and one that finished is kept: either way ORDER is right.
 */
/* Accounts are 1 .. TICKET_ACCOUNT_MAX (security.h: SEC_MAX_ACCOUNTS). */
#define TICKET_ACCOUNT_MAX 4096u
#define TX_SLOTS TICKET_QTY_MAX
typedef struct {
    unsigned active;
    unsigned count, next_id, cursor, event_count;
    unsigned saved; /* slots saved so far */
    unsigned slot[TX_SLOTS];
    Order old[TX_SLOTS];
} Undo;
/*
 * count: slots used so far (0..ORDER_SLOTS). next_id: last order ID handed out;
 * IDs only grow, and before slots are reused order N sits in orders[N-1].
 * cursor: where the search for a cancelled slot to reuse starts.
 * event_count / event_done: events recorded / written to the journal so far;
 * event N lives in events[N % EVENT_RING].
 */
typedef struct {
    pthread_mutex_t lock; /* process-shared, robust */
    Undo undo;
    unsigned recoveries; /* times a dead owner's transaction was recovered */
    uint32_t date;
    uint8_t seats[TICKET_TRAIN_COUNT][STOCK];
    unsigned count, next_id, cursor, event_count, event_done;
    Order orders[ORDER_SLOTS];
    Event events[EVENT_RING];
    /* Active orders per account and train on the sale date (about 136 KB).
     * Replaces scanning the order table on every BOOK; kept in step by BOOK,
     * CANCEL and replay, and rebuilt from the orders by ticket_recover(). */
    uint8_t booked[TICKET_ACCOUNT_MAX + 1][TICKET_TRAIN_COUNT];
} Shared;
extern Shared *shared;
extern mqd_t queue;
int ipc_init(void);
int ipc_init_date(uint32_t date);
void ipc_cleanup(void);
/* Unlinks the shared memory and queue of servers whose Master no longer runs. */
void ipc_remove_stale(void);
/* 0 on success. -1 with errno ETIMEDOUT after 20 ms (or if this thread
 * already holds it), or ENOTRECOVERABLE. Recovers a dead owner's state. */
int tx_lock(void);
/* Like tx_lock() but does not wait: -1 with errno EBUSY when held. */
int tx_trylock(void);
void tx_unlock(void);
/* Rolls back the transaction a dead lock owner left behind and rebuilds the
 * seat map. Called by tx_lock() on EOWNERDEAD, with the lock held. */
void ticket_recover(void);
/* Tests only: when nonzero, BOOK / CANCEL _exit(77) at that step while
 * holding the lock (steps 1-8 BOOK, 11-16 CANCEL). */
extern int ticket_fault_step;
/*
 * Order journal (orders.log). journal_open() runs after ipc_init_date() and
 * before any fork: it opens the file for appending and takes an exclusive
 * flock, so two servers cannot share one journal. With reset the file is
 * emptied; otherwise a half-written last line is cut off and the rest is
 * replayed into shared memory. Returns the descriptor for writer_start(), or
 * -1 with the reason in st->error. The lock lasts while any process holds
 * the descriptor.
 */
typedef struct {
    unsigned lines, applied, skipped, active;
    unsigned dropped;      /* lines of multi-seat BOOKs never written in full (dropped) */
    unsigned long trimmed; /* bytes of a half-written last line that were cut off */
    char error[256];
} JournalStats;
int journal_open(const char *path, int reset, JournalStats *st);
/* Cuts a half-written last line, as at startup; run before restarting a writer. */
int journal_repair(int journal_fd);
/* Forks the order writer. It appends from event_done onwards, so a restarted
 * writer continues where the previous one stopped. */
pid_t writer_start(int journal_fd);
int writer_stop(pid_t pid);
void publish(Event e);
/*
 * Applies one journal line to shared memory without recording a new event.
 * *max_id is the highest order ID seen so far (all dates). Returns 0 when the
 * event changed the state, 1 when it is skipped (a duplicate, or another sale
 * date), -1 when the journal is invalid, with the reason in *why.
 */
int ticket_replay(const Event *e, uint32_t *max_id, const char **why);
/* Rebuilds the seat masks from the active orders and compares them with
 * shared->seats. -1 (reason in *why) if two active orders overlap or the
 * masks differ. The caller must hold the lock or run before any fork. */
int ticket_check(const char **why);
unsigned ticket_active_orders(void);
/* Newest orders first (by order ID), at most cap. account 0 = every account,
 * date 0 = every date. The caller must hold the lock. */
unsigned orders_newest(Order *out, unsigned cap, uint32_t account, uint32_t date);
#endif
