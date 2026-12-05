/*
 * mock_server.c — 協定測試用的最小 epoll 伺服器（D）
 *
 * 用途：
 *   1. 在 B / C 完成前，讓 tests/test_protocol.py 以真實 TCP 驗證 libnetutil
 *   2. 給 B 參考 connbuf 在 epoll 事件迴圈中的接法
 *
 * 不是正式 Server：單一行程、票務只是一個整數，不做 IPC。
 *
 *   ./build/mock_server [-p port] [-t partial_timeout_ms] [-i idle_timeout_ms]
 */
#include "connbuf.h"
#include "logger.h"
#include "netutil.h"
#include "protocol.h"
#include "security.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAX_CONN   256
#define MAX_EVENTS 64

typedef struct {
    int       fd;             /* -1 = 空槽 */
    int       closing;        /* 送完待送資料後關閉 */
    int       want_out;       /* 目前是否已註冊 EPOLLOUT */
    uint64_t  last_active_ms;
    session_t sess;
    connbuf_t cb;
} conn_t;

static conn_t   g_conns[MAX_CONN];
static int      g_ep;
static uint32_t g_remaining = 50;
static uint32_t g_next_order = 1;
static uint32_t g_order_of_user[SEC_DEFAULT_ACCOUNTS + 1];
static int      g_partial_timeout_ms = 3000;
static int      g_idle_timeout_ms = 15000;

static void conn_close(conn_t *c, const char *why)
{
    log_info(LOG_NO_REQ, "close fd=%d user=%s (%s)", c->fd,
             c->sess.authenticated ? c->sess.username : "-", why);
    epoll_ctl(g_ep, EPOLL_CTL_DEL, c->fd, NULL);
    close(c->fd);
    c->fd = -1;
}

static void conn_update_events(conn_t *c)
{
    int need_out = connbuf_tx_pending(&c->cb.tx) > 0;
    if (need_out == c->want_out)
        return;
    struct epoll_event ev = { .events = EPOLLIN | (need_out ? EPOLLOUT : 0),
                              .data.ptr = c };
    epoll_ctl(g_ep, EPOLL_CTL_MOD, c->fd, &ev);
    c->want_out = need_out;
}

/* 送出；回傳 -1 表示連線已關閉 */
static int conn_flush(conn_t *c)
{
    cb_tx_t t = connbuf_tx_flush(&c->cb.tx, c->fd);
    if (t == CB_TX_ERROR) {
        conn_close(c, "send error");
        return -1;
    }
    if (t == CB_TX_DONE && c->closing) {
        conn_close(c, "after error reply");
        return -1;
    }
    conn_update_events(c);
    return 0;
}

