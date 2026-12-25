/*
 * mock_server.c — 協定測試用的最小 epoll 伺服器（D）
 *
 * 用途：
 *   1. 在 B / C 完成前，讓 tests/test_protocol.py 以真實 TCP 驗證 libnetutil
 *   2. 給 B 參考 connbuf 在 epoll 事件迴圈中的接法
 *
 * 不是正式 Server：單一行程、不做 IPC。票務照 CTP v2 第一階段規則實作，
 * 給 A 在 B、C 完成前開發 Client，也是 v2 規則的參考實作：
 *   - 一個販售日（-d，預設 20261224）；34 班車，每站都停，相鄰兩站 30 分鐘
 *   - 南下 101..133、北上 102..134，06:00 起每小時一班
 *   - 每班 50 席（1..12 排 A–D、13 排 A–B），座位依區段遮罩分段販售
 *   - 只有標準車廂、一次 1 張、每人每班車每天 1 筆有效訂單
 *   - 錯誤依 docs/protocol.md「錯誤檢查順序」回應
 *
 * -L（legacy）：QUERY/BOOK/CANCEL/ORDER 改用 v1 的 4 bytes Body 與單一 50 張票，
 * 給還沒改成 v2 的 Client 測試用（tests/test_concurrency.py）。A 改完 v2 後移除。
 *
 *   ./build/mock_server [-p port] [-d YYYYMMDD] [-t partial_ms] [-i idle_ms] [-L] [-v]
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
static int      g_partial_timeout_ms = 3000;
static int      g_idle_timeout_ms = 15000;
static int      g_legacy;

/* ---- v1（-L）：單一活動 50 張票 ---- */
static uint32_t g_remaining = 50;
static uint32_t g_next_order = 1;
static uint32_t g_order_of_user[SEC_DEFAULT_ACCOUNTS + 1];

/* ---- v2 第一階段 ---- */
#define TRAINS_PER_DIR 17          /* 06:00 到 22:00 每小時一班 */
#define TRAIN_COUNT    (2 * TRAINS_PER_DIR)
#define SEATS          50
#define FIRST_DEPART   (6 * 60)
#define LEG_MINUTES    30
#define MAX_ORDERS     8192

typedef struct {
    uint32_t user_id, date, train_id;
    uint8_t  from, to, state, seat;   /* seat = 座位索引 0..49 */
} mock_order_t;

static uint32_t     g_sale_date = 20261224;
static uint8_t      g_seat_mask[TRAIN_COUNT][SEATS];   /* 每個座位已售出的區段 */
static mock_order_t g_orders[MAX_ORDERS];              /* order_id = 索引 + 1 */
static uint32_t     g_order_count;

/* 101..133 → 0..16，102..134 → 17..33；不存在回傳 -1 */
static int train_index(uint32_t id)
{
    if (id >= 101 && id <= 133 && (id & 1u))
        return (int)(id - 101) / 2;
    if (id >= 102 && id <= 134 && !(id & 1u))
        return TRAINS_PER_DIR + (int)(id - 102) / 2;
    return -1;
}

/* 車次在某站的時間（午夜起算分鐘，>= 1440 為隔天） */
static uint16_t time_at(uint32_t id, uint8_t station)
{
    int ti = train_index(id);
    int k = ti % TRAINS_PER_DIR;
    int hops = ctp_train_southbound(id) ? station - CTP_STN_TAIPEI : CTP_STN_KAOHSIUNG - station;
    return (uint16_t)(FIRST_DEPART + 60 * k + LEG_MINUTES * hops);
}

static uint32_t free_seats(int ti, uint8_t legs)
{
    uint32_t n = 0;
    for (int s = 0; s < SEATS; s++)
        n += !(g_seat_mask[ti][s] & legs);
    return n;
}

/* 座位索引 → 1 車 1A、1B、1C、1D、2A……13A、13B */
static ctp_seat_t seat_of(uint8_t idx)
{
    return (ctp_seat_t){ .car = 1, .row = (uint8_t)(idx / 4 + 1),
                         .seat = (char)('A' + idx % 4), .cls = CTP_CLASS_STANDARD };
}

