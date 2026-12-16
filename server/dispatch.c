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
/* The current C service owns only event inventory. Never pass rail IDs to it. */
static int rail_request(BConn *c, const ctp_packet_t *p, uint32_t sale_date)
{
 const ctp_header_t *h = &p->hdr;
 uint32_t date = 0, train = 0;
 uint8_t from = 0, to = 0, cls = 0, qty = 1;
 ctp_status_t st;
 switch (h->opcode) {
 case CTP_OP_TRAINS: {
  ctp_trains_req_t r;
  st = ctp_decode_trains_req(p->body, h->length, &r);
  if (st != CTP_ST_OK) goto malformed;
  date = r.date ? r.date : sale_date;
  from = r.from; to = r.to;
  break;
 }
 case CTP_OP_QUERY: {
  ctp_query_req_t r;
  st = ctp_decode_query_req(p->body, h->length, &r);
  if (st != CTP_ST_OK) goto malformed;
  date = r.date; train = r.train_id; from = r.from; to = r.to; cls = r.cls;
  break;
 }
 case CTP_OP_BOOK: {
  ctp_book_req_t r;
  st = ctp_decode_book_req(p->body, h->length, &r);
  if (st != CTP_ST_OK) goto malformed;
  date = r.date; train = r.train_id; from = r.from; to = r.to; cls = r.cls; qty = r.qty;
  break;
 }
 case CTP_OP_ORDER: case CTP_OP_CANCEL: {
  uint32_t value;
  if (ctp_decode_u32_body(p->body, h->length, &value) < 0) goto malformed;
  if (h->opcode == CTP_OP_ORDER) date = value;
  break;
 }
 default: goto malformed;
 }
 st = session_authorize(&c->session, h->opcode);
 if (st != CTP_ST_OK) return connbuf_tx_error(&c->cb.tx, h->request_id, st);
 int route = h->opcode == CTP_OP_TRAINS || h->opcode == CTP_OP_QUERY || h->opcode == CTP_OP_BOOK;
 int has_train = h->opcode == CTP_OP_QUERY || h->opcode == CTP_OP_BOOK;
 if (route && date != sale_date) st = CTP_ST_NOT_FOUND;
 else if (route && (!ctp_station_valid(from) || !ctp_station_valid(to) || from == to)) st = CTP_ST_INVALID_ROUTE;
 else if (has_train && (train < 101 || train > 134)) st = CTP_ST_NOT_FOUND;
 else if (has_train && !ctp_route_matches_train(train, from, to)) st = CTP_ST_INVALID_ROUTE;
 else if (cls == CTP_CLASS_BUSINESS || qty > 1) st = CTP_ST_NOT_SUPPORTED;
 else {
  /* Replace this response when C publishes the seat and timetable API. */
  st = CTP_ST_NOT_SUPPORTED;
 }
 return connbuf_tx_response(&c->cb.tx, h->request_id, st, NULL, 0);
malformed:
 return connbuf_tx_error(&c->cb.tx, h->request_id, CTP_ST_BAD_REQUEST);
}

int b_dispatch(BConn *c,const ctp_packet_t *p,uint32_t sale_date){
 const ctp_header_t *h=&p->hdr;connbuf_tx_t *tx=&c->cb.tx;uint8_t pl[CTP_MAX_BODY-2];size_t len=0;uint32_t v=0,id=0,remaining=0,total=0;
 if ((h->opcode==CTP_OP_HEARTBEAT || h->opcode==CTP_OP_LOGOUT) && h->length!=0)
  return connbuf_tx_error(tx,h->request_id,CTP_ST_BAD_REQUEST);
 if (sale_date && h->opcode!=CTP_OP_LOGIN && h->opcode!=CTP_OP_HEARTBEAT && h->opcode!=CTP_OP_LOGOUT)
  return rail_request(c,p,sale_date);
 ctp_status_t st=session_authorize(&c->session,h->opcode);TicketStatus ts;
 if(st!=CTP_ST_OK)return connbuf_tx_error(tx,h->request_id,st);
 switch(h->opcode){
 case CTP_OP_LOGIN:
  st=session_login(&c->session,p->body,h->length);
  if(st==CTP_ST_BAD_REQUEST)return connbuf_tx_error(tx,h->request_id,st);
  if(st==CTP_ST_OK){ctp_put_u32(pl,c->session.user_id);len=4;}break;
 case CTP_OP_HEARTBEAT:case CTP_OP_LOGOUT:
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
