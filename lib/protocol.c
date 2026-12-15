/*
 * protocol.c — CTP 封包格式、編解碼、CRC32、錯誤狀態
 */
#include "protocol.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* 名稱                                                                */
/* ------------------------------------------------------------------ */

const char *ctp_opcode_name(uint8_t opcode)
{
    switch (opcode) {
    case CTP_OP_LOGIN:     return "LOGIN";
    case CTP_OP_QUERY:     return "QUERY";
    case CTP_OP_BOOK:      return "BOOK";
    case CTP_OP_CANCEL:    return "CANCEL";
    case CTP_OP_ORDER:     return "ORDER";
    case CTP_OP_HEARTBEAT: return "HEARTBEAT";
    case CTP_OP_LOGOUT:    return "LOGOUT";
    case CTP_OP_TRAINS:    return "TRAINS";
    case CTP_OP_RESPONSE:  return "RESPONSE";
    case CTP_OP_ERROR:     return "ERROR";
    default:               return "UNKNOWN";
    }
}

const char *ctp_status_name(uint16_t status)
{
    switch (status) {
    case CTP_ST_OK:             return "OK";
    case CTP_ST_SOLD_OUT:       return "SOLD_OUT";
    case CTP_ST_ALREADY_BOOKED: return "ALREADY_BOOKED";
    case CTP_ST_NOT_OWNER:      return "NOT_OWNER";
    case CTP_ST_AUTH_REQUIRED:  return "AUTH_REQUIRED";
    case CTP_ST_AUTH_FAIL:      return "AUTH_FAIL";
    case CTP_ST_BAD_CRC:        return "BAD_CRC";
    case CTP_ST_TOO_LARGE:      return "TOO_LARGE";
    case CTP_ST_BUSY:           return "BUSY";
    case CTP_ST_BAD_MAGIC:      return "BAD_MAGIC";
    case CTP_ST_BAD_VERSION:    return "BAD_VERSION";
    case CTP_ST_BAD_REQUEST:    return "BAD_REQUEST";
    case CTP_ST_NOT_FOUND:      return "NOT_FOUND";
    case CTP_ST_INTERNAL:       return "INTERNAL";
    case CTP_ST_INVALID_ROUTE:  return "INVALID_ROUTE";
    case CTP_ST_NOT_SUPPORTED:  return "NOT_SUPPORTED";
    default:                    return "UNKNOWN_STATUS";
    }
}

int ctp_opcode_is_request(uint8_t opcode)
{
    return opcode >= CTP_OP_LOGIN && opcode <= CTP_OP_TRAINS;
}

/* ------------------------------------------------------------------ */
/* CRC32 — RFC 1952 §8 範例程式（反射多項式 0xEDB88320）              */
/* ------------------------------------------------------------------ */

static uint32_t crc_table[256];
static int      crc_table_ready;

static void crc_make_table(void)
{
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++)
            c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
    /* 表內容是確定的，多執行緒同時初始化也只會寫入相同的值 */
    __atomic_store_n(&crc_table_ready, 1, __ATOMIC_RELEASE);
}

uint32_t ctp_crc32(uint32_t crc, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    if (!__atomic_load_n(&crc_table_ready, __ATOMIC_ACQUIRE))
        crc_make_table();
    uint32_t c = crc ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++)
        c = crc_table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

uint32_t ctp_packet_crc(const uint8_t hdr_raw[CTP_HEADER_SIZE],
                        const uint8_t *body, size_t body_len)
{
    uint32_t c = ctp_crc32(0, hdr_raw, CTP_CRC_OFFSET);
    if (body_len > 0)
        c = ctp_crc32(c, body, body_len);
    return c;
}

/* ------------------------------------------------------------------ */
/* 位元組序                                                            */
/* ------------------------------------------------------------------ */

void ctp_put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

void ctp_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

uint16_t ctp_get_u16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

uint32_t ctp_get_u32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

/* ------------------------------------------------------------------ */
/* Header                                                              */
/* ------------------------------------------------------------------ */

void ctp_header_encode(const ctp_header_t *h, uint8_t out[CTP_HEADER_SIZE])
{
    ctp_put_u16(out + 0, h->magic);
    out[2] = h->version;
    out[3] = h->opcode;
    ctp_put_u32(out + 4,  h->length);
    ctp_put_u32(out + 8,  h->request_id);
    ctp_put_u32(out + 12, h->crc32);
}