/* 共同規則的檢查順序 3–7（1、2 已由 decode 與 session_authorize 處理） */
static ctp_status_t check_trip(uint32_t date, uint32_t train_id, uint8_t from, uint8_t to,
                               uint8_t cls, uint8_t qty, int *ti)
{
    if (date != g_sale_date)
        return CTP_ST_NOT_FOUND;
    if (!ctp_leg_mask(from, to))
        return CTP_ST_INVALID_ROUTE;
    *ti = train_index(train_id);
    if (*ti < 0)
        return CTP_ST_NOT_FOUND;
    if (!ctp_route_matches_train(train_id, from, to))
        return CTP_ST_INVALID_ROUTE;
    (void)qty;
    if (cls == CTP_CLASS_BUSINESS)
        return CTP_ST_NOT_SUPPORTED;
    return CTP_ST_OK;
}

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

/* -L：v1 的 4 bytes Body、單一 50 張票 */
static void handle_v1(conn_t *c, const ctp_packet_t *p)
{
    const ctp_header_t *h = &p->hdr;
    connbuf_tx_t *tx = &c->cb.tx;
    uint8_t pl[16];
    uint32_t v;
    ctp_status_t st;

    if (h->opcode == CTP_OP_TRAINS ||
        ctp_decode_u32_body(p->body, h->length, &v) < 0) {
        connbuf_tx_error(tx, h->request_id, CTP_ST_BAD_REQUEST);
        return;
    }
    uint32_t uid = c->sess.user_id;
    switch (h->opcode) {
    case CTP_OP_QUERY:
        ctp_put_u32(pl, v);
        ctp_put_u32(pl + 4, g_remaining);
        ctp_put_u32(pl + 8, 50);
        connbuf_tx_response(tx, h->request_id, CTP_ST_OK, pl, 12);
        break;
    case CTP_OP_BOOK:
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
    case CTP_OP_ORDER: {
        uint32_t oid = uid <= SEC_DEFAULT_ACCOUNTS ? g_order_of_user[uid] : 0;
        ctp_put_u32(pl, oid ? 1 : 0);
        ctp_put_u32(pl + 4, oid);
        ctp_put_u32(pl + 8, v);
        ctp_put_u32(pl + 12, CTP_ORDER_ACTIVE);
        connbuf_tx_response(tx, h->request_id, CTP_ST_OK, pl, oid ? 16 : 4);
        break;
    }
    default:   /* CANCEL：v1 mock 不實作取消 */
        connbuf_tx_response(tx, h->request_id, CTP_ST_NOT_OWNER, NULL, 0);
    }
}

