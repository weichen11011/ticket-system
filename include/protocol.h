/*
 * protocol.h — Custom Ticket Protocol (CTP) v2：高鐵訂票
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
#define CTP_VERSION      2u
#define CTP_HEADER_SIZE  16u
#define CTP_CRC_OFFSET   12u       /* CRC 欄位在 Header 中的位移 */
#define CTP_MAX_BODY     4096u
#define CTP_MAX_PACKET   (CTP_HEADER_SIZE + CTP_MAX_BODY)

#define CTP_MAX_USERNAME 32u
#define CTP_MAX_PASSWORD 64u

/* ---- OpCode ---- */
typedef enum {
    CTP_OP_LOGIN     = 0x01,  /* body: u8 ulen, user, u8 plen, pass   */
    CTP_OP_QUERY     = 0x02,  /* body: ctp_query_req_t（12 B）        */
    CTP_OP_BOOK      = 0x03,  /* body: ctp_book_req_t（16 B）         */
    CTP_OP_CANCEL    = 0x04,  /* body: u32 order_id                   */
    CTP_OP_ORDER     = 0x05,  /* body: u32 date（0 = 所有日期）       */
    CTP_OP_HEARTBEAT = 0x06,  /* body: empty                          */
    CTP_OP_LOGOUT    = 0x07,  /* body: empty                          */
    CTP_OP_TRAINS    = 0x08,  /* body: ctp_trains_req_t（8 B）        */
    CTP_OP_RESPONSE  = 0x80,  /* body: u16 status + result fields     */
    CTP_OP_ERROR     = 0xFF   /* body: u16 status                     */
} ctp_opcode_t;