static void handle_request(conn_t *c, const ctp_packet_t *p)
{
    const ctp_header_t *h = &p->hdr;
    connbuf_tx_t *tx = &c->cb.tx;
    uint8_t pl[16];
    uint32_t v;

    log_packet(LV_DEBUG, "RX", h);

    ctp_status_t st = session_authorize(&c->sess, h->opcode);
    if (st != CTP_ST_OK) {
        log_info(h->request_id, "%s rejected: %s", ctp_opcode_name(h->opcode),
                 ctp_status_name(st));
        connbuf_tx_error(tx, h->request_id, st);
        return;
    }

    switch (h->opcode) {
    case CTP_OP_LOGIN:
        st = session_login(&c->sess, p->body, h->length);
        log_info(h->request_id, "LOGIN %s", ctp_status_name(st));
        if (st == CTP_ST_OK) {
            ctp_put_u32(pl, c->sess.user_id);
            connbuf_tx_response(tx, h->request_id, st, pl, 4);
        } else {
            connbuf_tx_response(tx, h->request_id, st, NULL, 0);
        }
        break;

    case CTP_OP_HEARTBEAT:
        connbuf_tx_response(tx, h->request_id, CTP_ST_OK, NULL, 0);
        break;

    case CTP_OP_LOGOUT:
        session_logout(&c->sess);
        connbuf_tx_response(tx, h->request_id, CTP_ST_OK, NULL, 0);
        break;

    case CTP_OP_QUERY:
        if (ctp_decode_u32_body(p->body, h->length, &v) < 0) {
            connbuf_tx_error(tx, h->request_id, CTP_ST_BAD_REQUEST);
            break;
        }
        ctp_put_u32(pl, v);
        ctp_put_u32(pl + 4, g_remaining);
        ctp_put_u32(pl + 8, 50);
        connbuf_tx_response(tx, h->request_id, CTP_ST_OK, pl, 12);
        break;

    case CTP_OP_BOOK: {
        if (ctp_decode_u32_body(p->body, h->length, &v) < 0) {
            connbuf_tx_error(tx, h->request_id, CTP_ST_BAD_REQUEST);
            break;
        }
        uint32_t uid = c->sess.user_id;
        if (uid <= SEC_DEFAULT_ACCOUNTS && g_order_of_user[uid]) {
            st = CTP_ST_ALREADY_BOOKED;
            connbuf_tx_response(tx, h->request_id, st, NULL, 0);
        } else if (g_remaining == 0) {
            st = CTP_ST_SOLD_OUT;
            ctp_put_u32(pl, 0);
            connbuf_tx_response(tx, h->request_id, st, pl, 4);
        } else {
            st = CTP_ST_OK;
            g_remaining--;
            uint32_t oid = g_next_order++;
            if (uid <= SEC_DEFAULT_ACCOUNTS)
                g_order_of_user[uid] = oid;
            ctp_put_u32(pl, oid);
            ctp_put_u32(pl + 4, g_remaining);
            connbuf_tx_response(tx, h->request_id, st, pl, 8);
        }
        log_info(h->request_id, "BOOK %s -> %s", c->sess.username, ctp_status_name(st));
        break;
    }

    case CTP_OP_CANCEL:
    case CTP_OP_ORDER:
        /* 票務由 C 實作；mock 只回 BAD_REQUEST 以外的合法格式 */
        if (ctp_decode_u32_body(p->body, h->length, &v) < 0) {
            connbuf_tx_error(tx, h->request_id, CTP_ST_BAD_REQUEST);
            break;
        }
        if (h->opcode == CTP_OP_ORDER) {
            uint32_t oid = c->sess.user_id <= SEC_DEFAULT_ACCOUNTS
                               ? g_order_of_user[c->sess.user_id] : 0;
            ctp_put_u32(pl, oid ? 1 : 0);
            ctp_put_u32(pl + 4, oid);
            ctp_put_u32(pl + 8, v);
            ctp_put_u32(pl + 12, CTP_ORDER_ACTIVE);
            connbuf_tx_response(tx, h->request_id, CTP_ST_OK, pl, oid ? 16 : 4);
        } else {
            connbuf_tx_response(tx, h->request_id, CTP_ST_NOT_OWNER, NULL, 0);
        }
        break;

    default:
        connbuf_tx_error(tx, h->request_id, CTP_ST_BAD_REQUEST);
    }
}

static void on_readable(conn_t *c)
{
    for (;;) {
        size_t nread;
        cb_io_t io = connbuf_rx_read(&c->cb.rx, c->fd, &nread);
        if (nread > 0)
            c->last_active_ms = nu_now_ms();

        ctp_packet_t p;
        ctp_status_t st;
        cb_rx_t r;
        while (!c->closing &&
               (r = connbuf_rx_next(&c->cb.rx, &p, &st)) != CB_RX_NEED_MORE) {
            if (r == CB_RX_PACKET) {
                handle_request(c, &p);
            } else if (r == CB_RX_BAD_CRC) {
                log_warn(p.hdr.request_id, "BAD_CRC op=%s", ctp_opcode_name(p.hdr.opcode));
                connbuf_tx_error(&c->cb.tx, p.hdr.request_id, st);
            } else {
                log_warn(p.hdr.request_id, "%s -> closing", ctp_status_name(st));
                connbuf_tx_error(&c->cb.tx, p.hdr.request_id, st);
                c->closing = 1;
            }
        }
        if (io == CB_IO_EOF) {
            conn_close(c, "peer closed");
            return;
        }
        if (io == CB_IO_ERROR) {
            conn_close(c, "recv error");
            return;
        }
        if (io == CB_IO_AGAIN || c->closing)
            break;
        /* CB_IO_OK：緩衝滿了，處理後再讀 */
    }
    conn_flush(c);
}