/* v2 第一階段：TRAINS / QUERY / BOOK / CANCEL / ORDER */
static void handle_v2(conn_t *c, const ctp_packet_t *p)
{
    const ctp_header_t *h = &p->hdr;
    connbuf_tx_t *tx = &c->cb.tx;
    uint32_t rid = h->request_id, uid = c->sess.user_id;
    static uint8_t pl[CTP_MAX_BODY];
    ctp_status_t st;
    int n = 0, ti = -1;

    switch (h->opcode) {
    case CTP_OP_TRAINS: {
        ctp_trains_req_t r;
        if (ctp_decode_trains_req(p->body, h->length, &r) != CTP_ST_OK) {
            connbuf_tx_error(tx, rid, CTP_ST_BAD_REQUEST);
            return;
        }
        uint32_t date = r.date == CTP_DATE_DEFAULT ? g_sale_date : r.date;
        uint8_t legs = ctp_leg_mask(r.from, r.to);
        st = date != g_sale_date ? CTP_ST_NOT_FOUND : !legs ? CTP_ST_INVALID_ROUTE : CTP_ST_OK;
        if (st == CTP_ST_OK) {
            ctp_train_entry_t e[TRAINS_PER_DIR];
            uint32_t first = r.from < r.to ? 101 : 102;
            for (int k = 0; k < TRAINS_PER_DIR; k++) {
                uint32_t id = first + 2u * (uint32_t)k;
                e[k] = (ctp_train_entry_t){ id, time_at(id, r.from), time_at(id, r.to),
                                            free_seats(train_index(id), legs), 0 };
            }
            ctp_trains_dates_t d = { date, g_sale_date, g_sale_date };
            n = ctp_encode_trains_res(pl, sizeof(pl), &d, e, TRAINS_PER_DIR);
        }
        break;
    }

    case CTP_OP_QUERY: {
        ctp_query_req_t r;
        if (ctp_decode_query_req(p->body, h->length, &r) != CTP_ST_OK) {
            connbuf_tx_error(tx, rid, CTP_ST_BAD_REQUEST);
            return;
        }
        st = check_trip(r.date, r.train_id, r.from, r.to, r.cls, 1, &ti);
        if (st == CTP_ST_OK)
            n = ctp_encode_query_res(pl, sizeof(pl), r.train_id,
                                     free_seats(ti, ctp_leg_mask(r.from, r.to)), SEATS);
        break;
    }

    case CTP_OP_BOOK: {
        ctp_book_req_t r;
        if (ctp_decode_book_req(p->body, h->length, &r) != CTP_ST_OK) {
            connbuf_tx_error(tx, rid, CTP_ST_BAD_REQUEST);
            return;
        }
        st = check_trip(r.date, r.train_id, r.from, r.to, r.cls, r.qty, &ti);
        if (st != CTP_ST_OK)
            break;
        for (uint32_t i = 0; i < g_order_count; i++) {
            const mock_order_t *o = &g_orders[i];
            if (o->user_id == uid && o->state == CTP_ORDER_ACTIVE &&
                o->date == r.date && o->train_id == r.train_id) {
                st = CTP_ST_ALREADY_BOOKED;
                break;
            }
        }
        if (st != CTP_ST_OK)
            break;
        /* 與 Server 相同：全有或全無；先挑符合偏好的座位（靠窗 A/D、靠走道 B/C），再依序配位 */
        uint8_t legs = ctp_leg_mask(r.from, r.to);
        int picked[9], got = 0;
        for (int pass = 0; pass < 2 && got < r.qty; pass++)
            for (int s = 0; s < SEATS && got < r.qty; s++) {
                int letter = s % 4;
                int match = r.seat_pref == CTP_SEAT_PREF_WINDOW ? letter == 0 || letter == 3
                          : r.seat_pref == CTP_SEAT_PREF_AISLE  ? letter == 1 || letter == 2
                          : 1;
                if (!(g_seat_mask[ti][s] & legs) && match == (pass == 0))
                    picked[got++] = s;
            }
        if (got < r.qty) {
            st = CTP_ST_SOLD_OUT;
            ctp_put_u32(pl, free_seats(ti, legs));
            n = 4;
        } else if (g_order_count + r.qty > MAX_ORDERS) {
            st = CTP_ST_INTERNAL;
        } else {
            ctp_booked_seat_t b[9];
            for (int k = 0; k < got; k++) {
                g_seat_mask[ti][picked[k]] |= legs;
                g_orders[g_order_count] = (mock_order_t){ uid, r.date, r.train_id, r.from, r.to,
                                                          CTP_ORDER_ACTIVE, (uint8_t)picked[k] };
                b[k] = (ctp_booked_seat_t){ ++g_order_count, seat_of((uint8_t)picked[k]) };
            }
            n = ctp_encode_book_res(pl, sizeof(pl), free_seats(ti, legs), b, (size_t)got);
        }
        log_info(rid, "BOOK %s train=%u %u->%u -> %s", c->sess.username, r.train_id,
                 r.from, r.to, ctp_status_name(st));
        break;
    }

    case CTP_OP_CANCEL: {
        uint32_t oid;
        if (ctp_decode_u32_body(p->body, h->length, &oid) < 0) {
            connbuf_tx_error(tx, rid, CTP_ST_BAD_REQUEST);
            return;
        }
        mock_order_t *o = oid >= 1 && oid <= g_order_count ? &g_orders[oid - 1] : NULL;
        if (!o || o->user_id != uid || o->state != CTP_ORDER_ACTIVE) {
            st = CTP_ST_NOT_OWNER;
            break;
        }
        uint8_t legs = ctp_leg_mask(o->from, o->to);
        ti = train_index(o->train_id);
        g_seat_mask[ti][o->seat] &= (uint8_t)~legs;
        o->state = CTP_ORDER_CANCELLED;
        st = CTP_ST_OK;
        ctp_put_u32(pl, oid);
        ctp_put_u32(pl + 4, free_seats(ti, legs));
        n = 8;
        break;
    }

    case CTP_OP_ORDER: {
        uint32_t date;
        if (ctp_decode_u32_body(p->body, h->length, &date) < 0) {
            connbuf_tx_error(tx, rid, CTP_ST_BAD_REQUEST);
            return;
        }
        /* 超過 CTP_ORDERS_MAX 筆時回最新的那幾筆：從最後往前收，再反轉 */
        static ctp_order_entry_t e[CTP_ORDERS_MAX];
        size_t cnt = 0;
        for (uint32_t i = g_order_count; i-- > 0 && cnt < CTP_ORDERS_MAX;) {
            const mock_order_t *o = &g_orders[i];
            if (o->user_id == uid && (date == CTP_DATE_ALL || o->date == date))
                e[cnt++] = (ctp_order_entry_t){ i + 1, o->date, o->train_id, o->from, o->to,
                                                o->state, seat_of(o->seat) };
        }
        for (size_t a = 0, b = cnt; a + 1 < b; a++, b--) {
            ctp_order_entry_t t = e[a];
            e[a] = e[b - 1];
            e[b - 1] = t;
        }
        st = CTP_ST_OK;
        n = ctp_encode_order_res(pl, sizeof(pl), e, cnt);
        break;
    }

    default:
        connbuf_tx_error(tx, rid, CTP_ST_BAD_REQUEST);
        return;
    }

    if (n < 0) {   /* 編碼失敗只可能是程式錯誤 */
        st = CTP_ST_INTERNAL;
        n = 0;
    }
    if (st != CTP_ST_OK && st != CTP_ST_SOLD_OUT)
        n = 0;
    connbuf_tx_response(tx, rid, st, pl, (size_t)n);
}

