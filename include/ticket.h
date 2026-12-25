#ifndef TICKET_H
#define TICKET_H
#include <stdint.h>
#define TICKET_ORDER_MAX 204u
#define ORDER_ACTIVE 1u
#define ORDER_CANCELLED 2u
#define TICKET_DEFAULT_DATE 20261224u
#define TICKET_TRAIN_COUNT 34u
#define TICKET_SEAT_COUNT 50u
#define TICKET_QTY_MAX 9u   /* seats in one BOOK */
typedef enum { T_OK=0,T_SOLD_OUT=1,T_ALREADY_BOOKED=2,T_NOT_OWNER=3,T_BUSY=8,T_BAD_REQUEST=11,T_NOT_FOUND=12,T_INTERNAL=13,T_INVALID_ROUTE=14,T_NOT_SUPPORTED=15 } TicketStatus;
/* Host-order service structures, NOT wire layouts. */
typedef struct { uint8_t car,row; char seat; uint8_t class_id; } TicketSeat; /* seat: ASCII A ... D */
typedef struct { uint32_t order_id,date,train_id,from,to,state; TicketSeat seat; } TicketOrder;
typedef struct { uint32_t train_id,departure,arrival,remaining; } TicketTrain;
int ticket_date_valid(uint32_t date);
uint32_t ticket_default_date(void);
void ticket_date_range(uint32_t *first,uint32_t *last);
TicketStatus ticket_query(uint32_t date,uint32_t train,uint32_t from,uint32_t to,uint32_t class_id,uint32_t *remaining);
/* Books qty seats (1-9) all or nothing; id and seat point to qty entries.
 * pref: 0 none, 1 window (A, D), 2 aisle (B, C), a hint only. One account
 * holds active orders from one BOOK per train; cancel them all to book again. */
TicketStatus ticket_book(uint32_t user,uint32_t date,uint32_t train,uint32_t from,uint32_t to,uint32_t class_id,uint32_t qty,uint32_t seat_pref,uint32_t *id,TicketSeat *seat,uint32_t *remaining);
TicketStatus ticket_cancel(uint32_t user,uint32_t id,uint32_t *remaining);
TicketStatus ticket_order(uint32_t user,uint32_t date,TicketOrder *orders,uint32_t capacity,uint32_t *count);
TicketStatus ticket_trains(uint32_t date,uint32_t from,uint32_t to,TicketTrain *trains,uint32_t capacity,uint32_t *count);
#endif
