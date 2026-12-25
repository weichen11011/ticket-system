/*
 * Time of one ticket_book() with an empty order table and with one that has
 * 16,383 of its 16,384 slots used (the case README "Order table" describes).
 * No writer runs: the benchmark marks journal events as written itself.
 *
 *   make bench
 */
#include "ipc.h"
#include <assert.h>
#include <stdio.h>
#include <time.h>

#define D TICKET_DEFAULT_DATE
/* Every BOOK uses a new slot until all are used, so the empty-table case
 * stays short to keep the table near empty while it is measured. */
#define EMPTY_ROUNDS 500u
#define FULL_ROUNDS 20000u

static uint32_t id, remaining;
static TicketSeat seat;

static double now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

/* Mean microseconds per BOOK; each booked order is cancelled (untimed) so the
 * train never sells out and the table size stays the same. */
static double measure(unsigned rounds)
{
    double total = 0;
    for (unsigned i = 0; i < rounds; i++) {
        unsigned account = 2 + i % 1000;
        double t0 = now_us();
        TicketStatus s = ticket_book(account, D, 103, 1, 7, 1, 1, 0, &id, &seat, &remaining);
        total += now_us() - t0;
        assert(s == T_OK);
        assert(ticket_cancel(account, id, &remaining) == T_OK);
        shared->event_done = shared->event_count;
    }
    return total / rounds;
}

int main(void)
{
    assert(ipc_init() == 0);
    double empty = measure(EMPTY_ROUNDS);
    ipc_cleanup();

    assert(ipc_init() == 0);
    while (shared->count < ORDER_SLOTS - 1) {
        assert(ticket_book(1, D, 101, 1, 7, 1, 1, 0, &id, &seat, &remaining) == T_OK);
        assert(ticket_cancel(1, id, &remaining) == T_OK);
        shared->event_done = shared->event_count;
    }
    double full = measure(FULL_ROUNDS);
    ipc_cleanup();

    printf("ticket_book: near-empty table %.2f us (mean of %u), %u slots used %.2f us (mean of %u)\n",
           empty, EMPTY_ROUNDS, ORDER_SLOTS - 1, full, FULL_ROUNDS);
    return 0;
}
