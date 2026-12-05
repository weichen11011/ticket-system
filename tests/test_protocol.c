/*
 * test_protocol.c — libnetutil 單元測試（D）
 *
 * 涵蓋：CRC32 標準向量、Header 編解碼、各 Body 編解碼、
 *       逐位元組送入、半包、連續封包、CRC 錯誤、過長、Magic 錯誤、
 *       非阻塞送出緩衝（部分送出）、Session 驗證、Client 登入流程。
 */
#include "connbuf.h"
#include "logger.h"
#include "netutil.h"
#include "protocol.h"
#include "security.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_pass, g_fail;

#define CHECK(cond) do {                                                   \
        if (cond) { g_pass++; }                                            \
        else { g_fail++; fprintf(stderr, "  FAIL %s:%d: %s\n",             \
                                 __FILE__, __LINE__, #cond); }             \
    } while (0)

#define SECTION(name) printf("[test] %s\n", name)

/* ------------------------------------------------------------------ */

static void test_crc32(void)
{
    SECTION("CRC32 標準向量");
    CHECK(ctp_crc32(0, "123456789", 9) == 0xCBF43926u);
    CHECK(ctp_crc32(0, "", 0) == 0);
    /* 分段累加結果相同 */
    uint32_t c = ctp_crc32(0, "1234", 4);
    c = ctp_crc32(c, "56789", 5);
    CHECK(c == 0xCBF43926u);
}

static void test_header_roundtrip(void)
{
    SECTION("Header 編解碼 / Network Byte Order");
    ctp_header_t h = { CTP_MAGIC, CTP_VERSION, CTP_OP_BOOK, 4, 0x01020304u, 0xA1B2C3D4u };
    uint8_t raw[CTP_HEADER_SIZE];
    ctp_header_encode(&h, raw);
    const uint8_t want[CTP_HEADER_SIZE] = {
        0x43, 0x54, 0x01, 0x03, 0, 0, 0, 4, 1, 2, 3, 4, 0xA1, 0xB2, 0xC3, 0xD4 };
    CHECK(memcmp(raw, want, sizeof(want)) == 0);

    ctp_header_t d;
    ctp_header_decode(raw, &d);
    CHECK(d.magic == h.magic && d.version == h.version && d.opcode == h.opcode);
    CHECK(d.length == h.length && d.request_id == h.request_id && d.crc32 == h.crc32);
    CHECK(ctp_header_validate(&d) == CTP_ST_OK);

    d.magic = 0x1234;
    CHECK(ctp_header_validate(&d) == CTP_ST_BAD_MAGIC);
    d.magic = CTP_MAGIC; d.version = 9;
    CHECK(ctp_header_validate(&d) == CTP_ST_BAD_VERSION);
    d.version = CTP_VERSION; d.length = CTP_MAX_BODY + 1;
    CHECK(ctp_header_validate(&d) == CTP_ST_TOO_LARGE);
    d.length = CTP_MAX_BODY;
    CHECK(ctp_header_validate(&d) == CTP_ST_OK);
}

static void test_build_packet(void)
{
    SECTION("組封包與 CRC 驗證");
    uint8_t body[4], pkt[64];
    ctp_put_u32(body, 7);
    int n = ctp_build_packet(pkt, sizeof(pkt), CTP_OP_BOOK, 42, body, 4);
    CHECK(n == 20);
    CHECK(ctp_packet_verify(pkt, pkt + 16) == CTP_ST_OK);

    /* CRC = crc32(header[0..12) || body) */
    uint8_t tmp[16];
    memcpy(tmp, pkt, 12);
    memcpy(tmp + 12, body, 4);
    CHECK(ctp_get_u32(pkt + 12) == ctp_crc32(0, tmp, 16));

    pkt[17] ^= 0x01;   /* 翻一個 body 位元 */
    CHECK(ctp_packet_verify(pkt, pkt + 16) == CTP_ST_BAD_CRC);
    pkt[17] ^= 0x01;
    pkt[9] ^= 0x80;    /* 翻一個 header 位元（request id） */
    CHECK(ctp_packet_verify(pkt, pkt + 16) == CTP_ST_BAD_CRC);

    /* 空 body */
    n = ctp_build_packet(pkt, sizeof(pkt), CTP_OP_HEARTBEAT, 1, NULL, 0);
    CHECK(n == 16);
    CHECK(ctp_packet_verify(pkt, NULL) == CTP_ST_OK);

    /* 空間不足 / 超過上限 */
    CHECK(ctp_build_packet(pkt, 19, CTP_OP_BOOK, 1, body, 4) == -1);
    static uint8_t big[CTP_MAX_PACKET + 16], src[CTP_MAX_BODY + 1];
    CHECK(ctp_build_packet(big, sizeof(big), CTP_OP_BOOK, 1, src, CTP_MAX_BODY + 1) == -1);
    CHECK(ctp_build_packet(big, sizeof(big), CTP_OP_BOOK, 1, src, CTP_MAX_BODY) ==
          (int)CTP_MAX_PACKET);

    /* RESPONSE / ERROR */
    uint8_t payload[8];
    ctp_put_u32(payload, 1001);
    ctp_put_u32(payload + 4, 49);
    n = ctp_build_response(pkt, sizeof(pkt), 42, CTP_ST_OK, payload, 8);
    CHECK(n == 16 + 10);
    CHECK(pkt[3] == CTP_OP_RESPONSE);
    CHECK(ctp_get_u16(pkt + 16) == CTP_ST_OK);
    CHECK(ctp_get_u32(pkt + 18) == 1001 && ctp_get_u32(pkt + 22) == 49);
    CHECK(ctp_packet_verify(pkt, pkt + 16) == CTP_ST_OK);

    n = ctp_build_error(pkt, sizeof(pkt), 9, CTP_ST_BAD_CRC);
    CHECK(n == 18 && pkt[3] == CTP_OP_ERROR && ctp_get_u16(pkt + 16) == CTP_ST_BAD_CRC);
}

static void test_bodies(void)
{
    SECTION("LOGIN / u32 Body 編解碼");
    uint8_t b[128];
    char u[CTP_MAX_USERNAME + 1], p[CTP_MAX_PASSWORD + 1];
    int n = ctp_encode_login(b, sizeof(b), "user0001", "pass0001");
    CHECK(n == 1 + 8 + 1 + 8);
    CHECK(ctp_decode_login(b, (size_t)n, u, p) == 0);
    CHECK(strcmp(u, "user0001") == 0 && strcmp(p, "pass0001") == 0);
    CHECK(ctp_decode_login(b, (size_t)n - 1, u, p) == -1);   /* 截斷 */
    CHECK(ctp_decode_login(b, (size_t)n + 1, u, p) == -1);   /* 多餘位元組 */
    b[0] = 200;
    CHECK(ctp_decode_login(b, (size_t)n, u, p) == -1);       /* 長度前綴越界 */
    CHECK(ctp_encode_login(b, sizeof(b), "", "x") == -1);    /* 空帳號 */

    uint8_t embedded[] = { 3, 'a', 0, 'b', 1, 'x' };          /* 帳號內含 NUL */
    CHECK(ctp_decode_login(embedded, sizeof(embedded), u, p) == -1);

    uint32_t v;
    ctp_put_u32(b, 0xDEADBEEFu);
    CHECK(ctp_decode_u32_body(b, 4, &v) == 0 && v == 0xDEADBEEFu);
    CHECK(ctp_decode_u32_body(b, 3, &v) == -1);
    CHECK(ctp_decode_u32_body(b, 5, &v) == -1);
}

/* ------------------------------------------------------------------ */
/* connbuf 收包狀態機                                                  */
/* ------------------------------------------------------------------ */

static int make_pkt(uint8_t *out, uint8_t op, uint32_t req, uint32_t val)
{
    uint8_t body[4];
    ctp_put_u32(body, val);
    return ctp_build_packet(out, CTP_MAX_PACKET, op, req, body, 4);
}

static void test_rx_byte_by_byte(void)
{
    SECTION("connbuf：逐位元組送入");
    static connbuf_rx_t rx;
    connbuf_rx_init(&rx);
    uint8_t pkt[64];
    int n = make_pkt(pkt, CTP_OP_BOOK, 77, 1);
    ctp_packet_t p;
    ctp_status_t st;

    CHECK(connbuf_rx_partial_since(&rx) == 0);
    for (int i = 0; i < n - 1; i++) {
        connbuf_rx_feed(&rx, pkt + i, 1);
        CHECK(connbuf_rx_next(&rx, &p, &st) == CB_RX_NEED_MORE);
    }
    CHECK(connbuf_rx_partial_since(&rx) != 0);   /* 半包計時中 */
    connbuf_rx_feed(&rx, pkt + n - 1, 1);
    CHECK(connbuf_rx_next(&rx, &p, &st) == CB_RX_PACKET);
    CHECK(p.hdr.opcode == CTP_OP_BOOK && p.hdr.request_id == 77 && p.hdr.length == 4);
    CHECK(ctp_get_u32(p.body) == 1);
    CHECK(connbuf_rx_next(&rx, &p, &st) == CB_RX_NEED_MORE);
    CHECK(connbuf_rx_partial_since(&rx) == 0);   /* 沒有殘留 → 停止計時 */
    CHECK(connbuf_rx_buffered(&rx) == 0);
}

static void test_rx_consecutive(void)
{
    SECTION("connbuf：連續封包 + 半包跨兩次讀取");
    static connbuf_rx_t rx;
    connbuf_rx_init(&rx);
    uint8_t stream[256];
    size_t len = 0;
    for (uint32_t i = 1; i <= 5; i++)
        len += (size_t)make_pkt(stream + len, CTP_OP_QUERY, i, 100 + i);
    /* 再接一個 HEARTBEAT（空 body） */
    len += (size_t)ctp_build_packet(stream + len, 64, CTP_OP_HEARTBEAT, 6, NULL, 0);

    /* 第一次送 2.5 個封包 */
    size_t first = 20 * 2 + 10;
    connbuf_rx_feed(&rx, stream, first);
    ctp_packet_t p;
    int got = 0;
    while (connbuf_rx_next(&rx, &p, NULL) == CB_RX_PACKET) {
        got++;
        CHECK(p.hdr.request_id == (uint32_t)got);
        CHECK(ctp_get_u32(p.body) == 100u + (uint32_t)got);
    }
    CHECK(got == 2);
    CHECK(connbuf_rx_partial_since(&rx) != 0);

    connbuf_rx_feed(&rx, stream + first, len - first);
    while (connbuf_rx_next(&rx, &p, NULL) == CB_RX_PACKET) {
        got++;
        CHECK(p.hdr.request_id == (uint32_t)got);
        if (got <= 5)
            CHECK(ctp_get_u32(p.body) == 100u + (uint32_t)got);
        else
            CHECK(p.hdr.opcode == CTP_OP_HEARTBEAT && p.hdr.length == 0);
    }
    CHECK(got == 6);
    CHECK(connbuf_rx_buffered(&rx) == 0);
}

static void test_rx_errors(void)
{
    SECTION("connbuf：CRC 錯誤可續用、過長 / Magic 錯誤即中斷");
    static connbuf_rx_t rx;
    connbuf_rx_init(&rx);
    uint8_t a[64], b[64];
    int na = make_pkt(a, CTP_OP_BOOK, 10, 1);
    int nb = make_pkt(b, CTP_OP_BOOK, 11, 2);
    a[na - 1] ^= 0xFF;  /* 弄壞 body */

    connbuf_rx_feed(&rx, a, (size_t)na);
    connbuf_rx_feed(&rx, b, (size_t)nb);
    ctp_packet_t p;
    ctp_status_t st;
    CHECK(connbuf_rx_next(&rx, &p, &st) == CB_RX_BAD_CRC);
    CHECK(st == CTP_ST_BAD_CRC && p.hdr.request_id == 10);
    CHECK(connbuf_rx_next(&rx, &p, &st) == CB_RX_PACKET);   /* 下一個仍正確解析 */
    CHECK(p.hdr.request_id == 11);

    /* Length 超過 4 KiB：只送 Header 就要被拒，不必等 Body */
    connbuf_rx_init(&rx);
    ctp_header_t h = { CTP_MAGIC, CTP_VERSION, CTP_OP_BOOK, CTP_MAX_BODY + 1, 12, 0 };
    uint8_t raw[16];
    ctp_header_encode(&h, raw);
    connbuf_rx_feed(&rx, raw, 16);
    CHECK(connbuf_rx_next(&rx, &p, &st) == CB_RX_FATAL);
    CHECK(st == CTP_ST_TOO_LARGE && p.hdr.request_id == 12);
    /* 中斷後再餵資料也不會再解析 */
    connbuf_rx_feed(&rx, b, (size_t)nb);
    CHECK(connbuf_rx_next(&rx, &p, &st) == CB_RX_NEED_MORE);

    connbuf_rx_init(&rx);
    const char *http = "GET / HTTP/1.1\r\n\r\n";
    connbuf_rx_feed(&rx, http, strlen(http));
    CHECK(connbuf_rx_next(&rx, &p, &st) == CB_RX_FATAL && st == CTP_ST_BAD_MAGIC);

    connbuf_rx_init(&rx);
    h.length = 0; h.version = 2;
    ctp_header_encode(&h, raw);
    connbuf_rx_feed(&rx, raw, 16);
    CHECK(connbuf_rx_next(&rx, &p, &st) == CB_RX_FATAL && st == CTP_ST_BAD_VERSION);
}

static void test_rx_max_packets(void)
{
    SECTION("connbuf：最大封包連續送入（緩衝壓縮）");
    static connbuf_rx_t rx;
    static uint8_t body[CTP_MAX_BODY], pkt[CTP_MAX_PACKET];
    connbuf_rx_init(&rx);
    int ok = 0;
    for (uint32_t i = 0; i < 10; i++) {
        memset(body, (int)i, sizeof(body));
        int n = ctp_build_packet(pkt, sizeof(pkt), CTP_OP_QUERY, i, body, sizeof(body));
        /* 分三段送入，模擬不規則的 TCP 切割 */
        size_t cut1 = 7, cut2 = 3000;
        connbuf_rx_feed(&rx, pkt, cut1);
        connbuf_rx_feed(&rx, pkt + cut1, cut2 - cut1);
        connbuf_rx_feed(&rx, pkt + cut2, (size_t)n - cut2);
        ctp_packet_t p;
        if (connbuf_rx_next(&rx, &p, NULL) == CB_RX_PACKET &&
            p.hdr.request_id == i && p.hdr.length == CTP_MAX_BODY &&
            p.body[0] == (uint8_t)i && p.body[CTP_MAX_BODY - 1] == (uint8_t)i)
            ok++;
    }
    CHECK(ok == 10);
}

/* ------------------------------------------------------------------ */
/* connbuf 經過真實 socket                                             */
/* ------------------------------------------------------------------ */

static void test_socket_rx_tx(void)
{
    SECTION("connbuf：socketpair 讀取 + 送出緩衝部分送出");
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    nu_set_nonblocking(sv[0]);
    nu_set_nonblocking(sv[1]);

    /* 縮小送出緩衝，逼出 EAGAIN */
    int small = 4096;
    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));

    static connbuf_t srv;
    connbuf_init(&srv);
    int queued = 0;
    while (connbuf_tx_response(&srv.tx, (uint32_t)queued, CTP_ST_OK, "abcdefgh", 8) == 0)
        queued++;
    CHECK(queued > 100);                         /* 16 KiB / 26 B */
    CHECK(connbuf_tx_space(&srv.tx) < 26);

    cb_tx_t t = connbuf_tx_flush(&srv.tx, sv[0]);
    CHECK(t == CB_TX_PENDING);                   /* 對端沒讀，送不完 */
    CHECK(connbuf_tx_pending(&srv.tx) > 0);

    /* 對端用 connbuf 讀，同時繼續 flush，直到全部收齊 */
    static connbuf_rx_t cli;
    connbuf_rx_init(&cli);
    int received = 0, bad = 0;
    for (int round = 0; round < 1000 && received < queued; round++) {
        connbuf_tx_flush(&srv.tx, sv[0]);
        size_t nr;
        cb_io_t io = connbuf_rx_read(&cli, sv[1], &nr);
        if (io == CB_IO_EOF || io == CB_IO_ERROR)
            break;
        ctp_packet_t p;
        cb_rx_t r;
        while ((r = connbuf_rx_next(&cli, &p, NULL)) != CB_RX_NEED_MORE) {
            if (r != CB_RX_PACKET || p.hdr.request_id != (uint32_t)received ||
                ctp_get_u16(p.body) != CTP_ST_OK || memcmp(p.body + 2, "abcdefgh", 8) != 0)
                bad++;
            received++;
        }
    }
    CHECK(received == queued);
    CHECK(bad == 0);
    CHECK(connbuf_tx_flush(&srv.tx, sv[0]) == CB_TX_DONE);

    /* 對端關閉 → EOF */
    close(sv[0]);
    size_t nr;
    CHECK(connbuf_rx_read(&cli, sv[1], &nr) == CB_IO_EOF);
    close(sv[1]);
}

