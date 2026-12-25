#include "ipc.h"
#include <assert.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/wait.h>

#define D TICKET_DEFAULT_DATE
#define WORKER_COUNT 16u

static uint32_t id, remaining;
static TicketSeat seat;

static TicketStatus book(unsigned account, unsigned train,
                         unsigned from, unsigned to)
{
    return ticket_book(account, D, train, from, to, 1, 1, 0,
                       &id, &seat, &remaining);
}

/* Each scenario starts with an empty shared ticket state. */
static void fresh(void)
{
    ipc_cleanup();
    assert(ipc_init() == 0);
}

static void test_full_route_and_seat_order(void)
{
    fresh();
    for (unsigned i = 1; i <= STOCK; i++) {
        assert(book(i, 101, 1, 7) == T_OK);
        assert(seat.row == (i - 1) / 4 + 1 &&
               seat.seat == (char)('A' + (i - 1) % 4) && seat.car == 1);
    }
    assert(book(STOCK + 1, 101, 1, 7) == T_SOLD_OUT && remaining == 0);
    puts("full route and seat order PASS");
}

static void test_segment_reuse(void)
{
    fresh();
    for (unsigned i = 1; i <= STOCK; i++)
        assert(book(i, 101, 1, 4) == T_OK);
    for (unsigned i = STOCK + 1; i <= 2 * STOCK; i++)
        assert(book(i, 101, 4, 7) == T_OK);
    assert(book(2 * STOCK + 1, 101, 1, 7) == T_SOLD_OUT);
    puts("segment reuse PASS");
}

static void test_overlap_cancellation_direction_duplicate(void)
{
    fresh();
    assert(book(1, 101, 1, 4) == T_OK && seat.seat == 'A');
    unsigned first = id;
    assert(book(2, 101, 3, 5) == T_OK && seat.seat == 'B');
    assert(book(1, 101, 4, 7) == T_ALREADY_BOOKED);
    assert(book(1, 103, 1, 7) == T_OK);
    assert(ticket_cancel(99, first, &remaining) == T_NOT_OWNER);
    assert(ticket_cancel(1, first, &remaining) == T_OK && remaining == STOCK - 1);
    assert(ticket_cancel(1, first, &remaining) == T_NOT_OWNER);
    assert(book(3, 101, 1, 4) == T_OK && seat.seat == 'A');
    assert(book(4, 102, 7, 1) == T_OK);
    assert(book(5, 101, 7, 1) == T_INVALID_ROUTE);
    puts("overlap cancellation direction duplicate PASS");
}

static void test_order_history(void)
{
    for (unsigned i = 0; i < TICKET_ORDER_MAX + 1; i++) {
        assert(book(1, 101, 1, 7) == T_OK);
        assert(ticket_cancel(1, id, &remaining) == T_OK && remaining == STOCK);
    }
    TicketOrder orders[TICKET_ORDER_MAX];
    uint32_t count;
    assert(ticket_order(1, 0, orders, TICKET_ORDER_MAX, &count) == T_OK &&
           count == TICKET_ORDER_MAX && orders[0].order_id == TICKET_ORDER_MAX + 1);
}

static void test_date_and_class_validation(void)
{
    assert(ticket_query(20261225, 101, 1, 7, 1, &remaining) == T_NOT_FOUND);
    assert(ticket_query(D, 101, 1, 7, 2, &remaining) == T_NOT_SUPPORTED);
    assert(ticket_book(1, D, 101, 1, 7, 2, 1, 0, &id, &seat, &remaining) == T_NOT_SUPPORTED);
    assert(ticket_query(0, 101, 1, 7, 1, &remaining) == T_BAD_REQUEST);
}

static void test_timetable(void)
{
    TicketTrain trains[17];
    uint32_t count;
    assert(ticket_trains(0, 1, 7, trains, 17, &count) == T_OK &&
           count == 17 && trains[0].departure == 360 &&
           trains[0].arrival == 540 && trains[16].arrival == 1500);
    assert(ticket_trains(0, 7, 1, trains, 17, &count) == T_OK && trains[0].train_id == 102);
}

