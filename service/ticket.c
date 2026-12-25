#include "ipc.h"
#include <errno.h>
#include <stddef.h>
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
static Event record(const Order *o, int cancel)
{
    Event e = {
        .id = o->ticket.order_id, .account = o->account, .cancel = cancel, .ticket = o->ticket};
    shared->events[shared->event_count++ % EVENT_RING] = e;
    return e;
}
/* The writer has not caught up: recording another event would overwrite one not yet in the journal. */
static int events_full(void)
{
    return shared->event_count - shared->event_done >= EVENT_RING;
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
TicketStatus ticket_book(uint32_t a, uint32_t d, uint32_t tr, uint32_t f, uint32_t t, uint32_t cl,
                         uint32_t qty, uint32_t pref, uint32_t *id, TicketSeat *seat, uint32_t *r)
{
    if (!shared || !a || !id || !seat || !r)
        return T_INTERNAL;
    if (qty < 1 || qty > 9 || pref > 2)
        return T_BAD_REQUEST;
    TicketStatus s = validate(d, tr, f, t, cl);
    if (s != T_OK)
        return s;
    if (qty > 1)
        return T_NOT_SUPPORTED;
    if (tx_lock())
        return lock_status();

    unsigned idx = tr - 101;
    uint8_t legs = mask(f, t);
    *id = 0;
    *seat = (TicketSeat){0};
    Event e = {0};
    for (unsigned i = 0; i < shared->count; i++) {
        const Order *o = &shared->orders[i];
        if (o->account == a && o->ticket.date == d && o->ticket.train_id == tr &&
            o->ticket.state == ORDER_ACTIVE) {
            s = T_ALREADY_BOOKED;
            break;
        }
    }
    if (s == T_OK) {
        unsigned i = 0;
        while (i < STOCK && (shared->seats[idx][i] & legs))
            i++;
        Order *o;
        if (i == STOCK) {
            s = T_SOLD_OUT;
        } else if (events_full()) {
            s = T_BUSY;
        } else if (!(o = new_slot())) {
            s = T_INTERNAL;
        } else {
            if (++shared->next_id == 0) /* after 2^32 orders; 0 is never an ID */
                shared->next_id = 1;
            *id = shared->next_id;
            *seat = (TicketSeat){1, i / 4 + 1, (char)('A' + i % 4), 1};
            *o = (Order){.ticket = {*id, d, tr, f, t, ORDER_ACTIVE, *seat},
                         .account = a,
                         .seat_index = i,
                         .legs = legs};
            shared->seats[idx][i] |= legs;
            e = record(o, 0);
        }
    }
    *r = available(idx, legs);
    tx_unlock();
    if (s == T_OK)
        publish(e);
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
            shared->seats[idx][o->seat_index] &= (uint8_t)~o->legs;
            o->ticket.state = ORDER_CANCELLED;
            *r = available(idx, o->legs);
            e = record(o, 1);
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
