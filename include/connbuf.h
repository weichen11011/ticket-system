/*
 * connbuf.h — 非阻塞連線的收包 / 送出緩衝與狀態機
 *
 * Server 端每條連線一個 connbuf_t。典型用法（B 的 epoll 事件迴圈）：
 *
 *   EPOLLIN:
 *     r = connbuf_rx_read(&c->cb.rx, fd, &n);
 *     if (r == CB_IO_EOF || r == CB_IO_ERROR) -> 關閉連線
 *     while ((k = connbuf_rx_next(&c->cb.rx, &pkt, &st)) != CB_RX_NEED_MORE) {
 *         if (k == CB_RX_PACKET)  -> 分派請求，回應用 connbuf_tx_response()
 *         if (k == CB_RX_BAD_CRC) -> connbuf_tx_error(..., st)，連線可繼續
 *         if (k == CB_RX_FATAL)   -> connbuf_tx_error(..., st)，送完後關閉
 *     }
 *     若 r == CB_IO_OK（緩衝讀滿、socket 可能還有資料），再讀一次。
 *
 *   有待送資料時：
 *     t = connbuf_tx_flush(&c->cb.tx, fd);
 *     CB_TX_PENDING -> 註冊 EPOLLOUT；CB_TX_DONE -> 取消 EPOLLOUT；
 *     CB_TX_ERROR   -> 關閉連線
 *
 *   定時掃描：
 *     since = connbuf_rx_partial_since(&c->cb.rx);
 *     if (since && now - since > PARTIAL_TIMEOUT_MS) -> 關閉連線
 */
#ifndef CTP_CONNBUF_H
#define CTP_CONNBUF_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "protocol.h"

/* 收包緩衝容量：至少能放一個最大封包，再多留一個方便一次讀多個 */
#define CB_RX_CAP (2u * CTP_MAX_PACKET)
/* 送出緩衝容量：回應都很小，16 KiB 足夠暫存數十個 */
#define CB_TX_CAP (16u * 1024u)

typedef enum {
    CB_STATE_HEADER = 0,   /* 等滿 16 bytes Header */
    CB_STATE_BODY,         /* Header 已驗證，等滿 Body */
    CB_STATE_BROKEN        /* 分框失敗（Magic/Version/Length 錯），不能再解析 */
} cb_state_t;

typedef struct {
    uint8_t      buf[CB_RX_CAP];
    size_t       start;              /* 尚未處理資料的起點 */
    size_t       end;                /* 尚未處理資料的終點 */
    cb_state_t   state;
    ctp_header_t hdr;                /* state == BODY 時有效 */
    uint64_t     partial_since_ms;   /* 緩衝有殘留資料的起始時間；0 = 無 */
    uint64_t     bytes_in;           /* 統計 */
} connbuf_rx_t;

typedef struct {
    uint8_t  buf[CB_TX_CAP];
    size_t   start;
    size_t   end;
    uint64_t bytes_out;              /* 統計 */
} connbuf_tx_t;

typedef struct {
    connbuf_rx_t rx;
    connbuf_tx_t tx;
} connbuf_t;

void connbuf_init(connbuf_t *cb);
void connbuf_rx_init(connbuf_rx_t *rx);
void connbuf_tx_init(connbuf_tx_t *tx);

/* ---------------- 收包 ---------------- */

typedef enum {
    CB_IO_AGAIN = 0,  /* 讀到 EAGAIN：socket 已讀乾（可能讀到 0 或多個 bytes） */
    CB_IO_OK,         /* 緩衝已滿而停止，socket 可能還有資料，處理後再讀 */
    CB_IO_EOF,        /* 對端關閉 */
    CB_IO_ERROR       /* recv 錯誤（errno 保留） */
} cb_io_t;

/* 從非阻塞 fd 讀進緩衝，*nread 回傳本次讀到的位元組數（可為 NULL） */
cb_io_t connbuf_rx_read(connbuf_rx_t *rx, int fd, size_t *nread);

/* 不經 fd 直接餵資料（測試、或呼叫端自己 recv 時用）；回傳接受的位元組數 */
size_t connbuf_rx_feed(connbuf_rx_t *rx, const void *data, size_t len);

typedef enum {
    CB_RX_NEED_MORE = 0, /* 還沒湊滿一個封包 */
    CB_RX_PACKET,        /* *pkt 為完整且 CRC 正確的封包 */
    CB_RX_BAD_CRC,       /* 封包已丟棄；pkt->hdr 可取 request_id 回 BAD_CRC，連線可繼續 */
    CB_RX_FATAL          /* 分框失敗；*err 為 BAD_MAGIC / BAD_VERSION / TOO_LARGE，應回錯誤後關閉 */
} cb_rx_t;

/*
 * 取出下一個封包。pkt->body 指向緩衝內部，在下一次呼叫 connbuf_rx_* 前有效。
 * err 可為 NULL。
 */
cb_rx_t connbuf_rx_next(connbuf_rx_t *rx, ctp_packet_t *pkt, ctp_status_t *err);

/* 緩衝內有「收到一半」的資料時，回傳開始等待的時間（單調時鐘 ms）；否則 0 */
uint64_t connbuf_rx_partial_since(const connbuf_rx_t *rx);
/* 尚未處理的位元組數 */
size_t   connbuf_rx_buffered(const connbuf_rx_t *rx);

/* ---------------- 送出 ---------------- */

typedef enum {
    CB_TX_DONE = 0,   /* 緩衝已全部送出 */
    CB_TX_PENDING,    /* 還有資料（EAGAIN），請註冊 EPOLLOUT */
    CB_TX_ERROR       /* send 錯誤（errno 保留），應關閉連線 */
} cb_tx_t;

/* 加入原始位元組；空間不足回傳 -1（呼叫端應視為對端不讀資料而關閉） */
int connbuf_tx_append(connbuf_tx_t *tx, const void *data, size_t len);

/* 直接在送出緩衝內組封包，省一次複製；空間不足回傳 -1 */
int connbuf_tx_packet(connbuf_tx_t *tx, uint8_t opcode, uint32_t request_id,
                      const void *body, size_t body_len);
int connbuf_tx_response(connbuf_tx_t *tx, uint32_t request_id, uint16_t status,
                        const void *payload, size_t payload_len);
int connbuf_tx_error(connbuf_tx_t *tx, uint32_t request_id, uint16_t status);

/* 盡量送出；不會阻塞 */
cb_tx_t connbuf_tx_flush(connbuf_tx_t *tx, int fd);

size_t connbuf_tx_pending(const connbuf_tx_t *tx);
size_t connbuf_tx_space(const connbuf_tx_t *tx);

#endif /* CTP_CONNBUF_H */
