/*
 * netutil.h — Socket 封裝、完整收發、讀寫期限
 *
 * Server（B）：nu_listen_tcp()、nu_set_nonblocking()、nu_now_ms()
 * Client（A）：nu_connect_tcp()、nu_set_timeouts()、ctp_send()、ctp_recv()、ctp_call()
 */
#ifndef CTP_NETUTIL_H
#define CTP_NETUTIL_H

#include <stddef.h>
#include <stdint.h>

#include "protocol.h"

/* 回傳碼（負值皆為失敗） */
typedef enum {
    NU_OK      =  0,
    NU_ERR     = -1,  /* 系統呼叫錯誤，errno 保留 */
    NU_EOF     = -2,  /* 對端關閉 */
    NU_TIMEOUT = -3,  /* 讀寫期限到（SO_RCVTIMEO / SO_SNDTIMEO / connect 逾時） */
    NU_PROTO   = -4   /* 收到不合法的 CTP 封包，詳細狀態見 *err */
} nu_result_t;

const char *nu_strerror(int rc);

/* 單調時鐘（毫秒），用於逾時與延遲量測，不受系統時間調整影響 */
uint64_t nu_now_ms(void);
/* 單調時鐘（奈秒），用於壓測延遲 */
uint64_t nu_now_ns(void);

int nu_set_nonblocking(int fd);
/* 阻塞式 socket 的讀寫期限；ms <= 0 表示不設期限 */
int nu_set_timeouts(int fd, int recv_ms, int send_ms);
int nu_set_nodelay(int fd);

/*
 * 建立監聽 socket（SO_REUSEADDR，可選非阻塞）。
 * bind_ip 為 NULL 表示 0.0.0.0。失敗回傳 -1。
 */
int nu_listen_tcp(const char *bind_ip, uint16_t port, int backlog, int nonblocking);

/*
 * 連線到 host:port（IPv4 / 主機名皆可），connect 本身受 timeout_ms 限制。
 * 回傳的 fd 為阻塞模式並已設 TCP_NODELAY。失敗回傳 -1（errno 保留；逾時為 ETIMEDOUT）。
 */
int nu_connect_tcp(const char *host, uint16_t port, int timeout_ms);

/* 阻塞式完整收發：處理 EINTR 與部分收發；回傳 nu_result_t */
int nu_send_all(int fd, const void *buf, size_t len);
int nu_recv_all(int fd, void *buf, size_t len);

/* ---- CTP over 阻塞 socket（Client 用） ---- */

/* 組封包並完整送出 */
int ctp_send(int fd, uint8_t opcode, uint32_t request_id,
             const void *body, size_t body_len);

/*
 * 收一個完整封包：先讀滿 Header、驗證，再讀滿 Body、驗 CRC。
 * body 至少要 CTP_MAX_BODY bytes（或 cap >= hdr.length）。
 * 失敗時回傳 NU_PROTO 並把原因寫入 *err（可為 NULL）。
 */
int ctp_recv(int fd, ctp_header_t *hdr, uint8_t *body, size_t cap,
             ctp_status_t *err);

/*
 * 送出請求並等待相同 Request ID 的 RESPONSE / ERROR。
 * 成功時 *status 為回應狀態碼，payload（status 之後的欄位）複製到 out，
 * *out_len 為其長度。out 可為 NULL（只取狀態碼）。
 */
int ctp_call(int fd, uint8_t opcode, uint32_t request_id,
             const void *body, size_t body_len,
             uint16_t *status, uint8_t *out, size_t out_cap, size_t *out_len);

#endif /* CTP_NETUTIL_H */
