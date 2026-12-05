/*
 * netutil.c — Socket 封裝、完整收發、讀寫期限
 */
#include "netutil.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

const char *nu_strerror(int rc)
{
    switch (rc) {
    case NU_OK:      return "ok";
    case NU_ERR:     return strerror(errno);
    case NU_EOF:     return "peer closed";
    case NU_TIMEOUT: return "timeout";
    case NU_PROTO:   return "protocol error";
    default:         return "unknown";
    }
}

uint64_t nu_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t nu_now_ms(void)
{
    /* 加 1 確保回傳值永不為 0（connbuf 用 0 代表「沒有殘留資料」） */
    return nu_now_ns() / 1000000ull + 1;
}

int nu_set_nonblocking(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0)
        return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void ms_to_tv(int ms, struct timeval *tv)
{
    if (ms <= 0) {
        tv->tv_sec = 0;
        tv->tv_usec = 0;
    } else {
        tv->tv_sec = ms / 1000;
        tv->tv_usec = (ms % 1000) * 1000;
    }
}

int nu_set_timeouts(int fd, int recv_ms, int send_ms)
{
    struct timeval tv;
    ms_to_tv(recv_ms, &tv);
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0)
        return -1;
    ms_to_tv(send_ms, &tv);
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0)
        return -1;
    return 0;
}

int nu_set_nodelay(int fd)
{
    int one = 1;
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

int nu_listen_tcp(const char *bind_ip, uint16_t port, int backlog, int nonblocking)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (bind_ip == NULL || bind_ip[0] == '\0') {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, bind_ip, &addr.sin_addr) != 1) {
        close(fd);
        errno = EINVAL;
        return -1;
    }

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(fd, backlog) < 0 ||
        (nonblocking && nu_set_nonblocking(fd) < 0)) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

/* 非阻塞 connect + poll，達成 connect 逾時 */
static int connect_with_timeout(int fd, const struct sockaddr *sa,
                                socklen_t salen, int timeout_ms)
{
    if (nu_set_nonblocking(fd) < 0)
        return -1;
    int rc = connect(fd, sa, salen);
    if (rc < 0 && errno != EINPROGRESS)
        return -1;
    if (rc < 0) {
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        uint64_t deadline = nu_now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0);
        for (;;) {
            int wait = -1;
            if (timeout_ms > 0) {
                uint64_t now = nu_now_ms();
                wait = now >= deadline ? 0 : (int)(deadline - now);
            }
            int pr = poll(&pfd, 1, wait);
            if (pr < 0 && errno == EINTR)
                continue;
            if (pr < 0)
                return -1;
            if (pr == 0) {
                errno = ETIMEDOUT;
                return -1;
            }
            break;
        }
        int soerr = 0;
        socklen_t len = sizeof(soerr);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len) < 0)
            return -1;
        if (soerr != 0) {
            errno = soerr;
            return -1;
        }
    }
    /* 回到阻塞模式，Client 端用「讀滿 Header、再讀滿 Body」 */
    int fl = fcntl(fd, F_GETFL, 0);
    return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
}

int nu_connect_tcp(const char *host, uint16_t port, int timeout_ms)
{
    struct addrinfo hints, *res = NULL;
    char portstr[8];
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof(portstr), "%u", (unsigned)port);

    int gai = getaddrinfo(host, portstr, &hints, &res);
    if (gai != 0) {
        errno = EHOSTUNREACH;
        return -1;
    }

    int fd = -1, last_errno = ECONNREFUSED;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) {
            last_errno = errno;
            continue;
        }
        if (connect_with_timeout(fd, ai->ai_addr, ai->ai_addrlen, timeout_ms) == 0)
            break;
        last_errno = errno;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        errno = last_errno;
        return -1;
    }
    nu_set_nodelay(fd);
    return fd;
}

int nu_send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return NU_TIMEOUT;
        return NU_ERR;
    }
    return NU_OK;
}

int nu_recv_all(int fd, void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
            continue;
        }
        if (n == 0)
            return NU_EOF;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return NU_TIMEOUT;
        return NU_ERR;
    }
    return NU_OK;
}

int ctp_send(int fd, uint8_t opcode, uint32_t request_id,
             const void *body, size_t body_len)
{
    uint8_t pkt[CTP_MAX_PACKET];
    int n = ctp_build_packet(pkt, sizeof(pkt), opcode, request_id, body, body_len);
    if (n < 0) {
        errno = EMSGSIZE;
        return NU_ERR;
    }
    return nu_send_all(fd, pkt, (size_t)n);
}

int ctp_recv(int fd, ctp_header_t *hdr, uint8_t *body, size_t cap,
             ctp_status_t *err)
{
    uint8_t raw[CTP_HEADER_SIZE];
    ctp_status_t dummy;
    if (!err)
        err = &dummy;
    *err = CTP_ST_OK;

    int rc = nu_recv_all(fd, raw, sizeof(raw));
    if (rc != NU_OK)
        return rc;
    ctp_header_decode(raw, hdr);
    ctp_status_t st = ctp_header_validate(hdr);
    if (st != CTP_ST_OK) {
        *err = st;
        return NU_PROTO;
    }
    if (hdr->length > cap) {
        *err = CTP_ST_TOO_LARGE;
        return NU_PROTO;
    }
    if (hdr->length > 0) {
        rc = nu_recv_all(fd, body, hdr->length);
        if (rc != NU_OK)
            return rc;
    }
    if (ctp_packet_verify(raw, body) != CTP_ST_OK) {
        *err = CTP_ST_BAD_CRC;
        return NU_PROTO;
    }
    return NU_OK;
}

int ctp_call(int fd, uint8_t opcode, uint32_t request_id,
             const void *body, size_t body_len,
             uint16_t *status, uint8_t *out, size_t out_cap, size_t *out_len)
{
    int rc = ctp_send(fd, opcode, request_id, body, body_len);
    if (rc != NU_OK)
        return rc;

    uint8_t rbody[CTP_MAX_BODY];
    ctp_header_t rh;
    ctp_status_t perr;
    for (;;) {
        rc = ctp_recv(fd, &rh, rbody, sizeof(rbody), &perr);
        if (rc != NU_OK)
            return rc;
        /* 舊請求的遲到回應（例如前一次逾時）直接略過 */
        if (rh.request_id == request_id)
            break;
    }
    if (rh.opcode != CTP_OP_RESPONSE && rh.opcode != CTP_OP_ERROR)
        return NU_PROTO;

    uint16_t st;
    if (ctp_decode_status(rbody, rh.length, &st) < 0)
        return NU_PROTO;
    if (status)
        *status = st;

    size_t plen = rh.length - 2;
    if (out_len)
        *out_len = plen;
    if (out && plen > 0)
        memcpy(out, rbody + 2, plen < out_cap ? plen : out_cap);
    return NU_OK;
}
