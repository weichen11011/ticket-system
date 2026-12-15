/*
 * client.c - interactive CTP client.
 *
 * Sends a heartbeat while idle and reconnects with 1/2/4 s backoff when the
 * connection drops. After reconnecting it logs in again and lists orders
 * first, because a lost BOOK response may still have succeeded.
 * Commands can be piped on stdin for scripted tests; type "help" for the list.
 */
#include "logger.h"
#include "netutil.h"
#include "protocol.h"
#include "security.h"

#include <errno.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const char *g_host = "127.0.0.1";
static uint16_t    g_port = 9000;
static uint32_t    g_event = 1;
static int         g_io_ms = 5000;          /* per-request deadline */
static int         g_hb_ms = 5000;
static int         g_max_retry = 5;
static const int   k_backoff_s[] = { 1, 2, 4 };   /* last value repeats */

static int      g_fd = -1;
static int      g_logged_in;
static char     g_user[CTP_MAX_USERNAME + 1];
static char     g_pass[CTP_MAX_PASSWORD + 1];   /* for re-login only; never logged */
static uint32_t g_rid;
static uint64_t g_last_tx_ms;
static int      g_interactive;
static int      g_reconnecting;   /* set inside reconnect() so a failed call there cannot recurse */

/*
 * stdin is read with read(2) into this buffer, not with stdio: fgets() could
 * pull several piped lines into its own buffer, where poll() cannot see them.
 */
static char   g_in[1024];
static size_t g_in_len;

/* Moves the next line into out. At EOF, or when the buffer is full, a line
 * without '\n' counts too. Returns 0 when no line is ready. */
static int take_line(char *out, size_t cap, int eof)
{
    char  *nl = memchr(g_in, '\n', g_in_len);
    size_t n;
    if (nl)
        n = (size_t)(nl - g_in) + 1;
    else if ((eof && g_in_len > 0) || g_in_len == sizeof(g_in))
        n = g_in_len;
    else
        return 0;
    size_t k = n < cap ? n : cap - 1;
    memcpy(out, g_in, k);
    out[k] = '\0';
    memmove(g_in, g_in + n, g_in_len - n);
    g_in_len -= n;
    return 1;
}

static int line_ready(int eof)
{
    return memchr(g_in, '\n', g_in_len) || (eof && g_in_len > 0) || g_in_len == sizeof(g_in);
}

static uint32_t next_rid(void)
{
    if (++g_rid == 0)
        g_rid = 1;   /* 0 means "no request" */
    return g_rid;
}

static void disconnect(void)
{
    if (g_fd >= 0)
        close(g_fd);
    g_fd = -1;
    g_logged_in = 0;
}

static int connect_server(void)
{
    g_fd = nu_connect_tcp(g_host, g_port, 3000);
    if (g_fd < 0)
        return -1;
    nu_set_timeouts(g_fd, g_io_ms, g_io_ms);
    g_last_tx_ms = nu_now_ms();
    log_info(LOG_NO_REQ, "connected to %s:%u", g_host, g_port);
    return 0;
}

static int  login(const char *user, const char *pass, int quiet);
static void show_orders(void);