static void test_calendar_and_default_class(void)
{
    assert(!ticket_date_valid(20261332) && ticket_date_valid(20240229) &&
           !ticket_date_valid(20230229));
    assert(ticket_book(7, D, 101, 1, 7, 0, 1, 0, &id, &seat, &remaining) == T_OK);
}

static void test_lock_timeout(void)
{
    assert(tx_lock() == 0);
    assert(ticket_query(D, 101, 1, 7, 1, &remaining) == T_BUSY);
    tx_unlock();
}

static void test_history_dates_timetable_unsupported(void)
{
    fresh();
    test_order_history();
    test_date_and_class_validation();
    test_timetable();
    test_calendar_and_default_class();
    test_lock_timeout();
    puts("history dates timetable unsupported PASS");
}

/*
 * More book/cancel cycles than there are order slots: cancelled slots are
 * reused, IDs keep growing, an active order is never overwritten, and a full
 * journal ring answers BUSY without changing anything. No writer runs here,
 * so the test marks events as written itself.
 */
static void test_order_slot_reuse(void)
{
    fresh();
    assert(book(2, 103, 1, 7) == T_OK && id == 1);   /* stays active throughout */
    uint32_t last = id;
    for (unsigned i = 0; i < ORDER_SLOTS + 500; i++) {
        assert(book(1, 101, 1, 7) == T_OK && id == last + 1);
        last = id;
        assert(ticket_cancel(1, id, &remaining) == T_OK && remaining == STOCK);
        shared->event_done = shared->event_count;
    }
    assert(shared->count == ORDER_SLOTS && last == ORDER_SLOTS + 501);

    /* The active order kept its slot, its seat and its ID. */
    assert(shared->orders[0].ticket.order_id == 1 &&
           shared->orders[0].ticket.state == ORDER_ACTIVE);
    assert(ticket_query(D, 103, 1, 7, 1, &remaining) == T_OK && remaining == STOCK - 1);

    /* Orders in reused slots can still be found by ID. */
    assert(book(1, 101, 1, 7) == T_OK && id == last + 1 && id > ORDER_SLOTS);
    uint32_t reused = id;
    assert(ticket_order(1, 0, NULL, 0, &remaining) == T_OK);   /* cap 0 is allowed */
    TicketOrder list[TICKET_ORDER_MAX];
    uint32_t n = 0;
    assert(ticket_order(1, 0, list, TICKET_ORDER_MAX, &n) == T_OK && n == TICKET_ORDER_MAX);
    assert(list[0].order_id == reused && list[0].state == ORDER_ACTIVE);
    for (uint32_t i = 1; i < n; i++)
        assert(list[i].order_id == list[i - 1].order_id - 1 && list[i].state == ORDER_CANCELLED);
    assert(ticket_order(2, 0, list, TICKET_ORDER_MAX, &n) == T_OK && n == 1 && list[0].order_id == 1);

    /* Journal ring full: BOOK and CANCEL answer BUSY and change nothing. */
    shared->event_done = shared->event_count - EVENT_RING;
    unsigned next = shared->next_id;
    assert(book(3, 105, 1, 7) == T_BUSY && shared->next_id == next);
    assert(ticket_query(D, 105, 1, 7, 1, &remaining) == T_OK && remaining == STOCK);
    assert(ticket_cancel(1, reused, &remaining) == T_BUSY);
    shared->event_done = shared->event_count;
    assert(ticket_cancel(1, reused, &remaining) == T_OK);
    assert(ticket_cancel(2, 1, &remaining) == T_OK && remaining == STOCK);
    puts("order slot reuse PASS");
}

