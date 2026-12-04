/*
 * protocol.h — Custom Ticket Protocol (CTP)
 *
 * 封包 = 固定 16 bytes Header + 0..4096 bytes Body。
 * 多位元組欄位一律 Network Byte Order（big-endian）。
 *
 *   0       2   3   4               8              12              16
 *   +-------+---+---+---------------+---------------+---------------+
 *   | Magic |Ver|Op |    Length     |  Request ID   |     CRC32     |
 *   +-------+---+---+---------------+---------------+---------------+
 *
 * CRC32 = crc32(Header[0..12) || Body)，演算法同 RFC 1952（zlib crc32）。
 */
#ifndef CTP_PROTOCOL_H
#define CTP_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#define CTP_MAGIC        0x4354u   /* 'C''T' */
#define CTP_VERSION      1u
#define CTP_HEADER_SIZE  16u
#define CTP_CRC_OFFSET   12u       /* CRC 欄位在 Header 中的位移 */
#define CTP_MAX_BODY     4096u
#define CTP_MAX_PACKET   (CTP_HEADER_SIZE + CTP_MAX_BODY)

#define CTP_MAX_USERNAME 32u
#define CTP_MAX_PASSWORD 64u

/* ---- OpCode ---- */
typedef enum {
    CTP_OP_LOGIN     = 0x01,  /* body: u8 ulen, user, u8 plen, pass   */
    CTP_OP_QUERY     = 0x02,  /* body: u32 event_id                   */
    CTP_OP_BOOK      = 0x03,  /* body: u32 event_id                   */
    CTP_OP_CANCEL    = 0x04,  /* body: u32 order_id                   */
    CTP_OP_ORDER     = 0x05,  /* body: u32 event_id                   */
    CTP_OP_HEARTBEAT = 0x06,  /* body: empty                          */
    CTP_OP_LOGOUT    = 0x07,  /* body: empty                          */
    CTP_OP_RESPONSE  = 0x80,  /* body: u16 status + result fields     */
    CTP_OP_ERROR     = 0xFF   /* body: u16 status                     */
} ctp_opcode_t;

/* ---- 狀態碼（u16，放在 RESPONSE / ERROR Body 開頭） ---- */
typedef enum {
    CTP_ST_OK             = 0,
    CTP_ST_SOLD_OUT       = 1,   /* 已售罄                         */
    CTP_ST_ALREADY_BOOKED = 2,   /* 該帳號已有有效訂單             */
    CTP_ST_NOT_OWNER      = 3,   /* 訂單不屬於該帳號或已取消       */
    CTP_ST_AUTH_REQUIRED  = 4,   /* 未登入                         */
    CTP_ST_AUTH_FAIL      = 5,   /* 登入失敗                       */
    CTP_ST_BAD_CRC        = 6,   /* 校驗錯誤                       */
    CTP_ST_TOO_LARGE      = 7,   /* Body 超過上限                  */
    CTP_ST_BUSY           = 8,   /* 鎖等待逾時 / Worker 連線已滿   */
    CTP_ST_BAD_MAGIC      = 9,   /* Magic 不符（非 CTP 流量）      */
    CTP_ST_BAD_VERSION    = 10,  /* 不支援的協定版本               */
    CTP_ST_BAD_REQUEST    = 11,  /* 未知 OpCode / Body 格式錯誤    */
    CTP_ST_NOT_FOUND      = 12,  /* 活動不存在                     */
    CTP_ST_INTERNAL       = 13   /* 伺服器內部錯誤                 */
} ctp_status_t;

/* 解碼後的 Header（host byte order） */
typedef struct {
    uint16_t magic;
    uint8_t  version;
    uint8_t  opcode;
    uint32_t length;
    uint32_t request_id;
    uint32_t crc32;
} ctp_header_t;

/* 一個完整封包的檢視；body 指向呼叫端或 connbuf 內部緩衝 */
typedef struct {
    ctp_header_t   hdr;
    const uint8_t *body;
} ctp_packet_t;