/* ---- 狀態碼（u16，放在 RESPONSE / ERROR Body 開頭） ---- */
typedef enum {
    CTP_ST_OK             = 0,
    CTP_ST_SOLD_OUT       = 1,   /* 已售罄                         */
    CTP_ST_ALREADY_BOOKED = 2,   /* 該帳號在同車次同日已有有效訂單 */
    CTP_ST_NOT_OWNER      = 3,   /* 訂單不屬於該帳號或已取消       */
    CTP_ST_AUTH_REQUIRED  = 4,   /* 未登入                         */
    CTP_ST_AUTH_FAIL      = 5,   /* 登入失敗                       */
    CTP_ST_BAD_CRC        = 6,   /* 校驗錯誤                       */
    CTP_ST_TOO_LARGE      = 7,   /* Body 超過上限                  */
    CTP_ST_BUSY           = 8,   /* 鎖等待逾時 / Worker 連線已滿   */
    CTP_ST_BAD_MAGIC      = 9,   /* Magic 不符（非 CTP 流量）      */
    CTP_ST_BAD_VERSION    = 10,  /* 不支援的協定版本               */
    CTP_ST_BAD_REQUEST    = 11,  /* 未知 OpCode / Body 格式錯誤    */
    CTP_ST_NOT_FOUND      = 12,  /* 日期不在販售範圍 / 車次不存在  */
    CTP_ST_INTERNAL       = 13,  /* 伺服器內部錯誤                 */
    CTP_ST_INVALID_ROUTE  = 14,  /* 站號錯、起訖相同、方向不合     */
    CTP_ST_NOT_SUPPORTED  = 15   /* 格式正確但此版 Server 尚未提供 */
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

/* 讀取只有一個 u32 的 Body（CANCEL 的 order_id、ORDER 的 date）；長度不符回傳 -1 */
int ctp_decode_u32_body(const uint8_t *body, size_t len, uint32_t *out);

/* 從 RESPONSE / ERROR body 取出狀態碼；長度不足回傳 -1 */
int ctp_decode_status(const uint8_t *body, size_t len, uint16_t *status);

#define CTP_ORDER_ACTIVE    1u
#define CTP_ORDER_CANCELLED 2u

/* ================================================================== */
/* v2：車站、車次、日期                                                */
/* ================================================================== */

/* 站號依路線順序，固定不變（Client 不必問 Server 就能顯示站名） */
enum {
    CTP_STN_TAIPEI = 1, CTP_STN_TAOYUAN, CTP_STN_HSINCHU, CTP_STN_TAICHUNG,
    CTP_STN_CHIAYI, CTP_STN_TAINAN, CTP_STN_KAOHSIUNG
};
#define CTP_STATION_COUNT 7u
#define CTP_LEG_COUNT     (CTP_STATION_COUNT - 1u)   /* 相鄰兩站之間的區段數 */

#define CTP_CLASS_ANY       0u   /* 只用在請求 */
#define CTP_CLASS_STANDARD  1u
#define CTP_CLASS_BUSINESS  2u

#define CTP_SEAT_PREF_NONE   0u
#define CTP_SEAT_PREF_WINDOW 1u
#define CTP_SEAT_PREF_AISLE  2u

#define CTP_QTY_MAX         9u
#define CTP_DATE_DEFAULT    0u   /* TRAINS：Server 目前預設販售的那一天 */
#define CTP_DATE_ALL        0u   /* ORDER：所有日期 */

/* 站號 1..7 才合法 */
int         ctp_station_valid(uint8_t id);
/* 英文站名；不合法回傳 "?" */
const char *ctp_station_name(uint8_t id);
/* 車次單號南下（站號遞增），雙號北上 */
int         ctp_train_southbound(uint32_t train_id);
/* 行車方向與車次相符（from、to 必須合法且不同）才回傳 1 */
int         ctp_route_matches_train(uint32_t train_id, uint8_t from, uint8_t to);
/*
 * from→to 佔用的區段遮罩：bit k（0 起算）代表站 k+1 到站 k+2 之間的區段。
 * 南下北上同一套；from、to 不合法或相同時回傳 0。
 */
uint8_t     ctp_leg_mask(uint8_t from, uint8_t to);
/* YYYYMMDD 是否為真實存在的日期（含閏年），年份 1..9999 */
int         ctp_date_valid(uint32_t yyyymmdd);

/* ================================================================== */
/* v2：請求 Body                                                       */
/* ================================================================== */
/*
 * decode 一律回傳 CTP_ST_OK 或 CTP_ST_BAD_REQUEST，只檢查「共同規則」第 1 條：
 * 長度、保留位元組為 0、數值範圍、QUERY/BOOK 的 date 不得為 0。
 * 站號、日期是否販售、車次是否存在、方向等留給 Server 依檢查順序判斷。
 * encode 回傳 body 長度；cap 不足回傳 -1。
 */
#define CTP_TRAINS_REQ_SIZE 8u
#define CTP_QUERY_REQ_SIZE  12u
#define CTP_BOOK_REQ_SIZE   16u

typedef struct {
    uint32_t date;          /* YYYYMMDD；0 = 預設販售日 */
    uint8_t  from, to;
} ctp_trains_req_t;

typedef struct {
    uint32_t date;          /* YYYYMMDD，不得為 0 */
    uint32_t train_id;
    uint8_t  from, to;
    uint8_t  cls;           /* 0 = 不限 */
} ctp_query_req_t;

typedef struct {
    uint32_t date;          /* YYYYMMDD，不得為 0 */
    uint32_t train_id;
    uint8_t  from, to;
    uint8_t  cls;           /* 0 = 不限 */
    uint8_t  seat_pref;     /* 0 = 無、1 = 靠窗、2 = 靠走道 */
    uint8_t  qty;           /* 1..9 */
} ctp_book_req_t;

int          ctp_encode_trains_req(uint8_t *out, size_t cap, const ctp_trains_req_t *r);
ctp_status_t ctp_decode_trains_req(const uint8_t *body, size_t len, ctp_trains_req_t *r);
int          ctp_encode_query_req(uint8_t *out, size_t cap, const ctp_query_req_t *r);
ctp_status_t ctp_decode_query_req(const uint8_t *body, size_t len, ctp_query_req_t *r);
int          ctp_encode_book_req(uint8_t *out, size_t cap, const ctp_book_req_t *r);
ctp_status_t ctp_decode_book_req(const uint8_t *body, size_t len, ctp_book_req_t *r);

/* ================================================================== */
/* v2：RESPONSE 結果欄位（緊接在 u16 status 之後）                     */
/* ================================================================== */
/*
 *   LOGIN    OK       : u32 user_id
 *   TRAINS   OK       : u16 count, u32 date, u32 first_date, u32 last_date,
 *                       count × 16 B 班次資料
 *   QUERY    OK       : u32 train_id, u32 remaining, u32 total
 *   BOOK     OK       : u32 remaining, u8 count, 3 B 保留, count × 8 B 已訂座位
 *   BOOK     SOLD_OUT : u32 remaining（少於 qty，沒有訂到任何座位）
 *   CANCEL   OK       : u32 order_id, u32 remaining（該車次、路段、等級）
 *   ORDER    OK       : u16 count, 2 B 保留, count × 20 B 訂單項目
 *   HEARTBEAT / LOGOUT OK : 無
 * 錯誤狀態一律可以只帶 status。
 *
 * encode 寫的是 status 之後的部分（交給 ctp_build_response / connbuf_tx_response），
 * 回傳長度，cap 不足或筆數超過上限回傳 -1。
 * decode 讀的也是 status 之後的部分；長度不符或保留位元組不為 0 回傳 -1。
 */
#define CTP_TRAIN_ENTRY_SIZE  16u
#define CTP_BOOKED_SEAT_SIZE  8u
#define CTP_ORDER_ENTRY_SIZE  20u
#define CTP_TRAINS_RES_HEAD   14u   /* count + date + first_date + last_date */
#define CTP_BOOK_RES_HEAD     8u    /* remaining + count + 保留 */
#define CTP_ORDER_RES_HEAD    4u    /* count + 保留 */
#define CTP_QUERY_RES_SIZE    12u
#define CTP_CANCEL_RES_SIZE   8u

/* 4096 B Body 扣掉 status 與標頭後放得下的筆數 */
#define CTP_TRAINS_MAX ((CTP_MAX_BODY - 2u - CTP_TRAINS_RES_HEAD) / CTP_TRAIN_ENTRY_SIZE) /* 255 */
#define CTP_ORDERS_MAX ((CTP_MAX_BODY - 2u - CTP_ORDER_RES_HEAD) / CTP_ORDER_ENTRY_SIZE)  /* 204 */
#define CTP_BOOK_SEATS_MAX CTP_QTY_MAX

/* 座位：車廂 1..12、排 1..20、座位 ASCII 'A'..'E'、等級 1 或 2 */
typedef struct {
    uint8_t car, row;
    char    seat;
    uint8_t cls;
} ctp_seat_t;

typedef struct {
    uint32_t train_id;
    uint16_t depart;        /* 在 from 站的發車時間，午夜起算分鐘；>= 1440 為隔天 */
    uint16_t arrive;        /* 在 to 站的到站時間 */
    uint32_t left_standard;
    uint32_t left_business;
} ctp_train_entry_t;

typedef struct {
    uint32_t   order_id;
    ctp_seat_t seat;
} ctp_booked_seat_t;

typedef struct {
    uint32_t   order_id;
    uint32_t   date;
    uint32_t   train_id;
    uint8_t    from, to;
    uint8_t    state;       /* CTP_ORDER_ACTIVE / CTP_ORDER_CANCELLED */
    ctp_seat_t seat;
} ctp_order_entry_t;

typedef struct {
    uint32_t date, first_date, last_date;
} ctp_trains_dates_t;

int ctp_encode_trains_res(uint8_t *out, size_t cap, const ctp_trains_dates_t *d,
                          const ctp_train_entry_t *trains, size_t count);
int ctp_decode_trains_res(const uint8_t *pl, size_t len, ctp_trains_dates_t *d,
                          ctp_train_entry_t *trains, size_t cap, size_t *count);

int ctp_encode_query_res(uint8_t *out, size_t cap, uint32_t train_id,
                         uint32_t remaining, uint32_t total);
int ctp_decode_query_res(const uint8_t *pl, size_t len, uint32_t *train_id,
                         uint32_t *remaining, uint32_t *total);

int ctp_encode_book_res(uint8_t *out, size_t cap, uint32_t remaining,
                        const ctp_booked_seat_t *seats, size_t count);
int ctp_decode_book_res(const uint8_t *pl, size_t len, uint32_t *remaining,
                        ctp_booked_seat_t *seats, size_t cap, size_t *count);

int ctp_encode_order_res(uint8_t *out, size_t cap,
                         const ctp_order_entry_t *orders, size_t count);
int ctp_decode_order_res(const uint8_t *pl, size_t len,
                         ctp_order_entry_t *orders, size_t cap, size_t *count);

#endif /* CTP_PROTOCOL_H */
