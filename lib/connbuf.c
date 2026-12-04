/*
 * connbuf.c — 非阻塞收包 / 送出緩衝與狀態機
 *
 * 收包狀態機：HEADER --(湊滿 16B 且 Magic/Version/Length 合法)--> BODY
 *             BODY   --(湊滿 Length bytes，驗 CRC)--> HEADER
 *             任一 Header 檢查失敗 --> BROKEN（分框已失準，只能關閉）
 */
#include "connbuf.h"
#include "netutil.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>

void connbuf_rx_init(connbuf_rx_t *rx)
{
    rx->start = rx->end = 0;
    rx->state = CB_STATE_HEADER;
    memset(&rx->hdr, 0, sizeof(rx->hdr));
    rx->partial_since_ms = 0;
    rx->bytes_in = 0;
}

void connbuf_tx_init(connbuf_tx_t *tx)
{
    tx->start = tx->end = 0;
    tx->bytes_out = 0;
}

void connbuf_init(connbuf_t *cb)
{
    connbuf_rx_init(&cb->rx);
    connbuf_tx_init(&cb->tx);
}

/* ------------------------------------------------------------------ */
/* 收包                                                                */
/* ------------------------------------------------------------------ */

size_t connbuf_rx_buffered(const connbuf_rx_t *rx)
{
    return rx->end - rx->start;
}

uint64_t connbuf_rx_partial_since(const connbuf_rx_t *rx)
{
    return rx->partial_since_ms;
}

/* 把未處理資料搬到緩衝開頭，騰出尾端空間 */
static void rx_compact(connbuf_rx_t *rx)
{
    if (rx->start == 0)
        return;
    size_t n = rx->end - rx->start;
    if (n > 0)
        memmove(rx->buf, rx->buf + rx->start, n);
    rx->start = 0;
    rx->end = n;
}

static void rx_mark_arrival(connbuf_rx_t *rx, size_t before)
{
    if (before == 0 && connbuf_rx_buffered(rx) > 0)
        rx->partial_since_ms = nu_now_ms();
}

size_t connbuf_rx_feed(connbuf_rx_t *rx, const void *data, size_t len)
{
    if (rx->state == CB_STATE_BROKEN)
        return len;  /* 丟棄，連線即將關閉 */
    size_t before = connbuf_rx_buffered(rx);
    if (CB_RX_CAP - rx->end < len)
        rx_compact(rx);
    size_t room = CB_RX_CAP - rx->end;
    size_t n = len < room ? len : room;
    memcpy(rx->buf + rx->end, data, n);
    rx->end += n;
    rx->bytes_in += n;
    rx_mark_arrival(rx, before);
    return n;
}

cb_io_t connbuf_rx_read(connbuf_rx_t *rx, int fd, size_t *nread)
{
    size_t total = 0;
    size_t before = connbuf_rx_buffered(rx);
    cb_io_t result;

    rx_compact(rx);
    for (;;) {
        size_t room = CB_RX_CAP - rx->end;
        if (room == 0) {
            result = CB_IO_OK;
            break;
        }
        ssize_t n = recv(fd, rx->buf + rx->end, room, 0);
        if (n > 0) {
            if (rx->state != CB_STATE_BROKEN) {
                rx->end += (size_t)n;
            }
            total += (size_t)n;
            rx->bytes_in += (size_t)n;
            continue;
        }
        if (n == 0) {
            result = CB_IO_EOF;
            break;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            result = CB_IO_AGAIN;
            break;
        }
        result = CB_IO_ERROR;
        break;
    }
    rx_mark_arrival(rx, before);
    if (nread)
        *nread = total;
    return result;
}

