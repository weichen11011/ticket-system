#ifndef TICKET_H
#define TICKET_H
#include <stdint.h>
#define TICKET_ORDER_MAX 340u
#define ORDER_ACTIVE 1u
#define ORDER_CANCELLED 2u
typedef enum { T_OK=0,T_SOLD_OUT=1,T_ALREADY_BOOKED=2,T_NOT_OWNER=3,T_BUSY=8,T_NOT_FOUND=12,T_INTERNAL=13 } TicketStatus;
typedef struct { uint32_t order_id,event_id,state; } TicketOrder;
TicketStatus ticket_book(uint32_t user_id,uint32_t event_id,uint32_t *order_id,uint32_t *remaining);
TicketStatus ticket_cancel(uint32_t user_id,uint32_t order_id,uint32_t *remaining);
TicketStatus ticket_query(uint32_t event_id,uint32_t *remaining,uint32_t *total);
TicketStatus ticket_order(uint32_t user_id,uint32_t event_id,TicketOrder *orders,uint32_t capacity,uint32_t *count);
#endif
