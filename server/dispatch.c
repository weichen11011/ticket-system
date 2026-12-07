#include "server_b.h"
#include "protocol.h"
#include "ticket.h"
#include "ipc.h"
#include "logger.h"
/* C internal status is not the CTP wire status. */
static ctp_status_t map_status(TicketStatus s){switch(s){case T_OK:return CTP_ST_OK;case T_SOLD_OUT:return CTP_ST_SOLD_OUT;case T_ALREADY_BOOKED:return CTP_ST_ALREADY_BOOKED;case T_NOT_OWNER:return CTP_ST_NOT_OWNER;case T_BUSY:case T_CAPACITY:return CTP_ST_BUSY;case T_NOT_FOUND:case T_BAD_EVENT:return CTP_ST_NOT_FOUND;default:return CTP_ST_INTERNAL;}}
/* C API returns no atomic remaining snapshot after a committed transaction. */
static void encode_committed(uint8_t *pl,uint32_t order,uint32_t event,const ctp_header_t *h){
 unsigned remaining;
 if(ticket_query(event,&remaining)!=T_OK){remaining=UINT32_MAX;log_warn(h->request_id,"%s committed; remaining unavailable",ctp_opcode_name(h->opcode));}
 ctp_put_u32(pl,order);ctp_put_u32(pl+4,remaining);
}
int b_dispatch(BConn *c,const ctp_packet_t *p){
 const ctp_header_t *h=&p->hdr;connbuf_tx_t *tx=&c->cb.tx;uint8_t pl[16];size_t len=0;uint32_t v=0,id=0;unsigned remaining=0;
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
  case CTP_OP_QUERY:ts=ticket_query(v,&remaining);st=map_status(ts);if(ts==T_OK){ctp_put_u32(pl,v);ctp_put_u32(pl+4,remaining);ctp_put_u32(pl+8,STOCK);len=12;}break;
  case CTP_OP_BOOK:
   ts=ticket_book(c->session.user_id,v,&id);st=map_status(ts);
   if(ts==T_OK){encode_committed(pl,id,v,h);len=8;}
   else if(ts==T_SOLD_OUT){ctp_put_u32(pl,0);len=4;}
   break;
  case CTP_OP_CANCEL:
   ts=ticket_cancel(c->session.user_id,v);st=map_status(ts);
   if(ts==T_OK){encode_committed(pl,v,1,h);len=8;}break;
  case CTP_OP_ORDER:
   ts=ticket_order(c->session.user_id,v,&id);st=map_status(ts);
   if(ts==T_NOT_FOUND){st=CTP_ST_OK;ctp_put_u32(pl,0);len=4;}
   else if(ts==T_OK){ctp_put_u32(pl,1);ctp_put_u32(pl+4,id);ctp_put_u32(pl+8,v);ctp_put_u32(pl+12,CTP_ORDER_ACTIVE);len=16;}
   break;
  default:return -1;
  }break;
 default:return connbuf_tx_error(tx,h->request_id,CTP_ST_BAD_REQUEST);
 }
 log_debug(h->request_id,"%s account=%u -> %s",ctp_opcode_name(h->opcode),c->session.user_id,ctp_status_name(st));
 return connbuf_tx_response(tx,h->request_id,st,pl,len);
}
