#include "server_b.h"
#include "netutil.h"
#include "logger.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>
/* epoll 的前兩個事件標籤保留給監聽與訊號，其餘對應連線槽。 */
#define LISTENER 0u
#define SIGNAL_FD 1u
#define FIRST_CONN 2u
#define EVENTS 64

/* 每個 Worker 各自管理 epoll、連線槽與排空期限。 */
typedef struct {
    int ep, listener, sfd, count, registered, draining;
    uint64_t deadline;
    BConn *c;
} Worker;
/* 註冊或移除共用 listener，以 EPOLLEXCLUSIVE 減少同時喚醒。 */
static int listener_set(Worker *w, int enable)
{
    if (enable == w->registered)
        return 0;
    struct epoll_event ev = {.events = EPOLLIN | EPOLLEXCLUSIVE, .data.u32 = LISTENER};
    if (epoll_ctl(w->ep, enable ? EPOLL_CTL_ADD : EPOLL_CTL_DEL, w->listener, enable ? &ev : NULL) <
        0)
        return -1;
    w->registered = enable;
    return 0;
}
/* 回收連線槽。若曾因滿載暫停接入，在空出位置後恢復監聽。 */
static void close_conn(Worker *w, unsigned i, const char *why)
{
    BConn *c = &w->c[i];
    if (c->fd < 0)
        return;
    log_debug(0, "close fd=%d %s", c->fd, why);
    epoll_ctl(w->ep, EPOLL_CTL_DEL, c->fd, NULL);
    close(c->fd);
    c->fd = -1;
    w->count--;
    if (!w->draining && !w->registered && listener_set(w, 1) < 0) {
        log_error(0, "listener rearm failed");
        w->draining = 1;
        w->deadline = nu_now_ms();
    }
}
/* 有待送資料才監看 EPOLLOUT，排空時停止讀取新的請求。 */
static int update(Worker *w, unsigned i)
{
    BConn *c = &w->c[i];
    unsigned events = EPOLLRDHUP;
    if (!c->closing && !w->draining)
        events |= EPOLLIN;
    if (connbuf_tx_pending(&c->cb.tx))
        events |= EPOLLOUT;
    if (events == c->registered_events)
        return 0;
    struct epoll_event ev = {.events = events, .data.u32 = i + FIRST_CONN};
    if (epoll_ctl(w->ep, EPOLL_CTL_MOD, c->fd, &ev) < 0)
        return -1;
    c->registered_events = events;
    return 0;
}
/* 送出排隊的回應，依實際寫入進展更新逾時計時。 */
static int flush(Worker *w, unsigned i)
{
    BConn *c = &w->c[i];
    size_t before = connbuf_tx_pending(&c->cb.tx);
    cb_tx_t r = connbuf_tx_flush(&c->cb.tx, c->fd);
    if (r == CB_TX_ERROR) {
        close_conn(w, i, "send error");
        return -1;
    }
    if (r == CB_TX_DONE) {
        c->write_since = 0;
        if (c->closing || w->draining) {
            close_conn(w, i, "drained");
            return -1;
        }
    } else if (!c->write_since || connbuf_tx_pending(&c->cb.tx) < before)
        c->write_since = nu_now_ms();
    if (update(w, i) < 0) {
        close_conn(w, i, "epoll MOD");
        return -1;
    }
    return 0;
}
/* 讀入 TCP 資料並組成完整 CTP 封包，再分派或排入錯誤回應。 */
static void readable(Worker *w, unsigned i)
{
    BConn *c =
        &w->c[i]; /* Budget limits one continuously readable client. Level-triggered epoll wakes us again. */
    for (int round = 0; round < 8 && !c->closing; round++) {
        size_t nr = 0;
        cb_io_t io = connbuf_rx_read(&c->cb.rx, c->fd, &nr);
        if (nr)
            c->last_ms = nu_now_ms();
        if (io == CB_IO_ERROR) {
            close_conn(w, i, "recv error");
            return;
        }
        for (;;) {
            ctp_packet_t p = {0};
            ctp_status_t st = CTP_ST_OK;
            cb_rx_t r = connbuf_rx_next(&c->cb.rx, &p, &st);
            if (r == CB_RX_NEED_MORE)
                break;
            int rc = r == CB_RX_PACKET ? b_dispatch(c, &p)
                                       : connbuf_tx_error(&c->cb.tx, p.hdr.request_id, st);
            if (rc < 0) {
                close_conn(w, i, "TX buffer full");
                return;
            }
            if (r == CB_RX_FATAL) {
                c->closing = 1;
                break;
            }
        }
        if (io == CB_IO_EOF)
            c->closing = 1;
        if (flush(w, i) < 0)
            return;
        if (io != CB_IO_OK || c->closing)
            break;
    }
}
/* 批次接入 Socket，初始化各連線的緩衝與登入狀態。 */
static void accept_new(Worker *w)
{ /* One bounded accept batch reduces worker monopolization. Full workers remove listener instead of stealing connections. */
    for (int n = 0; n < 16 && w->count < B_MAX_CONN; n++) {
        int fd = accept4(w->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                log_warn(0, "accept error errno=%d", errno);
            break;
        }
        unsigned i = 0;
        while (i < B_MAX_CONN && w->c[i].fd >= 0)
            i++;
        if (i == B_MAX_CONN) {
            close(fd);
            break;
        }
        BConn *c = &w->c[i];
        c->fd = fd;
        c->closing = 0;
        c->registered_events = EPOLLIN | EPOLLRDHUP;
        c->last_ms = nu_now_ms();
        c->write_since = 0;
        connbuf_init(&c->cb);
        session_init(&c->session);
        (void)nu_set_nodelay(fd);
        struct epoll_event ev = {.events = c->registered_events, .data.u32 = i + FIRST_CONN};
        if (epoll_ctl(w->ep, EPOLL_CTL_ADD, fd, &ev) < 0) {
            close(fd);
            c->fd = -1;
            continue;
        }
        w->count++;
        log_debug(0, "accept fd=%d active=%d", fd, w->count);
    }
    if (w->count == B_MAX_CONN && listener_set(w, 0) < 0) {
        log_error(0, "listener disarm failed");
        w->draining = 1;
        w->deadline = nu_now_ms();
    }
}
/* 停止接入，並在期限內送完既有連線已排隊的回應。 */
static void drain(Worker *w)
{
    if (w->draining)
        return;
    w->draining = 1;
    w->deadline = nu_now_ms() + B_DRAIN_MS;
    (void)listener_set(w, 0);
    /* Close the listen socket now, not at exit: after a Master crash a new
     * server can bind the port while this Worker finishes its replies. */
    close(w->listener);
    w->listener = -1;
    for (unsigned i = 0; i < B_MAX_CONN; i++)
        if (w->c[i].fd >= 0) {
            w->c[i].closing = 1;
            (void)flush(w, i);
        }
}
/* 每個 Worker 在自己的事件迴圈中處理 I/O、逾時與關機。 */
int b_worker(int listener, const BConfig *cfg, int index, int admin_fd)
{
    char role[32];
    snprintf(role, sizeof role, "worker-%d", index);
    log_set_role(role);
    Worker w = {.ep = -1, .listener = listener, .sfd = -1};
    int rc = 1;
    w.c = calloc(B_MAX_CONN, sizeof *w.c);
    if (!w.c)
        goto out;
    for (unsigned i = 0; i < B_MAX_CONN; i++)
        w.c[i].fd = -1;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) < 0)
        goto out;
    /* 讓關機訊號與監聽 Socket 由同一個 epoll 監看。 */
    w.sfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    w.ep = epoll_create1(EPOLL_CLOEXEC);
    if (w.sfd < 0 || w.ep < 0)
        goto out;
    struct epoll_event se = {.events = EPOLLIN, .data.u32 = SIGNAL_FD};
    if (epoll_ctl(w.ep, EPOLL_CTL_ADD, w.sfd, &se) < 0 || listener_set(&w, 1) < 0)
        goto out;
    log_info(0, "worker ready");
    uint64_t last = nu_now_ms();
    struct epoll_event ev[EVENTS];
    if (admin_fd >= 0)
        b_admin_worker(admin_fd, index, w.c, last);
    while (!w.draining || w.count) {
        int n = epoll_wait(w.ep, ev, EVENTS, 250);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            goto out;
        }
        /* Signals first, then existing clients, then accepts: no reuse of stale slot events in this batch. */
        for (int j = 0; j < n; j++)
            if (ev[j].data.u32 == SIGNAL_FD) {
                struct signalfd_siginfo si;
                while (read(w.sfd, &si, sizeof si) == sizeof si) {
                }
                drain(&w);
            }
        for (int j = 0; j < n; j++) {
            /* 服務現有連線的讀寫，並在對端關閉後清理連線槽。 */
            unsigned tag = ev[j].data.u32;
            if (tag < FIRST_CONN || tag >= FIRST_CONN + B_MAX_CONN)
                continue;
            unsigned i = tag - FIRST_CONN;
            BConn *c = &w.c[i];
            if (c->fd < 0)
                continue;
            uint32_t e = ev[j].events;
            if (e & EPOLLERR) {
                close_conn(&w, i, "socket error");
                continue;
            }
            if (!w.draining && !c->closing && (e & (EPOLLIN | EPOLLRDHUP | EPOLLHUP)))
                readable(&w, i);
            else if (c->fd >= 0 && (e & EPOLLOUT))
                flush(&w, i);
            if (c->fd >= 0 && (e & (EPOLLHUP | EPOLLRDHUP)) && c->closing &&
                !connbuf_tx_pending(&c->cb.tx))
                close_conn(&w, i, "peer closed");
        }
        for (int j = 0; j < n; j++)
            if (ev[j].data.u32 == LISTENER && !w.draining && w.registered)
                accept_new(&w);
        /* 每秒檢查逾時，記錄連線數並更新選用的管理快照。 */
        uint64_t now = nu_now_ms();
        if (now - last >= 1000) {
            for (unsigned i = 0; i < B_MAX_CONN; i++)
                if (w.c[i].fd >= 0) {
                    const char *why = b_timeout(&w.c[i], cfg, now);
                    if (why)
                        close_conn(&w, i, why);
                }
            log_info(0, "active=%d", w.count);
            if (admin_fd >= 0)
                b_admin_worker(admin_fd, index, w.c, now);
            last = now;
        }
        if (w.draining && now >= w.deadline)
            break;
    }
    rc = 0;
/* 啟動失敗、排空完成或逾期退出都在此釋放 Worker 資源。 */
out:
    if (w.c) {
        for (unsigned i = 0; i < B_MAX_CONN; i++)
            if (w.c[i].fd >= 0)
                close(w.c[i].fd);
        free(w.c);
    }
    if (w.ep >= 0)
        close(w.ep);
    if (w.sfd >= 0)
        close(w.sfd);
    if (w.listener >= 0)
        close(w.listener);
    log_info(0, "worker exit rc=%d", rc);
    return rc;
}