static void handle_request(conn_t *c, const ctp_packet_t *p)
{
    const ctp_header_t *h = &p->hdr;
    connbuf_tx_t *tx = &c->cb.tx;
    uint8_t pl[16];

    log_packet(LV_DEBUG, "RX", h);

    /* HEARTBEAT and LOGOUT bodies must be empty; a bad body is checked before
     * login, like every other BAD_REQUEST (docs/protocol.md). */
    if ((h->opcode == CTP_OP_HEARTBEAT || h->opcode == CTP_OP_LOGOUT) && h->length != 0) {
        log_info(h->request_id, "%s rejected: body must be empty", ctp_opcode_name(h->opcode));
        connbuf_tx_error(tx, h->request_id, CTP_ST_BAD_REQUEST);
        return;
    }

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
    case CTP_OP_BOOK:
    case CTP_OP_CANCEL:
    case CTP_OP_ORDER:
    case CTP_OP_TRAINS:
        if (g_legacy)
            handle_v1(c, p);
        else
            handle_v2(c, p);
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
    while ((opt = getopt(argc, argv, "p:d:t:i:Lv")) != -1) {
        switch (opt) {
        case 'p': port = (uint16_t)atoi(optarg); break;
        case 'd':
            g_sale_date = (uint32_t)strtoul(optarg, NULL, 10);
            if (!ctp_date_valid(g_sale_date)) {
                fprintf(stderr, "invalid date: %s (want YYYYMMDD)\n", optarg);
                return 2;
            }
            break;
        case 't': g_partial_timeout_ms = atoi(optarg); break;
        case 'i': g_idle_timeout_ms = atoi(optarg); break;
        case 'L': g_legacy = 1; break;
        case 'v': log_set_level(LV_DEBUG); break;
        default:
            fprintf(stderr, "usage: %s [-p port] [-d YYYYMMDD] [-t partial_ms] [-i idle_ms] [-L] [-v]\n",
                    argv[0]);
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