/* Returns 0 once reconnected (and re-logged-in if we were), -1 after giving up. */
static int reconnect(const char *why)
{
    int had_login = g_logged_in || g_user[0];
    disconnect();
    printf("! Connection lost (%s), reconnecting...\n", why);
    log_warn(LOG_NO_REQ, "connection lost (%s), reconnecting", why);

    int rc = -1;
    g_reconnecting = 1;
    for (int i = 0; i < g_max_retry; i++) {
        int n = (int)(sizeof(k_backoff_s) / sizeof(k_backoff_s[0]));
        int delay = k_backoff_s[i < n ? i : n - 1];
        printf("  Reconnect attempt %d, waiting %d s...\n", i + 1, delay);
        fflush(stdout);
        sleep((unsigned)delay);
        if (connect_server() < 0) {
            log_warn(LOG_NO_REQ, "reconnect attempt %d failed: %s", i + 1, strerror(errno));
            continue;
        }
        printf("  Reconnected\n");
        log_info(LOG_NO_REQ, "reconnected after %d attempt(s)", i + 1);
        if (had_login && g_user[0]) {
            if (login(g_user, g_pass, 1) != 0) {
                if (g_fd < 0)
                    continue;   /* link dropped during login: try again */
                printf("  Failed to log in again, please run login manually\n");
                rc = 0;
                break;
            }
            printf("  Logged in again as %s, checking orders first:\n", g_user);
            show_orders();
            if (g_fd < 0) {
                printf("  Connection dropped again while checking orders\n");
                continue;
            }
        }
        rc = 0;
        break;
    }
    g_reconnecting = 0;
    if (rc != 0) {
        printf("! Gave up after %d reconnect attempts, type reconnect to try again\n", g_max_retry);
        log_error(LOG_NO_REQ, "giving up after %d attempts", g_max_retry);
    }
    return rc;
}

/*
 * Sends one request and waits for its response. On failure it reconnects but
 * never resends: a retried BOOK could buy a second ticket.
 */
static int call(uint8_t op, const void *body, size_t len, uint16_t *st,
                uint8_t *out, size_t cap, size_t *out_len)
{
    if (g_fd < 0 && (g_reconnecting || reconnect("not connected") != 0))
        return -1;
    uint32_t rid = next_rid();
    int rc = ctp_call(g_fd, op, rid, body, len, st, out, cap, out_len);
    g_last_tx_ms = nu_now_ms();
    if (rc == NU_OK) {
        log_debug(rid, "%s -> %s", ctp_opcode_name(op), ctp_status_name(*st));
        return 0;
    }
    log_warn(rid, "%s failed: %s", ctp_opcode_name(op), nu_strerror(rc));
    if (op == CTP_OP_BOOK)
        printf("! No response to the BOOK request (%s). After reconnecting, your orders "
               "will be checked first; decide from that whether to book again.\n",
               nu_strerror(rc));
    if (g_reconnecting)
        disconnect();   /* reconnect() sees g_fd < 0 and retries */
    else
        reconnect(nu_strerror(rc));
    return -1;
}

static void print_status(const char *what, uint16_t st)
{
    printf("%s: %s\n", what, st == CTP_ST_OK ? "OK" : ctp_status_name(st));
}

static int login(const char *user, const char *pass, int quiet)
{
    if (g_fd < 0 && connect_server() < 0) {
        printf("Cannot connect to %s:%u: %s\n", g_host, g_port, strerror(errno));
        return -1;
    }
    uint16_t st = CTP_ST_INTERNAL;
    uint32_t uid = 0;
    int rc = security_client_login(g_fd, next_rid(), user, pass, &st, &uid);
    g_last_tx_ms = nu_now_ms();
    if (rc != NU_OK) {
        printf("Connection error during login: %s\n", nu_strerror(rc));
        disconnect();
        return -1;
    }
    if (st != CTP_ST_OK) {
        printf("Login failed: %s\n", ctp_status_name(st));
        return -1;
    }
    g_logged_in = 1;
    if (user != g_user)
        snprintf(g_user, sizeof(g_user), "%s", user);
    if (pass != g_pass)
        snprintf(g_pass, sizeof(g_pass), "%s", pass);
    if (!quiet)
        printf("Logged in as %s (user_id=%u)\n", user, uid);
    log_info(LOG_NO_REQ, "logged in as %s", user);
    return 0;
}