/* EOF on the gate releases all child processes to compete for seats. */
static void booking_child(unsigned index, int gate[2])
{
    close(gate[1]);
    char c;
    assert(read(gate[0], &c, 1) == 0);
    close(gate[0]);
    for (unsigned j = index; j < 2 * STOCK; j += WORKER_COUNT) {
        TicketStatus status;
        do {
            status = book(j + 1, 101, j < STOCK ? 1 : 4, j < STOCK ? 4 : 7);
        } while (status == T_BUSY);
        assert(status == T_OK);
    }
    _exit(0);
}

static void test_concurrent_booking_and_journal(void)
{
    fresh();
    JournalStats js;
    int journal = journal_open("orders.log", 1, &js);
    assert(journal >= 0);
    pid_t writer = writer_start(journal);
    assert(writer > 0);
    int gate[2];
    assert(pipe(gate) == 0);
    pid_t children[WORKER_COUNT];
    for (unsigned i = 0; i < WORKER_COUNT; i++) {
        children[i] = fork();
        assert(children[i] >= 0);
        if (children[i] == 0)
            booking_child(i, gate);
    }
    close(gate[0]);
    close(gate[1]);
    for (unsigned i = 0; i < WORKER_COUNT; i++) {
        int status;
        assert(waitpid(children[i], &status, 0) == children[i] &&
               WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    assert(shared->count == 2 * STOCK);
    for (unsigned leg = 1; leg <= 6; leg++) {
        assert(ticket_query(D, 101, leg, leg + 1, 1, &remaining) == T_OK && remaining == 0);
    }
    assert(book(2 * STOCK + 1, 101, 1, 7) == T_SOLD_OUT);
    assert(writer_stop(writer) == 0);
    close(journal);
    ipc_cleanup();
    puts("concurrent segment booking PASS");
}

/*
 * A child takes the lock and dies at a given step of BOOK or CANCEL. The next
 * locker gets EOWNERDEAD: a transaction cut short is rolled back, one that
 * finished (the last step comes after the commit) is kept, the seat map
 * matches the orders, and booking carries on with the next order ID.
 */
static int die_in(int step, int cancel, uint32_t order)
{
    pid_t p = fork();
    assert(p >= 0);
    if (p == 0) {
        ticket_fault_step = step;
        TicketStatus s = cancel ? ticket_cancel(1, order, &remaining) : book(2, 101, 1, 7);
        _exit(s == T_OK ? 0 : 1);
    }
    int status;
    assert(waitpid(p, &status, 0) == p && WIFEXITED(status));
    return WEXITSTATUS(status);
}

static void consistent(void)
{
    const char *why = "";
    assert(tx_lock() == 0);
    assert(ticket_check(&why) == 0);
    assert(!shared->undo.active);
    tx_unlock();
}

static void test_lock_owner_death(void)
{
    for (int step = 1; step <= 8; step++) {
        fresh();
        assert(book(1, 101, 1, 7) == T_OK);
        uint32_t first = id;
        assert(die_in(step, 0, 0) == 77);
        int kept = step == 8;
        assert(ticket_query(D, 101, 1, 7, 1, &remaining) == T_OK);   /* recovers here */
        assert(remaining == STOCK - 1 - kept);
        assert(shared->recoveries == 1);
        assert(shared->next_id == first + kept && shared->event_count == 1u + kept);
        assert(shared->count == 1u + kept);
        consistent();
        TicketOrder list[4];
        uint32_t n;
        assert(ticket_order(2, 0, list, 4, &n) == T_OK && n == (uint32_t)kept);
        assert(book(3, 101, 1, 7) == T_OK && id == first + kept + 1);
        assert(book(2, 101, 1, 7) == (kept ? T_ALREADY_BOOKED : T_OK));
        consistent();
    }
    for (int step = 11; step <= 16; step++) {
        fresh();
        assert(book(1, 101, 1, 7) == T_OK);
        uint32_t order = id;
        assert(die_in(step, 1, order) == 77);
        int kept = step == 16;
        assert(ticket_query(D, 101, 1, 7, 1, &remaining) == T_OK);
        assert(remaining == STOCK - 1 + kept && shared->recoveries == 1);
        assert(shared->event_count == 1u + kept);
        consistent();
        assert(ticket_cancel(1, order, &remaining) == (kept ? T_NOT_OWNER : T_OK));
        assert(remaining == (kept ? 0 : STOCK));
        consistent();
    }
    /* A dead owner outside any transaction (the writer, admin): nothing to undo. */
    fresh();
    assert(book(1, 101, 1, 7) == T_OK);
    pid_t p = fork();
    assert(p >= 0);
    if (p == 0) {
        assert(tx_lock() == 0);
        _exit(0);
    }
    assert(waitpid(p, NULL, 0) == p);
    assert(ticket_query(D, 101, 1, 7, 1, &remaining) == T_OK && remaining == STOCK - 1);
    assert(shared->recoveries == 1);
    consistent();
    puts("lock owner death at every step PASS");
}

/* Several seats in one BOOK: preference order, all or nothing, one booking
 * per account and train until every seat of it is cancelled. */
static void test_multi_seat(void)
{
    uint32_t ids[TICKET_QTY_MAX];
    TicketSeat seats[TICKET_QTY_MAX];
    fresh();
    assert(ticket_book(1, D, 101, 1, 7, 1, 3, 1, ids, seats, &remaining) == T_OK &&
           remaining == STOCK - 3);
    assert(seats[0].row == 1 && seats[0].seat == 'A' && seats[1].row == 1 && seats[1].seat == 'D' &&
           seats[2].row == 2 && seats[2].seat == 'A');
    assert(ids[1] == ids[0] + 1 && ids[2] == ids[0] + 2);
    assert(ticket_book(2, D, 101, 1, 7, 1, 2, 2, ids + 3, seats + 3, &remaining) == T_OK);
    assert(seats[3].seat == 'B' && seats[4].seat == 'C' && seats[3].row == 1);
    assert(book(1, 101, 2, 3) == T_ALREADY_BOOKED);

    /* Window seats run out: the rest come in seat order. 13A is a window
     * seat, 13B an aisle seat. */
    unsigned window_left = 0;
    for (unsigned i = 0; i < STOCK; i++)
        window_left += (i % 4 == 0 || i % 4 == 3);
    window_left -= 3;   /* 1A, 1D, 2A */
    assert(window_left == 22);
    uint32_t more[9];
    TicketSeat ms[9];
    unsigned account = 10;
    for (; window_left >= 9; window_left -= 9)
        assert(ticket_book(account++, D, 101, 1, 7, 1, 9, 1, more, ms, &remaining) == T_OK);
    assert(ticket_book(account++, D, 101, 1, 7, 1, 6, 1, more, ms, &remaining) == T_OK);
    assert(ms[3].row == 13 && ms[3].seat == 'A' && ms[4].seat != 'A' && ms[4].seat != 'D');

    /* All or nothing. */
    uint32_t left = remaining;
    assert(left == STOCK - 3 - 2 - 18 - 6);
    while (left >= 9) {
        assert(ticket_book(account++, D, 101, 1, 7, 1, 9, 0, more, ms, &remaining) == T_OK);
        left = remaining;
    }
    unsigned next = shared->next_id, events = shared->event_count;
    assert(ticket_book(account, D, 101, 1, 7, 1, left + 1, 0, more, ms, &remaining) == T_SOLD_OUT);
    assert(remaining == left && shared->next_id == next && shared->event_count == events &&
           more[0] == 0);
    const char *why = "";
    assert(ticket_check(&why) == 0);

    /* Cancel all three of account 1's seats before it can book 101 again. */
    for (unsigned k = 0; k < 3; k++) {
        assert(book(1, 101, 1, 7) == T_ALREADY_BOOKED);
        assert(ticket_cancel(1, ids[k], &remaining) == T_OK);
    }
    assert(ticket_book(1, D, 101, 1, 7, 1, 3, 0, ids, seats, &remaining) == T_OK);

    /* A full journal ring cannot take a 3-seat BOOK: BUSY, nothing changes. */
    shared->event_done = shared->event_count - EVENT_RING + 2;
    assert(ticket_book(account + 1, D, 103, 1, 7, 1, 3, 0, more, ms, &remaining) == T_BUSY);
    assert(ticket_query(D, 103, 1, 7, 1, &remaining) == T_OK && remaining == STOCK);
    shared->event_done = shared->event_count;
    assert(ticket_check(&why) == 0);
    puts("multi-seat booking and seat preference PASS");
}

/* Children book 1-4 seats at once on one train: every seat goes, none twice. */
static void test_concurrent_multi_seat(void)
{
    fresh();
    int gate[2];
    assert(pipe(gate) == 0);
    pid_t children[WORKER_COUNT];
    for (unsigned c = 0; c < WORKER_COUNT; c++) {
        children[c] = fork();
        assert(children[c] >= 0);
        if (children[c] == 0) {
            close(gate[1]);
            char ch;
            assert(read(gate[0], &ch, 1) == 0);
            uint32_t ids[4];
            TicketSeat seats[4];
            uint32_t left;
            for (unsigned j = 0; j < 8; j++) {
                unsigned account = 100 + c * 8 + j, qty = 1 + (c + j) % 4;
                TicketStatus st;
                do
                    st = ticket_book(account, D, 105, 1, 7, 1, qty, (c + j) % 3, ids, seats, &left);
                while (st == T_BUSY);
                assert(st == T_OK || st == T_SOLD_OUT);   /* a few hundred events: the ring never fills */
            }
            _exit(0);
        }
    }
    close(gate[0]);
    close(gate[1]);
    for (unsigned c = 0; c < WORKER_COUNT; c++) {
        int status;
        assert(waitpid(children[c], &status, 0) == children[c] && WIFEXITED(status) &&
               WEXITSTATUS(status) == 0);
    }
    const char *why = "";
    assert(ticket_check(&why) == 0);
    assert(ticket_active_orders() <= STOCK);
    assert(ticket_query(D, 105, 1, 7, 1, &remaining) == T_OK &&
           remaining == STOCK - ticket_active_orders());
    /* 128 requests for 1-4 seats want far more than 50, so some failed, and
     * one only fails when fewer seats are left than it asks for. */
    assert(remaining < 4);
    puts("concurrent multi-seat booking PASS");
}

/* The lock owner dies part way through a 3-seat BOOK: none of it is kept. */
static void test_multi_seat_owner_death(void)
{
    int steps[] = {1, 5, 7, 9, 8};
    for (unsigned n = 0; n < sizeof steps / sizeof steps[0]; n++) {
        fresh();
        pid_t p = fork();
        assert(p >= 0);
        if (p == 0) {
            uint32_t ids[3];
            TicketSeat seats[3];
            ticket_fault_step = steps[n];
            ticket_book(1, D, 101, 1, 7, 1, 3, 0, ids, seats, &remaining);
            _exit(0);
        }
        int status;
        assert(waitpid(p, &status, 0) == p && WIFEXITED(status) && WEXITSTATUS(status) == 77);
        int kept = steps[n] == 8;
        assert(ticket_query(D, 101, 1, 7, 1, &remaining) == T_OK);
        assert(remaining == STOCK - 3u * kept && shared->next_id == 3u * kept &&
               shared->event_count == 3u * kept && shared->count == 3u * kept);
        consistent();
        assert(book(1, 101, 1, 7) == (kept ? T_ALREADY_BOOKED : T_OK));
    }
    puts("lock owner death during a multi-seat BOOK PASS");
}

int main(void)
{
    test_full_route_and_seat_order();
    test_segment_reuse();
    test_overlap_cancellation_direction_duplicate();
    test_history_dates_timetable_unsupported();
    test_order_slot_reuse();
    test_lock_owner_death();
    test_multi_seat();
    test_concurrent_multi_seat();
    test_multi_seat_owner_death();
    test_concurrent_booking_and_journal();
    return 0;
}