/* ------------------------------------------------------------------ */
/* Security                                                            */
/* ------------------------------------------------------------------ */

static void test_session(void)
{
    SECTION("Session：登入、授權、登出");
    session_t s;
    session_init(&s);
    uint8_t body[128];
    int n;

    CHECK(session_authorize(&s, CTP_OP_BOOK) == CTP_ST_AUTH_REQUIRED);
    CHECK(session_authorize(&s, CTP_OP_QUERY) == CTP_ST_AUTH_REQUIRED);
    CHECK(session_authorize(&s, CTP_OP_HEARTBEAT) == CTP_ST_OK);
    CHECK(session_authorize(&s, CTP_OP_LOGIN) == CTP_ST_OK);
    CHECK(session_authorize(&s, 0x42) == CTP_ST_BAD_REQUEST);

    n = ctp_encode_login(body, sizeof(body), "user0012", "wrong");
    CHECK(session_login(&s, body, (size_t)n) == CTP_ST_AUTH_FAIL);
    CHECK(!s.authenticated);

    n = ctp_encode_login(body, sizeof(body), "user9999", "pass9999");
    CHECK(session_login(&s, body, (size_t)n) == CTP_ST_AUTH_FAIL);   /* 超出範圍 */
    n = ctp_encode_login(body, sizeof(body), "user12", "pass0012");
    CHECK(session_login(&s, body, (size_t)n) == CTP_ST_AUTH_FAIL);   /* 非標準寫法 */
    CHECK(session_login(&s, body, 3) == CTP_ST_BAD_REQUEST);         /* 格式錯 */

    n = ctp_encode_login(body, sizeof(body), "user0012", "pass0012");
    CHECK(session_login(&s, body, (size_t)n) == CTP_ST_OK);
    CHECK(s.authenticated && s.user_id == 12 && strcmp(s.username, "user0012") == 0);
    CHECK(session_authorize(&s, CTP_OP_BOOK) == CTP_ST_OK);
    CHECK(session_login(&s, body, (size_t)n) == CTP_ST_BAD_REQUEST); /* 重複登入 */

    session_logout(&s);
    CHECK(!s.authenticated);
    CHECK(session_authorize(&s, CTP_OP_BOOK) == CTP_ST_AUTH_REQUIRED);

    /* 帳號檔 */
    char path[] = "/tmp/ctp_accounts_XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    const char *txt = "# test\nalice s3cret\nbob hunter2\n";
    CHECK(write(fd, txt, strlen(txt)) == (ssize_t)strlen(txt));
    close(fd);
    CHECK(security_load_accounts(path) == 2);
    uint32_t uid = 0;
    CHECK(security_check_credentials("bob", "hunter2", &uid) == CTP_ST_OK && uid == 2);
    CHECK(security_check_credentials("bob", "hunter", &uid) == CTP_ST_AUTH_FAIL);
    CHECK(security_check_credentials("user0001", "pass0001", &uid) == CTP_ST_AUTH_FAIL);
    CHECK(security_load_accounts(NULL) == 0);
    CHECK(security_check_credentials("user0001", "pass0001", &uid) == CTP_ST_OK && uid == 1);
    unlink(path);
}