static void cmd_login(char *a1, char *a2)
{
    char u[CTP_MAX_USERNAME + 1], p[CTP_MAX_PASSWORD + 1];
    if (!a1) {
        printf("Usage: login <user> <password>, or login <number> (e.g. login 1 = user0001)\n");
        return;
    }
    if (g_logged_in) {
        printf("Already logged in as %s, please logout first\n", g_user);
        return;
    }
    if (!a2) {
        unsigned n = (unsigned)atoi(a1);
        if (n == 0 || n > SEC_DEFAULT_ACCOUNTS) {
            printf("Number must be in 1..%u\n", SEC_DEFAULT_ACCOUNTS);
            return;
        }
        security_default_credentials(n, u, p);
    } else {
        snprintf(u, sizeof(u), "%s", a1);
        snprintf(p, sizeof(p), "%s", a2);
    }
    login(u, p, 0);
    memset(p, 0, sizeof(p));
}

static void cmd_query(void)
{
    uint8_t body[4], out[16];
    size_t n = 0;
    uint16_t st;
    ctp_put_u32(body, g_event);
    if (call(CTP_OP_QUERY, body, 4, &st, out, sizeof(out), &n) != 0)
        return;
    if (st == CTP_ST_OK && n >= 12)
        printf("Event %u: remaining %u / %u tickets\n", ctp_get_u32(out), ctp_get_u32(out + 4),
               ctp_get_u32(out + 8));
    else
        print_status("Query", st);
}

static void cmd_book(void)
{
    uint8_t body[4], out[16];
    size_t n = 0;
    uint16_t st;
    ctp_put_u32(body, g_event);
    if (call(CTP_OP_BOOK, body, 4, &st, out, sizeof(out), &n) != 0)
        return;
    if (st == CTP_ST_OK && n >= 8)
        printf("Booked! Order ID %u, %u tickets left\n", ctp_get_u32(out), ctp_get_u32(out + 4));
    else if (st == CTP_ST_SOLD_OUT)
        printf("Sold out\n");
    else if (st == CTP_ST_ALREADY_BOOKED)
        printf("You already have an active order (one ticket per account)\n");
    else
        print_status("Book", st);
}

static void cmd_cancel(const char *arg)
{
    if (!arg) {
        printf("Usage: cancel <order ID> (use order to look it up)\n");
        return;
    }
    uint8_t body[4], out[16];
    size_t n = 0;
    uint16_t st;
    ctp_put_u32(body, (uint32_t)strtoul(arg, NULL, 10));
    if (call(CTP_OP_CANCEL, body, 4, &st, out, sizeof(out), &n) != 0)
        return;
    if (st == CTP_ST_OK && n >= 8)
        printf("Cancelled order %u, %u tickets left\n", ctp_get_u32(out), ctp_get_u32(out + 4));
    else if (st == CTP_ST_NOT_OWNER)
        printf("Cancel failed: the order is not yours, or it was already cancelled\n");
    else
        print_status("Cancel", st);
}

static void show_orders(void)
{
    uint8_t body[4], out[CTP_MAX_BODY];
    size_t n = 0;
    uint16_t st;
    ctp_put_u32(body, g_event);
    if (call(CTP_OP_ORDER, body, 4, &st, out, sizeof(out), &n) != 0)
        return;
    if (st != CTP_ST_OK || n < 4) {
        print_status("Order query", st);
        return;
    }
    uint32_t cnt = ctp_get_u32(out);
    if (cnt == 0) {
        printf("No orders yet\n");
        return;
    }
    for (uint32_t i = 0; i < cnt && 4 + (i + 1) * 12 <= n; i++) {
        const uint8_t *e = out + 4 + i * 12;
        uint32_t state = ctp_get_u32(e + 8);
        printf("  Order %u  event %u  %s\n", ctp_get_u32(e), ctp_get_u32(e + 4),
               state == CTP_ORDER_ACTIVE ? "active" :
               state == CTP_ORDER_CANCELLED ? "cancelled" : "unknown state");
    }
}

static void cmd_logout(void)
{
    uint16_t st;
    if (!g_logged_in) {
        printf("Not logged in\n");
        return;
    }
    if (call(CTP_OP_LOGOUT, NULL, 0, &st, NULL, 0, NULL) != 0)
        return;
    print_status("Logout", st);
    if (st == CTP_ST_OK) {
        g_logged_in = 0;
        g_user[0] = '\0';
        memset(g_pass, 0, sizeof(g_pass));
    }
}