void ctp_header_decode(const uint8_t in[CTP_HEADER_SIZE], ctp_header_t *h)
{
    h->magic      = ctp_get_u16(in + 0);
    h->version    = in[2];
    h->opcode     = in[3];
    h->length     = ctp_get_u32(in + 4);
    h->request_id = ctp_get_u32(in + 8);
    h->crc32      = ctp_get_u32(in + 12);
}

ctp_status_t ctp_header_validate(const ctp_header_t *h)
{
    if (h->magic != CTP_MAGIC)
        return CTP_ST_BAD_MAGIC;
    if (h->version != CTP_VERSION)
        return CTP_ST_BAD_VERSION;
    if (h->length > CTP_MAX_BODY)
        return CTP_ST_TOO_LARGE;
    return CTP_ST_OK;
}

ctp_status_t ctp_packet_verify(const uint8_t hdr_raw[CTP_HEADER_SIZE],
                               const uint8_t *body)
{
    uint32_t len  = ctp_get_u32(hdr_raw + 4);
    uint32_t want = ctp_get_u32(hdr_raw + CTP_CRC_OFFSET);
    return ctp_packet_crc(hdr_raw, body, len) == want ? CTP_ST_OK
                                                      : CTP_ST_BAD_CRC;
}

/* ------------------------------------------------------------------ */
/* 組封包                                                              */
/* ------------------------------------------------------------------ */

int ctp_build_packet(uint8_t *out, size_t cap, uint8_t opcode,
                     uint32_t request_id, const void *body, size_t body_len)
{
    if (body_len > CTP_MAX_BODY || cap < CTP_HEADER_SIZE + body_len)
        return -1;
    if (body_len > 0 && body == NULL)
        return -1;

    ctp_header_t h = {
        .magic      = CTP_MAGIC,
        .version    = CTP_VERSION,
        .opcode     = opcode,
        .length     = (uint32_t)body_len,
        .request_id = request_id,
        .crc32      = 0,
    };
    ctp_header_encode(&h, out);
    if (body_len > 0)
        memmove(out + CTP_HEADER_SIZE, body, body_len);
    ctp_put_u32(out + CTP_CRC_OFFSET,
                ctp_packet_crc(out, out + CTP_HEADER_SIZE, body_len));
    return (int)(CTP_HEADER_SIZE + body_len);
}

int ctp_build_response(uint8_t *out, size_t cap, uint32_t request_id,
                       uint16_t status, const void *payload, size_t payload_len)
{
    size_t body_len = 2 + payload_len;
    if (body_len > CTP_MAX_BODY || cap < CTP_HEADER_SIZE + body_len)
        return -1;
    if (payload_len > 0 && payload == NULL)
        return -1;
    uint8_t *body = out + CTP_HEADER_SIZE;
    /* 先搬 payload（可能與 out 重疊），再寫 status */
    if (payload_len > 0)
        memmove(body + 2, payload, payload_len);
    ctp_put_u16(body, status);
    return ctp_build_packet(out, cap, CTP_OP_RESPONSE, request_id,
                            body, body_len);
}

int ctp_build_error(uint8_t *out, size_t cap, uint32_t request_id,
                    uint16_t status)
{
    uint8_t body[2];
    ctp_put_u16(body, status);
    return ctp_build_packet(out, cap, CTP_OP_ERROR, request_id, body, 2);
}

/* ------------------------------------------------------------------ */
/* Body                                                                */
/* ------------------------------------------------------------------ */

int ctp_encode_login(uint8_t *out, size_t cap,
                     const char *user, const char *pass)
{
    size_t ul = strlen(user), pl = strlen(pass);
    if (ul == 0 || ul > CTP_MAX_USERNAME || pl > CTP_MAX_PASSWORD)
        return -1;
    size_t need = 1 + ul + 1 + pl;
    if (cap < need)
        return -1;
    out[0] = (uint8_t)ul;
    memcpy(out + 1, user, ul);
    out[1 + ul] = (uint8_t)pl;
    memcpy(out + 2 + ul, pass, pl);
    return (int)need;
}

int ctp_decode_login(const uint8_t *body, size_t len,
                     char user[CTP_MAX_USERNAME + 1],
                     char pass[CTP_MAX_PASSWORD + 1])
{
    if (len < 2)
        return -1;
    size_t ul = body[0];
    if (ul == 0 || ul > CTP_MAX_USERNAME || len < 1 + ul + 1)
        return -1;
    size_t pl = body[1 + ul];
    if (pl > CTP_MAX_PASSWORD || len != 1 + ul + 1 + pl)
        return -1;
    memcpy(user, body + 1, ul);
    user[ul] = '\0';
    memcpy(pass, body + 2 + ul, pl);
    pass[pl] = '\0';
    /* 不接受內含 NUL 的帳號密碼，避免截斷比對 */
    if (strlen(user) != ul || strlen(pass) != pl)
        return -1;
    return 0;
}

