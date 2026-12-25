#include "ipc.h"
#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
int ticket_date_valid(uint32_t d)
{
    unsigned y = d / 10000, m = d / 100 % 100, day = d % 100;
    static const unsigned days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (y < 1 || y > 9999 || m < 1 || m > 12 || day < 1)
        return 0;
    return day <= days[m - 1] + (m == 2 && y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
}
uint32_t ticket_default_date(void)
{
    return shared ? shared->date : 0;
}
void ticket_date_range(uint32_t *first, uint32_t *last)
{
    if (first)
        *first = ticket_default_date();
    if (last)
        *last = ticket_default_date();
}
static TicketStatus lock_status(void)
{
    return errno == ETIMEDOUT ? T_BUSY : T_INTERNAL;
}
static int route_ok(uint32_t f, uint32_t t)
{
    return f >= 1 && f <= 7 && t >= 1 && t <= 7 && f != t;
}
static uint8_t mask(uint32_t f, uint32_t t)
{
    unsigned lo = f < t ? f : t, hi = f < t ? t : f;
    return (uint8_t)(((1u << (hi - lo)) - 1u) << (lo - 1));
}
static TicketStatus validate(uint32_t d, uint32_t tr, uint32_t f, uint32_t t, uint32_t cl)
{
    if (!d || !ticket_date_valid(d) || cl > 2)
        return T_BAD_REQUEST;
    if (d != shared->date)
        return T_NOT_FOUND;
    if (!route_ok(f, t))
        return T_INVALID_ROUTE;
    if (tr < 101 || tr > 134)
        return T_NOT_FOUND;
    if ((tr % 2 == 1) != (f < t))
        return T_INVALID_ROUTE;
    if (cl == 2)
        return T_NOT_SUPPORTED;
    return T_OK;
}
static uint32_t available(unsigned tr, uint8_t legs)
{
    unsigned n = 0;
    for (unsigned i = 0; i < STOCK; i++)
        n += (shared->seats[tr][i] & legs) == 0;
    return n;
}
/* part / parts: seat k of a multi-seat BOOK (1-based), 0 / 0 otherwise. */
static Event record(const Order *o, int cancel, unsigned part, unsigned parts)
{
    Event e = {.id = o->ticket.order_id,
               .account = o->account,
               .cancel = cancel,
               .ticket = o->ticket,
               .part = (uint8_t)part,
               .parts = (uint8_t)parts};
    shared->events[shared->event_count++ % EVENT_RING] = e;
    return e;
}
/* The writer has not caught up: recording another event would overwrite one not yet in the journal. */
static int events_full(void)
{
    return shared->event_count - shared->event_done >= EVENT_RING;
}

/* ---- Undo record (see Undo in ipc.h) ---- */

int ticket_fault_step;
#define FAULT(step)                                                                                \
    do {                                                                                           \
        if (ticket_fault_step == (step))                                                           \
            _exit(77);                                                                             \
    } while (0)

/* Keeps the compiler from moving shared-memory stores across these points:
 * a killed process leaves its stores in memory in program order. */
static void fence(void)
{
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
}

/* Saves the counters a transaction may change, then marks it active. */
static void tx_begin(void)
{
    Undo *u = &shared->undo;
    u->count = shared->count;
    u->next_id = shared->next_id;
    u->cursor = shared->cursor;
    u->event_count = shared->event_count;
    u->saved = 0;
    fence();
    u->active = 1;
    fence();
}

/* Saves a slot before the transaction writes to it. */
static void tx_save(const Order *o)
{
    Undo *u = &shared->undo;
    unsigned n = u->saved;
    u->slot[n] = (unsigned)(o - shared->orders);
    u->old[n] = *o;
    fence();
    u->saved = n + 1;
    fence();
}

static void tx_end(void)
{
    fence();
    shared->undo.active = 0;
    fence();
}

void ticket_recover(void)
{
    Undo *u = &shared->undo;
    if (u->active) {
        for (unsigned n = u->saved; n > 0; n--)
            shared->orders[u->slot[n - 1]] = u->old[n - 1];
        shared->count = u->count;
        shared->next_id = u->next_id;
        shared->cursor = u->cursor;
        shared->event_count = u->event_count;
        u->active = 0;
    }
    /* The orders are the record; the seat map and the index derive from them. */
    memset(shared->seats, 0, sizeof shared->seats);
    memset(shared->booked, 0, sizeof shared->booked);
    for (unsigned i = 0; i < shared->count; i++) {
        const Order *o = &shared->orders[i];
        if (o->ticket.state == ORDER_ACTIVE && o->ticket.train_id >= 101 &&
            o->ticket.train_id <= 134 && o->seat_index < STOCK &&
            o->account <= TICKET_ACCOUNT_MAX) {
            unsigned idx = o->ticket.train_id - 101;
            shared->seats[idx][o->seat_index] |= o->legs;
            shared->booked[o->account][idx]++;
        }
    }
}

/* Slot for a new order: unused slots first; once all are used, the next
 * cancelled slot after the last one reused, so the oldest history goes first. */
static Order *new_slot(void)
{
    if (shared->count < ORDER_SLOTS)
        return &shared->orders[shared->count++];
    for (unsigned n = 0; n < ORDER_SLOTS; n++) {
        unsigned i = (shared->cursor + n) % ORDER_SLOTS;
        if (shared->orders[i].ticket.state != ORDER_ACTIVE) {
            shared->cursor = (i + 1) % ORDER_SLOTS;
            return &shared->orders[i];
        }
    }
    return NULL; /* cannot happen: ORDER_SLOTS > ACTIVE_MAX */
}

static Order *find_order(uint32_t id)
{
    if (!id)
        return NULL;
    if (id <= shared->count && shared->orders[id - 1].ticket.order_id == id)
        return &shared->orders[id - 1]; /* always true before slots are reused */
    for (unsigned i = 0; i < shared->count; i++)
        if (shared->orders[i].ticket.order_id == id)
            return &shared->orders[i];
    return NULL;
}

unsigned orders_newest(Order *out, unsigned cap, uint32_t account, uint32_t date)
{
    unsigned n = 0;
    /* Slots fill in ID order, so walking backwards finds mostly falling IDs
     * and the insertion below rarely has to move anything. */
    for (unsigned i = shared->count; i > 0 && cap; i--) {
        const Order *o = &shared->orders[i - 1];
        if ((account && o->account != account) || (date && o->ticket.date != date))
            continue;
        uint32_t id = o->ticket.order_id;
        if (n == cap && id < out[cap - 1].ticket.order_id)
            continue;
        unsigned j = n < cap ? n++ : cap - 1; /* when full, drop the oldest kept */
        while (j > 0 && out[j - 1].ticket.order_id < id) {
            out[j] = out[j - 1];
            j--;
        }
        out[j] = *o;
    }
    return n;
}
TicketStatus ticket_query(uint32_t d, uint32_t tr, uint32_t f, uint32_t t, uint32_t cl, uint32_t *r)
{
    if (!shared || !r)
        return T_INTERNAL;
    TicketStatus s = validate(d, tr, f, t, cl);
    if (s != T_OK)
        return s;
    if (tx_lock())
        return lock_status();
    *r = available(tr - 101, mask(f, t));
    tx_unlock();
    return T_OK;
}
/* Window seats are A and D, aisle seats B and C. Row 13 has only 13A (window)
 * and 13B (aisle). pref: 0 none, 1 window, 2 aisle. */
static int seat_wanted(unsigned i, uint32_t pref)
{
    unsigned letter = i % 4;
    if (pref == 1)
        return letter == 0 || letter == 3;
    if (pref == 2)
        return letter == 1 || letter == 2;
    return 1;
}

/* Up to qty free seats for these legs: seats matching pref first, then any
 * other, each in seat order. Returns how many were found. */
static unsigned pick_seats(unsigned idx, uint8_t legs, uint32_t pref, unsigned qty, unsigned *out)
{
    unsigned n = 0;
    for (unsigned pass = 0; pass < 2 && n < qty; pass++)
        for (unsigned i = 0; i < STOCK && n < qty; i++) {
            if (shared->seats[idx][i] & legs)
                continue;
            if (seat_wanted(i, pref) != (pass == 0))
                continue;
            out[n++] = i;
        }
    return n;
}

TicketStatus ticket_book(uint32_t a, uint32_t d, uint32_t tr, uint32_t f, uint32_t t, uint32_t cl,
                         uint32_t qty, uint32_t pref, uint32_t *id, TicketSeat *seat, uint32_t *r)
{
    if (!shared || !a || !id || !seat || !r)
        return T_INTERNAL;
    if (qty < 1 || qty > TICKET_QTY_MAX || pref > 2)
        return T_BAD_REQUEST;
    if (a > TICKET_ACCOUNT_MAX)
        return T_INTERNAL;
    TicketStatus s = validate(d, tr, f, t, cl);
    if (s != T_OK)
        return s;
    for (unsigned k = 0; k < qty; k++) {
        id[k] = 0;
        seat[k] = (TicketSeat){0};
    }
    if (tx_lock())
        return lock_status();

    unsigned idx = tr - 101;
    uint8_t legs = mask(f, t);
    unsigned picked[TICKET_QTY_MAX];
    Event e = {0};
    if (shared->booked[a][idx]) {
        s = T_ALREADY_BOOKED;
    } else if (pick_seats(idx, legs, pref, qty, picked) < qty) {
        s = T_SOLD_OUT; /* all or nothing */
    } else if (shared->event_count - shared->event_done > EVENT_RING - qty) {
        s = T_BUSY;
    } else {
        tx_begin();
        FAULT(1);
        for (unsigned k = 0; k < qty && s == T_OK; k++) {
            unsigned i = picked[k];
            Order *o = new_slot();
            if (!o) {
                s = T_INTERNAL;
                break;
            }
            if (!k)
                FAULT(2);
            tx_save(o);
            if (!k)
                FAULT(3);
            if (++shared->next_id == 0) /* after 2^32 orders; 0 is never an ID */
                shared->next_id = 1;
            id[k] = shared->next_id;
            if (!k)
                FAULT(4);
            seat[k] = (TicketSeat){1, i / 4 + 1, (char)('A' + i % 4), 1};
            *o = (Order){.ticket = {id[k], d, tr, f, t, ORDER_ACTIVE, seat[k]},
                         .account = a,
                         .seat_index = i,
                         .legs = legs};
            if (!k)
                FAULT(5);
            shared->seats[idx][i] |= legs;
            shared->booked[a][idx]++;
            if (!k)
                FAULT(6);
            e = record(o, 0, qty > 1 ? k + 1 : 0, qty > 1 ? qty : 0);
            if (!k)
                FAULT(7);
            if (k == 1)
                FAULT(9); /* a multi-seat BOOK with one seat done */
        }
        if (s != T_OK)
            ticket_recover(); /* undo the seats taken so far: all or nothing */
        else
            tx_end();
        FAULT(8);
    }
    *r = available(idx, legs);
    tx_unlock();
    if (s == T_OK)
        publish(e); /* one notice per BOOK: the writer drains every recorded event */
    else
        for (unsigned k = 0; k < qty; k++) {
            id[k] = 0;
            seat[k] = (TicketSeat){0};
        }
    return s;
}
TicketStatus ticket_cancel(uint32_t a, uint32_t id, uint32_t *r)
{
    if (!shared || !a || !r)
        return T_INTERNAL;
    if (tx_lock())
        return lock_status();
    TicketStatus s = T_NOT_OWNER;
    Event e = {0};
    *r = 0;
    Order *o = find_order(id);
    if (o && o->account == a && o->ticket.state == ORDER_ACTIVE) {
        if (events_full()) {
            s = T_BUSY;
        } else {
            unsigned idx = o->ticket.train_id - 101;
            tx_begin();
            FAULT(11);
            tx_save(o);
            FAULT(12);
            shared->seats[idx][o->seat_index] &= (uint8_t)~o->legs;
            shared->booked[a][idx]--;
            FAULT(13);
            o->ticket.state = ORDER_CANCELLED;
            FAULT(14);
            e = record(o, 1, 0, 0);
            FAULT(15);
            tx_end();
            FAULT(16);
            *r = available(idx, o->legs);
            s = T_OK;
        }
    }
    tx_unlock();
    if (s == T_OK)
        publish(e);
    return s;
}
TicketStatus ticket_order(uint32_t a, uint32_t d, TicketOrder *out, uint32_t cap, uint32_t *n)
{
    if (!shared || !a || !n || (!out && cap))
        return T_INTERNAL;
    if (d && !ticket_date_valid(d))
        return T_BAD_REQUEST;
    if (d && d != shared->date)
        return T_NOT_FOUND;
    if (cap > TICKET_ORDER_MAX)
        cap = TICKET_ORDER_MAX;
    Order newest[TICKET_ORDER_MAX];
    if (tx_lock())
        return lock_status();
    *n = orders_newest(newest, cap, a, d);
    tx_unlock();
    for (uint32_t i = 0; i < *n; i++)
        out[i] = newest[i].ticket;
    return T_OK;
}
TicketStatus ticket_trains(uint32_t d, uint32_t f, uint32_t t, TicketTrain *out, uint32_t cap,
                           uint32_t *n)
{
    if (!shared || !out || !n || cap < 17)
        return T_INTERNAL;
    if (d && !ticket_date_valid(d))
        return T_BAD_REQUEST;
    if (d && d != shared->date)
        return T_NOT_FOUND;
    if (!route_ok(f, t))
        return T_INVALID_ROUTE;
    if (tx_lock())
        return lock_status();
    *n = 17;
    for (unsigned i = 0; i < 17; i++) {
        unsigned tr = 101 + 2 * i + (f > t), start = 360 + 60 * i;
        out[i] =
            (TicketTrain){tr, start + 30 * (f < t ? f - 1 : 7 - f),
                          start + 30 * (f < t ? t - 1 : 7 - t), available(tr - 101, mask(f, t))};
    }
    tx_unlock();
    return T_OK;
}

/* ---- Journal replay (startup only, before any fork) ---- */

/* Seat index from a logged seat, or -1 if it is not a seat of car 1. */
static int seat_index(TicketSeat s)
{
    if (s.car != 1 || s.row < 1 || s.seat < 'A' || s.seat > 'D')
        return -1;
    unsigned i = (s.row - 1u) * 4u + (unsigned)(s.seat - 'A');
    return i < STOCK ? (int)i : -1;
}

static int same_order(const Order *o, const Event *e)
{
    const TicketOrder *a = &o->ticket, *b = &e->ticket;
    return o->account == e->account && a->date == b->date && a->train_id == b->train_id &&
           a->from == b->from && a->to == b->to && a->seat.car == b->seat.car &&
           a->seat.row == b->seat.row && a->seat.seat == b->seat.seat;
}

int ticket_replay(const Event *e, uint32_t *max_id, const char **why)
{
    const TicketOrder *t = &e->ticket;
    int i = seat_index(t->seat);
    if (!e->id) {
        *why = "order ID 0";
        return -1;
    }
    if (!e->account || e->account > TICKET_ACCOUNT_MAX) {
        *why = "account out of range";
        return -1;
    }
    if (!ticket_date_valid(t->date) || t->train_id < 101 || t->train_id > 134 ||
        !route_ok(t->from, t->to) || (t->train_id % 2 == 1) != (t->from < t->to) || i < 0) {
        *why = "invalid date, train, route or seat";
        return -1;
    }
    int this_date = t->date == shared->date;
    unsigned idx = t->train_id - 101;
    uint8_t legs = mask(t->from, t->to);

    if (!e->cancel) {
        /* Order IDs are handed out and journaled in order, so an ID at or below
         * the highest seen is a line written twice. */
        if (e->id <= *max_id) {
            const Order *o = this_date ? find_order(e->id) : NULL;
            if (o && !same_order(o, e)) {
                *why = "order ID reused by a different BOOK";
                return -1;
            }
            return 1;
        }
        *max_id = e->id;
        if (!this_date)
            return 1; /* another sale date: only its IDs matter, so new IDs stay unique */
        if (shared->seats[idx][i] & legs) {
            *why = "BOOK overlaps an active order on the same seat";
            return -1;
        }
        /* Seat k of a multi-seat BOOK follows the k - 1 before it. */
        if (shared->booked[e->account][idx] != (e->parts > 1 ? e->part - 1u : 0u)) {
            *why = "account already has an active order on this train";
            return -1;
        }
        Order *o = new_slot();
        if (!o) {
            *why = "order table full";
            return -1;
        }
        *o = (Order){.ticket = {e->id,
                                t->date,
                                t->train_id,
                                t->from,
                                t->to,
                                ORDER_ACTIVE,
                                {t->seat.car, t->seat.row, t->seat.seat, 1}},
                     .account = e->account,
                     .seat_index = (uint8_t)i,
                     .legs = legs};
        shared->seats[idx][i] |= legs;
        shared->booked[e->account][idx]++;
        return 0;
    }

    if (e->id > *max_id) {
        *why = "CANCEL of an order that was never booked";
        return -1;
    }
    if (!this_date)
        return 1;
    Order *o = find_order(e->id);
    if (!o)
        return 1; /* already cancelled earlier, and its slot has since been reused */
    if (!same_order(o, e)) {
        *why = "CANCEL does not match its BOOK";
        return -1;
    }
    if (o->ticket.state != ORDER_ACTIVE)
        return 1; /* a CANCEL written twice */
    shared->seats[idx][o->seat_index] &= (uint8_t)~o->legs;
    shared->booked[e->account][idx]--;
    o->ticket.state = ORDER_CANCELLED;
    return 0;
}

int ticket_check(const char **why)
{
    static uint8_t seats[TICKET_TRAIN_COUNT][STOCK];
    static uint8_t booked[TICKET_ACCOUNT_MAX + 1][TICKET_TRAIN_COUNT];
    memset(seats, 0, sizeof seats);
    memset(booked, 0, sizeof booked);
    for (unsigned n = 0; n < shared->count; n++) {
        const Order *o = &shared->orders[n];
        if (o->ticket.state != ORDER_ACTIVE)
            continue;
        if (o->ticket.date != shared->date || o->ticket.train_id < 101 ||
            o->ticket.train_id > 134 || o->seat_index >= STOCK || !o->account ||
            o->account > TICKET_ACCOUNT_MAX) {
            *why = "active order outside the sale date or train range";
            return -1;
        }
        uint8_t *s = &seats[o->ticket.train_id - 101][o->seat_index];
        if (*s & o->legs) {
            *why = "two active orders overlap on one seat";
            return -1;
        }
        *s |= o->legs;
        booked[o->account][o->ticket.train_id - 101]++;
    }
    if (memcmp(seats, shared->seats, sizeof seats)) {
        *why = "seat map does not match the active orders";
        return -1;
    }
    if (memcmp(booked, shared->booked, sizeof booked)) {
        *why = "account index does not match the active orders";
        return -1;
    }
    return 0;
}

unsigned ticket_active_orders(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < shared->count; i++)
        n += shared->orders[i].ticket.state == ORDER_ACTIVE;
    return n;
}
