#include "server_b.h"
#include "protocol.h"
#include "ticket.h"
#include "logger.h"

/* 將票務結果轉成 CTP 的回應狀態碼。 */
static ctp_status_t map_status(TicketStatus status)
{
    switch (status) {
    case T_OK:
        return CTP_ST_OK;
    case T_SOLD_OUT:
        return CTP_ST_SOLD_OUT;
    case T_ALREADY_BOOKED:
        return CTP_ST_ALREADY_BOOKED;
    case T_NOT_OWNER:
        return CTP_ST_NOT_OWNER;
    case T_BUSY:
        return CTP_ST_BUSY;
    case T_BAD_REQUEST:
        return CTP_ST_BAD_REQUEST;
    case T_NOT_FOUND:
        return CTP_ST_NOT_FOUND;
    case T_INVALID_ROUTE:
        return CTP_ST_INVALID_ROUTE;
    case T_NOT_SUPPORTED:
        return CTP_ST_NOT_SUPPORTED;
    default:
        return CTP_ST_INTERNAL;
    }
}

/* 將票務內部的座位欄位映射到 CTP 回應格式。 */
static ctp_seat_t wire_seat(TicketSeat seat)
{
    return (ctp_seat_t){.car = seat.car, .row = seat.row, .seat = seat.seat, .cls = seat.class_id};
}

/* 查詢指定日期與區間的班次，附上可查詢的販售日期範圍。 */
static TicketStatus trains(const ctp_trains_req_t *req, uint8_t *out, size_t cap, int *len)
{
    TicketTrain rows[TICKET_TRAIN_COUNT];
    ctp_train_entry_t entries[TICKET_TRAIN_COUNT];
    uint32_t count = 0;
    TicketStatus status =
        ticket_trains(req->date, req->from, req->to, rows, TICKET_TRAIN_COUNT, &count);
    if (status != T_OK)
        return status;
    if (count > TICKET_TRAIN_COUNT)
        return T_INTERNAL;
    for (uint32_t i = 0; i < count; i++) {
        entries[i] = (ctp_train_entry_t){.train_id = rows[i].train_id,
                                         .depart = rows[i].departure,
                                         .arrive = rows[i].arrival,
                                         .left_standard = rows[i].remaining,
                                         .left_business = 0};
    }
    ctp_trains_dates_t dates = {.date = req->date ? req->date : ticket_default_date()};
    ticket_date_range(&dates.first_date, &dates.last_date);
    *len = ctp_encode_trains_res(out, cap, &dates, entries, count);
    return T_OK;
}

/* 依帳號與日期查詢訂單，結果上限同時受票務與 CTP 容量限制。 */
static TicketStatus orders(uint32_t user, uint32_t date, uint8_t *out, size_t cap, int *len)
{
    enum { limit = TICKET_ORDER_MAX < CTP_ORDERS_MAX ? TICKET_ORDER_MAX : CTP_ORDERS_MAX };
    TicketOrder rows[limit];
    ctp_order_entry_t entries[limit];
    uint32_t count = 0;
    TicketStatus status = ticket_order(user, date, rows, limit, &count);
    /* C stores a single sale date. An absent history date is an empty ORDER result. */
    if (status == T_NOT_FOUND && ctp_date_valid(date) && date != ticket_default_date()) {
        count = 0;
    } else if (status != T_OK) {
        return status;
    }
    if (count > limit)
        return T_INTERNAL;
    for (uint32_t i = 0; i < count; i++) {
        /* C selects newest first. The wire list displays that window oldest first. */
        TicketOrder *r = &rows[count - 1 - i];
        entries[i] = (ctp_order_entry_t){.order_id = r->order_id,
                                         .date = r->date,
                                         .train_id = r->train_id,
                                         .from = r->from,
                                         .to = r->to,
                                         .state = r->state,
                                         .seat = wire_seat(r->seat)};
    }
    *len = ctp_encode_order_res(out, cap, entries, count);
    return T_OK;
}