cb_rx_t connbuf_rx_next(connbuf_rx_t *rx, ctp_packet_t *pkt, ctp_status_t *err)
{
    ctp_status_t dummy;
    if (!err)
        err = &dummy;
    *err = CTP_ST_OK;

    if (rx->state == CB_STATE_BROKEN) {
        *err = CTP_ST_BAD_REQUEST;
        return CB_RX_NEED_MORE;
    }

    for (;;) {
        size_t avail = connbuf_rx_buffered(rx);
        const uint8_t *p = rx->buf + rx->start;

        if (rx->state == CB_STATE_HEADER) {
            if (avail < CTP_HEADER_SIZE)
                break;
            ctp_header_decode(p, &rx->hdr);
            ctp_status_t st = ctp_header_validate(&rx->hdr);
            if (st != CTP_ST_OK) {
                pkt->hdr = rx->hdr;
                pkt->body = NULL;
                *err = st;
                rx->state = CB_STATE_BROKEN;
                rx->start = rx->end = 0;
                rx->partial_since_ms = 0;
                return CB_RX_FATAL;
            }
            rx->state = CB_STATE_BODY;
            continue;
        }

        /* CB_STATE_BODY */
        size_t need = CTP_HEADER_SIZE + rx->hdr.length;
        if (avail < need)
            break;

        pkt->hdr = rx->hdr;
        pkt->body = p + CTP_HEADER_SIZE;
        rx->start += need;
        rx->state = CB_STATE_HEADER;

        /* 殘留資料是下一個封包的開頭，從現在開始計時 */
        rx->partial_since_ms = connbuf_rx_buffered(rx) > 0 ? nu_now_ms() : 0;
        if (rx->start == rx->end)
            rx->start = rx->end = 0;  /* 資料仍在 buf 內，只是索引歸零 */

        if (ctp_packet_verify(p, pkt->body) != CTP_ST_OK) {
            *err = CTP_ST_BAD_CRC;
            return CB_RX_BAD_CRC;
        }
        return CB_RX_PACKET;
    }
    return CB_RX_NEED_MORE;
}

/* ------------------------------------------------------------------ */
/* 送出                                                                */
/* ------------------------------------------------------------------ */

size_t connbuf_tx_pending(const connbuf_tx_t *tx)
{
    return tx->end - tx->start;
}

size_t connbuf_tx_space(const connbuf_tx_t *tx)
{
    return CB_TX_CAP - connbuf_tx_pending(tx);
}

static void tx_compact(connbuf_tx_t *tx)
{
    if (tx->start == 0)
        return;
    size_t n = tx->end - tx->start;
    if (n > 0)
        memmove(tx->buf, tx->buf + tx->start, n);
    tx->start = 0;
    tx->end = n;
}

/* 確保尾端至少有 need bytes 連續空間 */
static int tx_reserve(connbuf_tx_t *tx, size_t need)
{
    if (CB_TX_CAP - tx->end >= need)
        return 0;
    tx_compact(tx);
    return CB_TX_CAP - tx->end >= need ? 0 : -1;
}

int connbuf_tx_append(connbuf_tx_t *tx, const void *data, size_t len)
{
    if (tx_reserve(tx, len) < 0)
        return -1;
    memcpy(tx->buf + tx->end, data, len);
    tx->end += len;
    return 0;
}

int connbuf_tx_packet(connbuf_tx_t *tx, uint8_t opcode, uint32_t request_id,
                      const void *body, size_t body_len)
{
    if (tx_reserve(tx, CTP_HEADER_SIZE + body_len) < 0)
        return -1;
    int n = ctp_build_packet(tx->buf + tx->end, CB_TX_CAP - tx->end,
                             opcode, request_id, body, body_len);
    if (n < 0)
        return -1;
    tx->end += (size_t)n;
    return 0;
}

int connbuf_tx_response(connbuf_tx_t *tx, uint32_t request_id, uint16_t status,
                        const void *payload, size_t payload_len)
{
    if (tx_reserve(tx, CTP_HEADER_SIZE + 2 + payload_len) < 0)
        return -1;
    int n = ctp_build_response(tx->buf + tx->end, CB_TX_CAP - tx->end,
                               request_id, status, payload, payload_len);
    if (n < 0)
        return -1;
    tx->end += (size_t)n;
    return 0;
}

int connbuf_tx_error(connbuf_tx_t *tx, uint32_t request_id, uint16_t status)
{
    if (tx_reserve(tx, CTP_HEADER_SIZE + 2) < 0)
        return -1;
    int n = ctp_build_error(tx->buf + tx->end, CB_TX_CAP - tx->end,
                            request_id, status);
    if (n < 0)
        return -1;
    tx->end += (size_t)n;
    return 0;
}

cb_tx_t connbuf_tx_flush(connbuf_tx_t *tx, int fd)
{
    while (tx->start < tx->end) {
        ssize_t n = send(fd, tx->buf + tx->start, tx->end - tx->start,
                         MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            tx->start += (size_t)n;
            tx->bytes_out += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return CB_TX_PENDING;
        return CB_TX_ERROR;
    }
    tx->start = tx->end = 0;
    return CB_TX_DONE;
}