int ctp_decode_u32_body(const uint8_t *body, size_t len, uint32_t *out)
{
    if (len != 4)
        return -1;
    *out = ctp_get_u32(body);
    return 0;
}

int ctp_decode_status(const uint8_t *body, size_t len, uint16_t *status)
{
    if (len < 2)
        return -1;
    *status = ctp_get_u16(body);
    return 0;
}

/* ------------------------------------------------------------------ */
/* v2：車站、車次、日期                                                */
/* ------------------------------------------------------------------ */

int ctp_station_valid(uint8_t id)
{
    return id >= CTP_STN_TAIPEI && id <= CTP_STN_KAOHSIUNG;
}

const char *ctp_station_name(uint8_t id)
{
    static const char *const names[CTP_STATION_COUNT] = {
        "Taipei", "Taoyuan", "Hsinchu", "Taichung", "Chiayi", "Tainan", "Kaohsiung" };
    return ctp_station_valid(id) ? names[id - 1] : "?";
}

int ctp_train_southbound(uint32_t train_id)
{
    return (train_id & 1u) != 0;
}

int ctp_route_matches_train(uint32_t train_id, uint8_t from, uint8_t to)
{
    if (!ctp_station_valid(from) || !ctp_station_valid(to) || from == to)
        return 0;
    return ctp_train_southbound(train_id) ? from < to : from > to;
}

uint8_t ctp_leg_mask(uint8_t from, uint8_t to)
{
    if (!ctp_station_valid(from) || !ctp_station_valid(to) || from == to)
        return 0;
    unsigned lo = from < to ? from : to, hi = from < to ? to : from;
    /* 區段 lo..hi-1（站號 1 起算）= bit lo-1 .. hi-2 */
    return (uint8_t)(((1u << (hi - 1u)) - 1u) & ~((1u << (lo - 1u)) - 1u));
}

int ctp_date_valid(uint32_t yyyymmdd)
{
    uint32_t y = yyyymmdd / 10000u, m = yyyymmdd / 100u % 100u, d = yyyymmdd % 100u;
    static const uint8_t mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (y < 1 || y > 9999 || m < 1 || m > 12 || d < 1)
        return 0;
    int leap = (y % 4u == 0 && y % 100u != 0) || y % 400u == 0;
    return d <= (uint32_t)mdays[m - 1] + (m == 2 && leap);
}

/* ------------------------------------------------------------------ */
/* v2：請求 Body                                                       */
/* ------------------------------------------------------------------ */

static int all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i])
            return 0;
    return 1;
}

int ctp_encode_trains_req(uint8_t *out, size_t cap, const ctp_trains_req_t *r)
{
    if (cap < CTP_TRAINS_REQ_SIZE)
        return -1;
    ctp_put_u32(out, r->date);
    out[4] = r->from;
    out[5] = r->to;
    out[6] = out[7] = 0;
    return (int)CTP_TRAINS_REQ_SIZE;
}

ctp_status_t ctp_decode_trains_req(const uint8_t *body, size_t len, ctp_trains_req_t *r)
{
    if (len != CTP_TRAINS_REQ_SIZE || !all_zero(body + 6, 2))
        return CTP_ST_BAD_REQUEST;
    r->date = ctp_get_u32(body);
    r->from = body[4];
    r->to   = body[5];
    return CTP_ST_OK;
}

int ctp_encode_query_req(uint8_t *out, size_t cap, const ctp_query_req_t *r)
{
    if (cap < CTP_QUERY_REQ_SIZE)
        return -1;
    ctp_put_u32(out, r->date);
    ctp_put_u32(out + 4, r->train_id);
    out[8]  = r->from;
    out[9]  = r->to;
    out[10] = r->cls;
    out[11] = 0;
    return (int)CTP_QUERY_REQ_SIZE;
}

ctp_status_t ctp_decode_query_req(const uint8_t *body, size_t len, ctp_query_req_t *r)
{
    if (len != CTP_QUERY_REQ_SIZE || body[11] != 0)
        return CTP_ST_BAD_REQUEST;
    r->date     = ctp_get_u32(body);
    r->train_id = ctp_get_u32(body + 4);
    r->from     = body[8];
    r->to       = body[9];
    r->cls      = body[10];
    if (r->date == 0 || r->cls > CTP_CLASS_BUSINESS)
        return CTP_ST_BAD_REQUEST;
    return CTP_ST_OK;
}