/* ---- 名稱（日誌用） ---- */
const char *ctp_opcode_name(uint8_t opcode);
const char *ctp_status_name(uint16_t status);
int         ctp_opcode_is_request(uint8_t opcode);

/* ---- CRC32（RFC 1952 附錄演算法；crc 傳 0 開始，可分段累加） ---- */
uint32_t ctp_crc32(uint32_t crc, const void *buf, size_t len);
/* 對 Header 前 12 bytes + Body 計算封包 CRC */
uint32_t ctp_packet_crc(const uint8_t hdr_raw[CTP_HEADER_SIZE],
                        const uint8_t *body, size_t body_len);

/* ---- 位元組序輔助 ---- */
void     ctp_put_u16(uint8_t *p, uint16_t v);
void     ctp_put_u32(uint8_t *p, uint32_t v);
uint16_t ctp_get_u16(const uint8_t *p);
uint32_t ctp_get_u32(const uint8_t *p);

/* ---- Header 編解碼 ---- */
void ctp_header_encode(const ctp_header_t *h, uint8_t out[CTP_HEADER_SIZE]);
void ctp_header_decode(const uint8_t in[CTP_HEADER_SIZE], ctp_header_t *h);
/* 檢查 Magic / Version / Length 上限；回傳 CTP_ST_OK 或對應錯誤碼 */
ctp_status_t ctp_header_validate(const ctp_header_t *h);
/* 檢查 CRC；回傳 CTP_ST_OK 或 CTP_ST_BAD_CRC */
ctp_status_t ctp_packet_verify(const uint8_t hdr_raw[CTP_HEADER_SIZE],
                               const uint8_t *body);

/*
 * 組出完整封包（Header + Body，含 CRC）。
 * 回傳封包總長度；cap 不足或 body_len > CTP_MAX_BODY 回傳 -1。
 */
int ctp_build_packet(uint8_t *out, size_t cap, uint8_t opcode,
                     uint32_t request_id, const void *body, size_t body_len);

/* RESPONSE：body = u16 status + payload */
int ctp_build_response(uint8_t *out, size_t cap, uint32_t request_id,
                       uint16_t status, const void *payload, size_t payload_len);
/* ERROR：body = u16 status */
int ctp_build_error(uint8_t *out, size_t cap, uint32_t request_id,
                    uint16_t status);

/* ---- 各 OpCode 的 Body 編解碼 ---- */

/* LOGIN body: u8 ulen | user | u8 plen | pass；回傳 body 長度或 -1 */
int ctp_encode_login(uint8_t *out, size_t cap,
                     const char *user, const char *pass);
/* 解析 LOGIN body，user / pass 以 NUL 結尾寫入；格式錯誤回傳 -1 */
int ctp_decode_login(const uint8_t *body, size_t len,
                     char user[CTP_MAX_USERNAME + 1],
                     char pass[CTP_MAX_PASSWORD + 1]);

/* 讀取只有一個 u32 的 Body（QUERY/BOOK/CANCEL/ORDER）；長度不符回傳 -1 */
int ctp_decode_u32_body(const uint8_t *body, size_t len, uint32_t *out);

/* 從 RESPONSE / ERROR body 取出狀態碼；長度不足回傳 -1 */
int ctp_decode_status(const uint8_t *body, size_t len, uint16_t *status);

/*
 * RESPONSE 的結果欄位（緊接在 u16 status 之後，皆為 u32 big-endian）：
 *   LOGIN  OK : user_id
 *   QUERY  OK : event_id, remaining, total
 *   BOOK   OK : order_id, remaining        SOLD_OUT: remaining(=0)
 *   CANCEL OK : order_id, remaining
 *   ORDER  OK : count, 之後 count 筆 { order_id, event_id, state }
 *               state: 1 = ACTIVE, 2 = CANCELLED
 *   HEARTBEAT / LOGOUT OK : 無
 * 錯誤狀態一律可以只帶 status。
 */
#define CTP_ORDER_ACTIVE    1u
#define CTP_ORDER_CANCELLED 2u

#endif /* CTP_PROTOCOL_H */
