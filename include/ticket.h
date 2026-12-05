#ifndef TICKET_H
#define TICKET_H
#include <stdint.h>
/* Internal codes: D maps these to CTP wire codes. Account IDs come from authenticated sessions. */
typedef enum { T_OK, T_SOLD_OUT, T_ALREADY_BOOKED, T_NOT_OWNER, T_BUSY, T_NOT_FOUND, T_BAD_EVENT, T_CAPACITY } TicketStatus;
TicketStatus ticket_book(uint32_t account, uint32_t event, uint32_t *id);
TicketStatus ticket_cancel(uint32_t account, uint32_t id);
TicketStatus ticket_query(uint32_t event, unsigned *remaining);
TicketStatus ticket_order(uint32_t account, uint32_t event, uint32_t *id);
#endif