static int heartbeat(void)
{
    uint16_t st;
    return call(CTP_OP_HEARTBEAT, NULL, 0, &st, NULL, 0, NULL);
}

static void help(void)
{
    printf("Commands:\n"
           "  login <user> <password> | login <number>   log in (test accounts user0001/pass0001 ...)\n"
           "  query                                      show remaining tickets\n"
           "  book                                       book a ticket\n"
           "  order                                      list my orders\n"
           "  cancel <order ID>                          cancel an order\n"
           "  logout                                     log out\n"
           "  hb                                         send one heartbeat now\n"
           "  reconnect                                  reconnect manually\n"
           "  sleep <seconds>                            wait (heartbeats continue; for testing)\n"
           "  quit                                       exit\n");
}

/* Returns 1 to exit. */
static int dispatch(char *line, uint64_t *sleep_until)
{
    char *save = NULL;
    char *cmd = strtok_r(line, " \t\r\n", &save);
    if (!cmd || cmd[0] == '#')
        return 0;
    char *a1 = strtok_r(NULL, " \t\r\n", &save);
    char *a2 = strtok_r(NULL, " \t\r\n", &save);
    if (!g_interactive)
        printf("> %s%s%s\n", cmd, a1 ? " " : "", a1 ? a1 : "");

    if (!strcmp(cmd, "quit") || !strcmp(cmd, "exit")) return 1;
    else if (!strcmp(cmd, "login"))     cmd_login(a1, a2);
    else if (!strcmp(cmd, "query"))     cmd_query();
    else if (!strcmp(cmd, "book"))      cmd_book();
    else if (!strcmp(cmd, "order"))     show_orders();
    else if (!strcmp(cmd, "cancel"))    cmd_cancel(a1);
    else if (!strcmp(cmd, "logout"))    cmd_logout();
    else if (!strcmp(cmd, "hb"))        { if (heartbeat() == 0) printf("Heartbeat OK\n"); }
    else if (!strcmp(cmd, "reconnect")) reconnect("manual reconnect");
    else if (!strcmp(cmd, "sleep"))     *sleep_until = nu_now_ms() + (uint64_t)(a1 ? atof(a1) * 1000 : 1000);
    else if (!strcmp(cmd, "help"))      help();
    else printf("Unknown command: %s (type help for usage)\n", cmd);
    return 0;
}

/* Socket readable while idle: an unsolicited message, or the server closed us. */
static void on_socket_event(void)
{
    uint8_t peek;
    ssize_t r = recv(g_fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
    if (r > 0) {
        ctp_header_t h;
        uint8_t body[CTP_MAX_BODY];
        ctp_status_t perr;
        int rc = ctp_recv(g_fd, &h, body, sizeof(body), &perr);
        uint16_t st = 0;
        if (rc == NU_OK && ctp_decode_status(body, h.length, &st) == 0) {
            printf("! Message from server: %s %s\n", ctp_opcode_name(h.opcode), ctp_status_name(st));
            log_warn(h.request_id, "unsolicited %s %s", ctp_opcode_name(h.opcode),
                     ctp_status_name(st));
            return;   /* a following close is caught on the next poll */
        }
        reconnect(nu_strerror(rc));
    } else if (r == 0) {
        reconnect("server closed the connection");
    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        reconnect(strerror(errno));
    }
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [-h host] [-p port] [-u user -w pass] [-e event] [-t io_ms]\n"
        "          [-H heartbeat_ms] [-r max_retry] [-v]\n", prog);
}