/* 小型阻塞伺服器執行緒：處理一次 LOGIN 與一次 BOOK，驗證 Client 端流程 */
static void *mini_server(void *arg)
{
    int fd = *(int *)arg;
    session_t s;
    session_init(&s);
    uint8_t body[CTP_MAX_BODY], out[64];
    ctp_header_t h;
    for (int i = 0; i < 3; i++) {
        if (ctp_recv(fd, &h, body, sizeof(body), NULL) != NU_OK)
            break;
        uint16_t st = session_authorize(&s, h.opcode);
        int n;
        if (st != CTP_ST_OK) {
            n = ctp_build_error(out, sizeof(out), h.request_id, st);
        } else if (h.opcode == CTP_OP_LOGIN) {
            st = session_login(&s, body, h.length);
            uint8_t uid[4];
            ctp_put_u32(uid, s.user_id);
            n = ctp_build_response(out, sizeof(out), h.request_id, st,
                                   uid, st == CTP_ST_OK ? 4 : 0);
        } else {
            uint8_t pl[8];
            ctp_put_u32(pl, 5001);
            ctp_put_u32(pl + 4, 49);
            n = ctp_build_response(out, sizeof(out), h.request_id, CTP_ST_OK, pl, 8);
        }
        nu_send_all(fd, out, (size_t)n);
    }
    return NULL;
}