/* 處理完整 CTP 請求，將回應排到同一連線的傳送緩衝。 */
int b_dispatch(BConn *c, const ctp_packet_t *p)
{
    const ctp_header_t *h = &p->hdr;
    connbuf_tx_t *tx = &c->cb.tx;
    ctp_trains_req_t timetable;
    ctp_query_req_t query;
    ctp_book_req_t book;
    uint32_t value = 0, remaining = 0;
    /* 先解碼請求並檢查 Session 權限，再呼叫對應功能。 */
    ctp_status_t st = CTP_ST_OK;
    switch (h->opcode) {
    case CTP_OP_LOGIN:
        break; /* session_login validates the login frame. */
    case CTP_OP_HEARTBEAT:
    case CTP_OP_LOGOUT:
        if (h->length)
            st = CTP_ST_BAD_REQUEST;
        break;
    case CTP_OP_TRAINS:
        st = ctp_decode_trains_req(p->body, h->length, &timetable);
        break;
    case CTP_OP_QUERY:
        st = ctp_decode_query_req(p->body, h->length, &query);
        break;
    case CTP_OP_BOOK:
        st = ctp_decode_book_req(p->body, h->length, &book);
        break;
    case CTP_OP_ORDER:
    case CTP_OP_CANCEL:
        if (ctp_decode_u32_body(p->body, h->length, &value) < 0)
            st = CTP_ST_BAD_REQUEST;
        break;
    default:
        st = CTP_ST_BAD_REQUEST;
    }
    if (st == CTP_ST_OK)
        st = session_authorize(&c->session, h->opcode);
    if (st != CTP_ST_OK)
        return connbuf_tx_error(tx, h->request_id, st);

    /* 預留兩個位元組放狀態碼，其餘空間放編碼後的業務結果。 */
    uint8_t payload[CTP_MAX_BODY - 2];
    int len = 0;
    uint32_t user = c->session.user_id;
    switch (h->opcode) {
    case CTP_OP_LOGIN:
        st = session_login(&c->session, p->body, h->length);
        if (st == CTP_ST_OK) {
            ctp_put_u32(payload, c->session.user_id);
            len = 4;
        }
        break;
    case CTP_OP_HEARTBEAT:
        break;
    case CTP_OP_LOGOUT:
        session_logout(&c->session);
        break;
    case CTP_OP_TRAINS:
        st = map_status(trains(&timetable, payload, sizeof payload, &len));
        break;
    case CTP_OP_QUERY:
        st = map_status(
            ticket_query(query.date, query.train_id, query.from, query.to, query.cls, &remaining));
        if (st == CTP_ST_OK)
            len = ctp_encode_query_res(payload, sizeof payload, query.train_id, remaining,
                                       TICKET_SEAT_COUNT);
        break;
    case CTP_OP_BOOK: {
        /* 一次最多訂 9 席，全有或全無；每一席是一筆訂單。 */
        uint32_t ids[TICKET_QTY_MAX];
        TicketSeat seats[TICKET_QTY_MAX];
        st = map_status(ticket_book(user, book.date, book.train_id, book.from, book.to, book.cls,
                                    book.qty, book.seat_pref, ids, seats, &remaining));
        if (st == CTP_ST_OK) {
            ctp_booked_seat_t result[TICKET_QTY_MAX];
            for (unsigned k = 0; k < book.qty; k++)
                result[k] = (ctp_booked_seat_t){.order_id = ids[k], .seat = wire_seat(seats[k])};
            len = ctp_encode_book_res(payload, sizeof payload, remaining, result, book.qty);
        } else if (st == CTP_ST_SOLD_OUT) {
            ctp_put_u32(payload, remaining);
            len = 4;
        }
        break;
    }
    case CTP_OP_CANCEL:
        st = map_status(ticket_cancel(user, value, &remaining));
        if (st == CTP_ST_OK) {
            ctp_put_u32(payload, value);
            ctp_put_u32(payload + 4, remaining);
            len = CTP_CANCEL_RES_SIZE;
        }
        break;
    case CTP_OP_ORDER:
        st = map_status(orders(user, value, payload, sizeof payload, &len));
        break;
    }
    /* 沿用請求 ID 回傳錯誤或正常回應，讓用戶端配對。 */
    if (st == CTP_ST_BAD_REQUEST)
        return connbuf_tx_error(tx, h->request_id, st);
    if (len < 0)
        return connbuf_tx_error(tx, h->request_id, CTP_ST_INTERNAL);
    log_debug(h->request_id, "%s account=%u -> %s", ctp_opcode_name(h->opcode), c->session.user_id,
              ctp_status_name(st));
    return connbuf_tx_response(tx, h->request_id, st, payload, (size_t)len);
}
