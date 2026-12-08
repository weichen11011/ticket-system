#include "ipc.h"
#include "ticket.h"
#include <errno.h>
static TicketStatus lock_status(void){return errno==ETIMEDOUT?T_BUSY:T_INTERNAL;}
static void record(uint32_t id,uint32_t a,int cancel){shared->events[shared->event_count++]=(Event){id,a,cancel};}
TicketStatus ticket_book(uint32_t a,uint32_t e,uint32_t *id,uint32_t *remaining){
 if(!id||!remaining||!a)return T_INTERNAL;
 if(e!=1)return T_NOT_FOUND;
 if(tx_lock())return lock_status();
 TicketStatus s=T_OK; unsigned history=0; *id=0;
 for(unsigned i=0;i<shared->count;i++)if(shared->orders[i].account==a){history++;if(shared->orders[i].active){s=T_ALREADY_BOOKED;break;}}
 if(s==T_OK){if(!shared->remaining)s=T_SOLD_OUT;else if(shared->count==CAP||history>=TICKET_ORDER_MAX)s=T_INTERNAL;else{*id=shared->count+1;shared->orders[shared->count++]=(Order){*id,a,1};shared->remaining--;record(*id,a,0);}}
 *remaining=shared->remaining;tx_unlock();if(s==T_OK)publish((Event){*id,a,0});return s;
}
TicketStatus ticket_cancel(uint32_t a,uint32_t id,uint32_t *remaining){
 if(!remaining||!a)return T_INTERNAL;
 if(tx_lock())return lock_status();
 TicketStatus s=T_NOT_OWNER;
 if(id&&id<=shared->count){Order *o=&shared->orders[id-1];if(o->active&&o->account==a){o->active=0;shared->remaining++;record(id,a,1);s=T_OK;}}
 *remaining=shared->remaining;tx_unlock();if(s==T_OK)publish((Event){id,a,1});return s;
}
TicketStatus ticket_query(uint32_t e,uint32_t *n,uint32_t *total){if(!n||!total)return T_INTERNAL;if(e!=1)return T_NOT_FOUND;if(tx_lock())return lock_status();*n=shared->remaining;*total=STOCK;tx_unlock();return T_OK;}
TicketStatus ticket_order(uint32_t a,uint32_t e,TicketOrder *orders,uint32_t capacity,uint32_t *count){
 if(!count||(!orders&&capacity)||!a)return T_INTERNAL;
 if(e!=1)return T_NOT_FOUND;
 if(tx_lock())return lock_status();
 unsigned n=0;for(unsigned i=0;i<shared->count;i++)if(shared->orders[i].account==a)n++;
 *count=n;if(n>capacity){tx_unlock();return T_INTERNAL;}
 n=0;for(unsigned i=0;i<shared->count;i++){Order o=shared->orders[i];if(o.account==a)orders[n++]=(TicketOrder){o.id,e,o.active?ORDER_ACTIVE:ORDER_CANCELLED};}tx_unlock();return T_OK;
}