static void test_client_flow(void)
{
    SECTION("Client：未登入被拒 → 登入 → 購票（阻塞 API）");
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pthread_t th;
    pthread_create(&th, NULL, mini_server, &sv[1]);
    nu_set_timeouts(sv[0], 2000, 2000);

    uint8_t ev[4], out[16];
    size_t olen;
    uint16_t st;
    ctp_put_u32(ev, 1);
    CHECK(ctp_call(sv[0], CTP_OP_BOOK, 1, ev, 4, &st, out, sizeof(out), &olen) == NU_OK);
    CHECK(st == CTP_ST_AUTH_REQUIRED);

    uint32_t uid = 0;
    CHECK(security_client_login(sv[0], 2, "user0042", "pass0042", &st, &uid) == NU_OK);
    CHECK(st == CTP_ST_OK && uid == 42);

    CHECK(ctp_call(sv[0], CTP_OP_BOOK, 3, ev, 4, &st, out, sizeof(out), &olen) == NU_OK);
    CHECK(st == CTP_ST_OK && olen == 8 && ctp_get_u32(out) == 5001 && ctp_get_u32(out + 4) == 49);

    pthread_join(th, NULL);
    close(sv[1]);
    /* 對端關閉後再收 → EOF */
    ctp_header_t h;
    uint8_t body[16];
    CHECK(ctp_recv(sv[0], &h, body, sizeof(body), NULL) == NU_EOF);
    close(sv[0]);
}

static void test_recv_timeout(void)
{
    SECTION("Client：讀取期限");
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    nu_set_timeouts(sv[0], 200, 200);
    uint8_t half[8] = { 0x43, 0x54, 1, 0x80 };
    nu_send_all(sv[1], half, sizeof(half));   /* 只送半個 Header */
    ctp_header_t h;
    uint8_t body[16];
    uint64_t t0 = nu_now_ms();
    CHECK(ctp_recv(sv[0], &h, body, sizeof(body), NULL) == NU_TIMEOUT);
    uint64_t dt = nu_now_ms() - t0;
    CHECK(dt >= 150 && dt < 2000);
    close(sv[0]);
    close(sv[1]);
}

/* ------------------------------------------------------------------ */

int main(void)
{
    log_init("test", NULL, LV_WARN);

    test_crc32();
    test_header_roundtrip();
    test_build_packet();
    test_bodies();
    test_rx_byte_by_byte();
    test_rx_consecutive();
    test_rx_errors();
    test_rx_max_packets();
    test_socket_rx_tx();
    test_session();
    test_client_flow();
    test_recv_timeout();

    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
