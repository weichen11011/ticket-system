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
    default:                    return "UNKNOWN_STATUS";
    }
}

int ctp_opcode_is_request(uint8_t opcode)
{
    return opcode >= CTP_OP_LOGIN && opcode <= CTP_OP_LOGOUT;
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