int ctp_encode_book_req(uint8_t *out, size_t cap, const ctp_book_req_t *r)
{
    if (cap < CTP_BOOK_REQ_SIZE)
        return -1;
    ctp_put_u32(out, r->date);
    ctp_put_u32(out + 4, r->train_id);
    out[8]  = r->from;
    out[9]  = r->to;
    out[10] = r->cls;
    out[11] = r->seat_pref;
    out[12] = r->qty;
    out[13] = out[14] = out[15] = 0;
    return (int)CTP_BOOK_REQ_SIZE;
}

ctp_status_t ctp_decode_book_req(const uint8_t *body, size_t len, ctp_book_req_t *r)
{
    if (len != CTP_BOOK_REQ_SIZE || !all_zero(body + 13, 3))
        return CTP_ST_BAD_REQUEST;
    r->date      = ctp_get_u32(body);
    r->train_id  = ctp_get_u32(body + 4);
    r->from      = body[8];
    r->to        = body[9];
    r->cls       = body[10];
    r->seat_pref = body[11];
    r->qty       = body[12];
    if (r->date == 0 || r->cls > CTP_CLASS_BUSINESS || r->seat_pref > CTP_SEAT_PREF_AISLE ||
        r->qty < 1 || r->qty > CTP_QTY_MAX)
        return CTP_ST_BAD_REQUEST;
    return CTP_ST_OK;
}

/* ------------------------------------------------------------------ */
/* v2：RESPONSE 結果欄位                                               */
/* ------------------------------------------------------------------ */

static void put_seat(uint8_t *p, const ctp_seat_t *s)
{
    p[0] = s->car;
    p[1] = s->row;
    p[2] = (uint8_t)s->seat;
    p[3] = s->cls;
}

static void get_seat(const uint8_t *p, ctp_seat_t *s)
{
    s->car  = p[0];
    s->row  = p[1];
    s->seat = (char)p[2];
    s->cls  = p[3];
}

int ctp_encode_trains_res(uint8_t *out, size_t cap, const ctp_trains_dates_t *d,
                          const ctp_train_entry_t *trains, size_t count)
{
    size_t need = CTP_TRAINS_RES_HEAD + count * CTP_TRAIN_ENTRY_SIZE;
    if (count > CTP_TRAINS_MAX || cap < need || (count && !trains))
        return -1;
    ctp_put_u16(out, (uint16_t)count);
    ctp_put_u32(out + 2, d->date);
    ctp_put_u32(out + 6, d->first_date);
    ctp_put_u32(out + 10, d->last_date);
    uint8_t *p = out + CTP_TRAINS_RES_HEAD;
    for (size_t i = 0; i < count; i++, p += CTP_TRAIN_ENTRY_SIZE) {
        ctp_put_u32(p, trains[i].train_id);
        ctp_put_u16(p + 4, trains[i].depart);
        ctp_put_u16(p + 6, trains[i].arrive);
        ctp_put_u32(p + 8, trains[i].left_standard);
        ctp_put_u32(p + 12, trains[i].left_business);
    }
    return (int)need;
}

int ctp_decode_trains_res(const uint8_t *pl, size_t len, ctp_trains_dates_t *d,
                          ctp_train_entry_t *trains, size_t cap, size_t *count)
{
    if (len < CTP_TRAINS_RES_HEAD)
        return -1;
    size_t n = ctp_get_u16(pl);
    if (len != CTP_TRAINS_RES_HEAD + n * CTP_TRAIN_ENTRY_SIZE || n > cap)
        return -1;
    d->date       = ctp_get_u32(pl + 2);
    d->first_date = ctp_get_u32(pl + 6);
    d->last_date  = ctp_get_u32(pl + 10);
    const uint8_t *p = pl + CTP_TRAINS_RES_HEAD;
    for (size_t i = 0; i < n; i++, p += CTP_TRAIN_ENTRY_SIZE) {
        trains[i].train_id      = ctp_get_u32(p);
        trains[i].depart        = ctp_get_u16(p + 4);
        trains[i].arrive        = ctp_get_u16(p + 6);
        trains[i].left_standard = ctp_get_u32(p + 8);
        trains[i].left_business = ctp_get_u32(p + 12);
    }
    *count = n;
    return 0;
}