int main(int argc, char **argv)
{
    const char *auto_user = NULL, *auto_pass = NULL;
    log_level_t lv = LV_WARN;
    int opt;
    while ((opt = getopt(argc, argv, "h:p:u:w:e:t:H:r:v")) != -1) {
        switch (opt) {
        case 'h': g_host = optarg; break;
        case 'p': g_port = (uint16_t)atoi(optarg); break;
        case 'u': auto_user = optarg; break;
        case 'w': auto_pass = optarg; break;
        case 'e': g_event = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 't': g_io_ms = atoi(optarg); break;
        case 'H': g_hb_ms = atoi(optarg); break;
        case 'r': g_max_retry = atoi(optarg); break;
        case 'v': lv = LV_DEBUG; break;
        default: usage(argv[0]); return 2;
        }
    }
    log_init("client", NULL, lv);
    if (lv > LV_INFO)
        log_set_level(LV_INFO);   /* always show reconnect events */
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    g_interactive = isatty(STDIN_FILENO);

    printf("CTP ticket client -> %s:%u (event %u), type help for commands\n", g_host, g_port, g_event);
    if (connect_server() < 0) {
        printf("Cannot connect to %s:%u: %s\n", g_host, g_port, strerror(errno));
        if (reconnect("cannot connect at startup") != 0)
            return 1;
    }
    if (auto_user)
        login(auto_user, auto_pass ? auto_pass : "", 0);

    char line[512];
    int stdin_open = 1;
    uint64_t sleep_until = 0;

    for (;;) {
        uint64_t now = nu_now_ms();
        int sleeping = sleep_until > now;
        int have_line = !sleeping && line_ready(!stdin_open);
        if (!stdin_open && !sleeping && !have_line)
            break;
        if (g_interactive && !sleeping && !have_line) {
            printf("> ");
            fflush(stdout);
        }

        /* Wake on user input, socket activity, or the next heartbeat. */
        int timeout = -1;
        if (g_fd >= 0 && g_hb_ms > 0) {
            uint64_t due = g_last_tx_ms + (uint64_t)g_hb_ms;
            timeout = due > now ? (int)(due - now) : 0;
        }
        if (sleeping) {
            int left = (int)(sleep_until - now);
            if (timeout < 0 || left < timeout)
                timeout = left;
        }
        if (have_line)
            timeout = 0;   /* a buffered line is waiting: just check the socket */

        struct pollfd pfd[2];
        int nfds = 0, sock_i = -1, in_i = -1;
        if (stdin_open && !sleeping && !have_line) {
            in_i = nfds;
            pfd[nfds++] = (struct pollfd){ .fd = STDIN_FILENO, .events = POLLIN };
        }
        if (g_fd >= 0) {
            sock_i = nfds;
            pfd[nfds++] = (struct pollfd){ .fd = g_fd, .events = POLLIN };
        }
        int pr = poll(pfd, (nfds_t)nfds, timeout);
        if (pr < 0) {
            if (errno == EINTR)
                continue;   /* e.g. SIGSTOP/SIGCONT */
            perror("poll");
            break;
        }

        if (sock_i >= 0 && pfd[sock_i].revents) {
            if (g_interactive)
                printf("\n");
            on_socket_event();
            continue;
        }
        if (have_line) {
            take_line(line, sizeof(line), !stdin_open);
            if (dispatch(line, &sleep_until))
                break;
            continue;
        }
        if (in_i >= 0 && pfd[in_i].revents) {
            ssize_t n = read(STDIN_FILENO, g_in + g_in_len, sizeof(g_in) - g_in_len);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                stdin_open = 0;
            else
                g_in_len += (size_t)n;
            continue;
        }
        if (g_fd >= 0 && g_hb_ms > 0 && nu_now_ms() - g_last_tx_ms >= (uint64_t)g_hb_ms) {
            if (heartbeat() == 0)
                log_debug(LOG_NO_REQ, "heartbeat ok");
        }
    }

    if (g_fd >= 0 && g_logged_in) {
        uint16_t st;
        ctp_call(g_fd, CTP_OP_LOGOUT, next_rid(), NULL, 0, &st, NULL, 0, NULL);
    }
    disconnect();
    memset(g_pass, 0, sizeof(g_pass));
    printf("Goodbye\n");
    return 0;
}
