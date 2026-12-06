#include "ipc.h"
#include "ticket.h"
static Order *find(uint32_t a){for(unsigned i=0;i<shared->count;i++)if(shared->orders[i].active&&shared->orders[i].account==a)return &shared->orders[i];return 0;}
TicketStatus ticket_book(uint32_t a,uint32_t e,uint32_t *id){if(e!=1)return T_BAD_EVENT;if(tx_lock())return T_BUSY;TicketStatus s=T_OK;Order *o=find(a);if(o){*id=o->id;s=T_ALREADY_BOOKED;}else if(!shared->remaining)s=T_SOLD_OUT;else if(shared->count==CAP)s=T_CAPACITY;else{*id=shared->count+1;shared->orders[shared->count++]=(Order){*id,a,1};shared->remaining--;}tx_unlock();if(s==T_OK)publish((Event){*id,a,0});return s;}
TicketStatus ticket_cancel(uint32_t a,uint32_t id){if(tx_lock())return T_BUSY;TicketStatus s=T_NOT_OWNER;if(id&&id<=shared->count){Order *o=&shared->orders[id-1];if(o->active&&o->account==a){o->active=0;shared->remaining++;s=T_OK;}}tx_unlock();if(s==T_OK)publish((Event){id,a,1});return s;}
TicketStatus ticket_query(uint32_t e,unsigned *n){if(e!=1)return T_BAD_EVENT;if(tx_lock())return T_BUSY;*n=shared->remaining;tx_unlock();return T_OK;}
TicketStatus ticket_order(uint32_t a,uint32_t e,uint32_t *id){if(e!=1)return T_BAD_EVENT;if(tx_lock())return T_BUSY;Order *o=find(a);*id=o?o->id:0;tx_unlock();return *id?T_OK:T_NOT_FOUND;}