int ctp_encode_query_res(uint8_t *out, size_t cap, uint32_t train_id,
                         uint32_t remaining, uint32_t total)
{
    if (cap < CTP_QUERY_RES_SIZE)
        return -1;
    ctp_put_u32(out, train_id);
    ctp_put_u32(out + 4, remaining);
    ctp_put_u32(out + 8, total);
    return (int)CTP_QUERY_RES_SIZE;
}

int ctp_decode_query_res(const uint8_t *pl, size_t len, uint32_t *train_id,
                         uint32_t *remaining, uint32_t *total)
{
    if (len != CTP_QUERY_RES_SIZE)
        return -1;
    *train_id  = ctp_get_u32(pl);
    *remaining = ctp_get_u32(pl + 4);
    *total     = ctp_get_u32(pl + 8);
    return 0;
}

int ctp_encode_book_res(uint8_t *out, size_t cap, uint32_t remaining,
                        const ctp_booked_seat_t *seats, size_t count)
{
    size_t need = CTP_BOOK_RES_HEAD + count * CTP_BOOKED_SEAT_SIZE;
    if (count > CTP_BOOK_SEATS_MAX || cap < need || (count && !seats))
        return -1;
    ctp_put_u32(out, remaining);
    out[4] = (uint8_t)count;
    out[5] = out[6] = out[7] = 0;
    uint8_t *p = out + CTP_BOOK_RES_HEAD;
    for (size_t i = 0; i < count; i++, p += CTP_BOOKED_SEAT_SIZE) {
        ctp_put_u32(p, seats[i].order_id);
        put_seat(p + 4, &seats[i].seat);
    }
    return (int)need;
}

int ctp_decode_book_res(const uint8_t *pl, size_t len, uint32_t *remaining,
                        ctp_booked_seat_t *seats, size_t cap, size_t *count)
{
    if (len < CTP_BOOK_RES_HEAD || !all_zero(pl + 5, 3))
        return -1;
    size_t n = pl[4];
    if (len != CTP_BOOK_RES_HEAD + n * CTP_BOOKED_SEAT_SIZE || n > cap)
        return -1;
    *remaining = ctp_get_u32(pl);
    const uint8_t *p = pl + CTP_BOOK_RES_HEAD;
    for (size_t i = 0; i < n; i++, p += CTP_BOOKED_SEAT_SIZE) {
        seats[i].order_id = ctp_get_u32(p);
        get_seat(p + 4, &seats[i].seat);
    }
    *count = n;
    return 0;
}

int ctp_encode_order_res(uint8_t *out, size_t cap,
                         const ctp_order_entry_t *orders, size_t count)
{
    size_t need = CTP_ORDER_RES_HEAD + count * CTP_ORDER_ENTRY_SIZE;
    if (count > CTP_ORDERS_MAX || cap < need || (count && !orders))
        return -1;
    ctp_put_u16(out, (uint16_t)count);
    out[2] = out[3] = 0;
    uint8_t *p = out + CTP_ORDER_RES_HEAD;
    for (size_t i = 0; i < count; i++, p += CTP_ORDER_ENTRY_SIZE) {
        ctp_put_u32(p, orders[i].order_id);
        ctp_put_u32(p + 4, orders[i].date);
        ctp_put_u32(p + 8, orders[i].train_id);
        p[12] = orders[i].from;
        p[13] = orders[i].to;
        p[14] = orders[i].state;
        p[15] = 0;
        put_seat(p + 16, &orders[i].seat);
    }
    return (int)need;
}

int ctp_decode_order_res(const uint8_t *pl, size_t len,
                         ctp_order_entry_t *orders, size_t cap, size_t *count)
{
    if (len < CTP_ORDER_RES_HEAD || !all_zero(pl + 2, 2))
        return -1;
    size_t n = ctp_get_u16(pl);
    if (len != CTP_ORDER_RES_HEAD + n * CTP_ORDER_ENTRY_SIZE || n > cap)
        return -1;
    const uint8_t *p = pl + CTP_ORDER_RES_HEAD;
    for (size_t i = 0; i < n; i++, p += CTP_ORDER_ENTRY_SIZE) {
        if (p[15] != 0)
            return -1;
        orders[i].order_id = ctp_get_u32(p);
        orders[i].date     = ctp_get_u32(p + 4);
        orders[i].train_id = ctp_get_u32(p + 8);
        orders[i].from     = p[12];
        orders[i].to       = p[13];
        orders[i].state    = p[14];
        get_seat(p + 16, &orders[i].seat);
    }
    *count = n;
    return 0;
}
