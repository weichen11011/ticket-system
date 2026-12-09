#include "server_b.h"
#include "protocol.h"
#include "ticket.h"
#include "logger.h"
/* C internal status is not the CTP wire status. */
static ctp_status_t map_status(TicketStatus s){switch(s){case T_OK:return CTP_ST_OK;case T_SOLD_OUT:return CTP_ST_SOLD_OUT;case T_ALREADY_BOOKED:return CTP_ST_ALREADY_BOOKED;case T_NOT_OWNER:return CTP_ST_NOT_OWNER;case T_BUSY:return CTP_ST_BUSY;case T_NOT_FOUND:return CTP_ST_NOT_FOUND;default:return CTP_ST_INTERNAL;}}
/* RESPONSE body: u16 status, u32 count, then three u32s per order. */
enum {
 ORDER_COUNT_BYTES = 4,
 ORDER_ENTRY_BYTES = 12,
 ORDER_WIRE_MAX = (CTP_MAX_BODY - 2 - ORDER_COUNT_BYTES) / ORDER_ENTRY_BYTES,
 ORDER_CAPACITY = TICKET_ORDER_MAX < ORDER_WIRE_MAX ? TICKET_ORDER_MAX : ORDER_WIRE_MAX
};
int b_dispatch(BConn *c,const ctp_packet_t *p){
 const ctp_header_t *h=&p->hdr;connbuf_tx_t *tx=&c->cb.tx;uint8_t pl[CTP_MAX_BODY-2];size_t len=0;uint32_t v=0,id=0,remaining=0,total=0;
 ctp_status_t st=session_authorize(&c->session,h->opcode);TicketStatus ts;
 if(st!=CTP_ST_OK)return connbuf_tx_error(tx,h->request_id,st);
 switch(h->opcode){
 case CTP_OP_LOGIN:
  st=session_login(&c->session,p->body,h->length);
  if(st==CTP_ST_BAD_REQUEST)return connbuf_tx_error(tx,h->request_id,st);
  if(st==CTP_ST_OK){ctp_put_u32(pl,c->session.user_id);len=4;}break;
 case CTP_OP_HEARTBEAT:case CTP_OP_LOGOUT:
  if(h->length!=0)return connbuf_tx_error(tx,h->request_id,CTP_ST_BAD_REQUEST);
  if(h->opcode==CTP_OP_LOGOUT)session_logout(&c->session);
  break;
 case CTP_OP_QUERY:case CTP_OP_BOOK:case CTP_OP_CANCEL:case CTP_OP_ORDER:
  if(ctp_decode_u32_body(p->body,h->length,&v)<0)return connbuf_tx_error(tx,h->request_id,CTP_ST_BAD_REQUEST);
  switch(h->opcode){
  case CTP_OP_QUERY:ts=ticket_query(v,&remaining,&total);st=map_status(ts);if(ts==T_OK){ctp_put_u32(pl,v);ctp_put_u32(pl+4,remaining);ctp_put_u32(pl+8,total);len=12;}break;
  case CTP_OP_BOOK:
   ts=ticket_book(c->session.user_id,v,&id,&remaining);st=map_status(ts);
   if(ts==T_OK){ctp_put_u32(pl,id);ctp_put_u32(pl+4,remaining);len=8;}
   else if(ts==T_SOLD_OUT){ctp_put_u32(pl,remaining);len=4;}
   break;
  case CTP_OP_CANCEL:
   ts=ticket_cancel(c->session.user_id,v,&remaining);st=map_status(ts);
   if(ts==T_OK){ctp_put_u32(pl,v);ctp_put_u32(pl+4,remaining);len=8;}break;
  case CTP_OP_ORDER: {
   TicketOrder orders[ORDER_CAPACITY];
   uint32_t count=0;
   ts=ticket_order(c->session.user_id,v,orders,ORDER_CAPACITY,&count);
   st=map_status(ts);
   if(st!=CTP_ST_OK)break;
   if(count>ORDER_CAPACITY){st=CTP_ST_INTERNAL;break;}
   ctp_put_u32(pl,count);
   len=ORDER_COUNT_BYTES;
   for(uint32_t i=0;i<count;i++){
    ctp_put_u32(pl+len,orders[i].order_id);
    ctp_put_u32(pl+len+4,orders[i].event_id);
    ctp_put_u32(pl+len+8,orders[i].state==ORDER_ACTIVE ? CTP_ORDER_ACTIVE : CTP_ORDER_CANCELLED);
    len+=ORDER_ENTRY_BYTES;
   }
   break;
  }
  default:return -1;
  }break;
 default:return connbuf_tx_error(tx,h->request_id,CTP_ST_BAD_REQUEST);
 }
 log_debug(h->request_id,"%s account=%u -> %s",ctp_opcode_name(h->opcode),c->session.user_id,ctp_status_name(st));
 return connbuf_tx_response(tx,h->request_id,st,pl,len);
}