static void on_accept(int lfd)
{
    for (;;) {
        int fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0)
            return;   /* EAGAIN 或錯誤 */
        conn_t *c = NULL;
        for (int i = 0; i < MAX_CONN; i++)
            if (g_conns[i].fd < 0) { c = &g_conns[i]; break; }
        if (!c) {
            uint8_t out[32];
            int n = ctp_build_error(out, sizeof(out), 0, CTP_ST_BUSY);
            (void)!write(fd, out, (size_t)n);
            close(fd);
            log_warn(LOG_NO_REQ, "connection limit reached, BUSY");
            continue;
        }
        nu_set_nodelay(fd);
        c->fd = fd;
        c->closing = 0;
        c->want_out = 0;
        c->last_active_ms = nu_now_ms();
        session_init(&c->sess);
        connbuf_init(&c->cb);
        struct epoll_event ev = { .events = EPOLLIN, .data.ptr = c };
        epoll_ctl(g_ep, EPOLL_CTL_ADD, fd, &ev);
        log_info(LOG_NO_REQ, "accept fd=%d", fd);
    }
}

/* 每秒掃描：半包逾時、閒置逾時 */
static void sweep_timeouts(void)
{
    uint64_t now = nu_now_ms();
    for (int i = 0; i < MAX_CONN; i++) {
        conn_t *c = &g_conns[i];
        if (c->fd < 0)
            continue;
        uint64_t since = connbuf_rx_partial_since(&c->cb.rx);
        if (since && now - since > (uint64_t)g_partial_timeout_ms)
            conn_close(c, "partial packet timeout");
        else if (now - c->last_active_ms > (uint64_t)g_idle_timeout_ms)
            conn_close(c, "idle timeout");
    }
}

int main(int argc, char **argv)
{
    uint16_t port = 9000;
    int opt;
    while ((opt = getopt(argc, argv, "p:t:i:v")) != -1) {
        switch (opt) {
        case 'p': port = (uint16_t)atoi(optarg); break;
        case 't': g_partial_timeout_ms = atoi(optarg); break;
        case 'i': g_idle_timeout_ms = atoi(optarg); break;
        case 'v': log_set_level(LV_DEBUG); break;
        default:
            fprintf(stderr, "usage: %s [-p port] [-t partial_ms] [-i idle_ms] [-v]\n", argv[0]);
            return 2;
        }
    }
    log_init("mock", NULL, log_get_level());

    for (int i = 0; i < MAX_CONN; i++)
        g_conns[i].fd = -1;

    int lfd = nu_listen_tcp("127.0.0.1", port, 1024, 1);
    if (lfd < 0) {
        log_error(LOG_NO_REQ, "listen :%u failed: %s", port, strerror(errno));
        return 1;
    }

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    int sfd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);

    g_ep = epoll_create1(EPOLL_CLOEXEC);
    epoll_ctl(g_ep, EPOLL_CTL_ADD, lfd, &(struct epoll_event){ .events = EPOLLIN, .data.ptr = &lfd });
    epoll_ctl(g_ep, EPOLL_CTL_ADD, sfd, &(struct epoll_event){ .events = EPOLLIN, .data.ptr = &sfd });

    log_info(LOG_NO_REQ, "listening on 127.0.0.1:%u (partial=%dms idle=%dms)",
             port, g_partial_timeout_ms, g_idle_timeout_ms);
    printf("READY %u\n", port);
    fflush(stdout);

    struct epoll_event evs[MAX_EVENTS];
    uint64_t last_sweep = nu_now_ms();
    for (;;) {
        int n = epoll_wait(g_ep, evs, MAX_EVENTS, 1000);
        if (n < 0 && errno != EINTR)
            break;
        for (int i = 0; i < n; i++) {
            void *ptr = evs[i].data.ptr;
            if (ptr == &lfd) {
                on_accept(lfd);
            } else if (ptr == &sfd) {
                log_info(LOG_NO_REQ, "signal received, shutting down");
                goto out;
            } else {
                conn_t *c = ptr;
                if (c->fd < 0)
                    continue;
                if (evs[i].events & (EPOLLERR | EPOLLHUP) && !(evs[i].events & EPOLLIN)) {
                    conn_close(c, "hangup");
                    continue;
                }
                if (evs[i].events & EPOLLIN)
                    on_readable(c);
                if (c->fd >= 0 && (evs[i].events & EPOLLOUT))
                    conn_flush(c);
            }
        }
        uint64_t now = nu_now_ms();
        if (now - last_sweep >= 1000) {
            sweep_timeouts();
            last_sweep = now;
        }
    }
out:
    for (int i = 0; i < MAX_CONN; i++)
        if (g_conns[i].fd >= 0)
            conn_close(&g_conns[i], "shutdown");
    close(lfd);
    close(sfd);
    close(g_ep);
    return 0;
}
