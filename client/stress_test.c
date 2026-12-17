/*
 * stress_test.c - multi-threaded load generator.
 *
 * One thread per connection, one test account per thread. All threads log in,
 * wait at a shared gate (sending heartbeats so idle timeouts do not fire), and
 * send BOOK/QUERY together once every connection is ready. Any connect, login
 * or heartbeat failure aborts the round so no thread waits forever.
 *
 * Every connection targets the same train. With several routes (-R 1-4,4-7)
 * connection i uses route i % count, which tests seats sold per segment.
 * The travel date comes from TRAINS date=0 unless -d is given.
 *
 * Request ID = (account << 8) | seq: 1 = LOGIN, 2+ = BOOK/QUERY, 0x80+ = HEARTBEAT.
 *
 *   ./build/stress_test -n 1000 -p 9000 -T 101 -R 1-7 -o lat.csv
 *   ./build/stress_test -n 100 -T 103 -R 1-4,4-7
 */
#include "benchmark.h"

#include "logger.h"
#include "netutil.h"
#include "protocol.h"
#include "rail.h"
#include "security.h"

#include <errno.h>
#include <getopt.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#define THREAD_STACK_SIZE (256u * 1024u)   /* default 8 MB x 1000 threads = 8 GB VM */
#define HEARTBEAT_MS      5000
#define HB_SEQ_BASE       0x80u
#define MAX_ROUTES        8

typedef enum { MODE_BOOK, MODE_QUERY } mode_t_;

typedef struct {
    const char *host;
    uint16_t    port;
    unsigned    nconn;
    unsigned    first_user;
    uint32_t    date;            /* 0 until learned from TRAINS */
    uint32_t    train;
    unsigned    nroutes;
    uint8_t     from[MAX_ROUTES], to[MAX_ROUTES];
    mode_t_     mode;
    unsigned    repeat;          /* requests per connection (query mode) */
    int         connect_ms;
    int         io_ms;
    int         gate_ms;         /* max wait for all logins */
    const char *csv_path;
    int         check;           /* verify remaining stock afterwards */
} config_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv_go;      /* workers: gate opened or aborted */
    pthread_cond_t  cv_main;    /* main: a worker became ready or failed */
    unsigned        ready;
    unsigned        failed;
    int             go;
    int             abort_round;
    char            abort_reason[128];
} gate_t;

typedef struct {
    unsigned        idx;
    unsigned        user;
    const config_t *cfg;
    gate_t         *gate;
    bench_record_t *recs;        /* cfg->repeat slots owned by this thread */
} worker_arg_t;

static void gate_fail(gate_t *g, const char *fmt, unsigned user, const char *why)
{
    pthread_mutex_lock(&g->mu);
    g->failed++;
    if (!g->abort_round) {
        g->abort_round = 1;
        snprintf(g->abort_reason, sizeof(g->abort_reason), fmt, user, why);
    }
    pthread_cond_broadcast(&g->cv_go);
    pthread_cond_signal(&g->cv_main);
    pthread_mutex_unlock(&g->mu);
}

static void add_ms(struct timespec *ts, int ms)
{
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

static bench_result_t classify_rc(int rc)
{
    switch (rc) {
    case NU_TIMEOUT: return BR_TIMEOUT;
    case NU_PROTO:   return BR_PROTO_ERROR;
    default:         return BR_CONN_ERROR;   /* NU_EOF / NU_ERR */
    }
}

static void *worker_main(void *p)
{
    worker_arg_t *a = p;
    const config_t *cfg = a->cfg;
    gate_t *g = a->gate;
    char user[CTP_MAX_USERNAME + 1], pass[CTP_MAX_PASSWORD + 1];
    uint32_t rid_base = (uint32_t)a->user << 8;
    unsigned hb_seq = HB_SEQ_BASE;

    for (unsigned j = 0; j < cfg->repeat; j++)
        a->recs[j].user_index = a->user;

    int fd = nu_connect_tcp(cfg->host, cfg->port, cfg->connect_ms);
    if (fd < 0) {
        a->recs[0].result = BR_CONNECT_FAIL;
        log_warn(LOG_NO_REQ, "user%04u connect failed: %s", a->user, strerror(errno));
        gate_fail(g, "user%04u failed to connect: %s", a->user, strerror(errno));
        return NULL;
    }
    nu_set_timeouts(fd, cfg->io_ms, cfg->io_ms);

    security_default_credentials(a->user, user, pass);
    uint16_t st = CTP_ST_INTERNAL;
    int rc = security_client_login(fd, rid_base | 1u, user, pass, &st, NULL);
    memset(pass, 0, sizeof(pass));
    if (rc != NU_OK || st != CTP_ST_OK) {
        a->recs[0].result = BR_LOGIN_FAIL;
        a->recs[0].status = st;
        const char *why = rc != NU_OK ? nu_strerror(rc) : ctp_status_name(st);
        log_warn(rid_base | 1u, "%s login failed: %s", user, why);
        gate_fail(g, "user%04u failed to log in: %s", a->user, why);
        close(fd);
        return NULL;
    }

    /* Wait at the gate; heartbeat so the server's idle timeout does not fire. */
    pthread_mutex_lock(&g->mu);
    g->ready++;
    pthread_cond_signal(&g->cv_main);
    while (!g->go && !g->abort_round) {
        struct timespec dl;
        clock_gettime(CLOCK_MONOTONIC, &dl);
        add_ms(&dl, HEARTBEAT_MS);
        int w = pthread_cond_timedwait(&g->cv_go, &g->mu, &dl);
        if (w == ETIMEDOUT && !g->go && !g->abort_round) {
            pthread_mutex_unlock(&g->mu);   /* never hold the lock across I/O */
            uint32_t hb_rid = rid_base | (hb_seq++ & 0xFFu);
            if (hb_seq > 0xFF)
                hb_seq = HB_SEQ_BASE;
            rc = ctp_call(fd, CTP_OP_HEARTBEAT, hb_rid, NULL, 0, &st, NULL, 0, NULL);
            pthread_mutex_lock(&g->mu);
            if (rc != NU_OK) {
                pthread_mutex_unlock(&g->mu);
                a->recs[0].result = classify_rc(rc);
                gate_fail(g, "user%04u heartbeat failed while waiting for the gate: %s",
                          a->user, nu_strerror(rc));
                close(fd);
                return NULL;
            }
        }
    }
    int aborted = g->abort_round && !g->go;
    pthread_mutex_unlock(&g->mu);
    if (aborted) {
        close(fd);          /* recs stay BR_NONE */
        return NULL;
    }

    unsigned ri = a->idx % cfg->nroutes;
    uint8_t body[CTP_BOOK_REQ_SIZE], out[64];
    size_t body_len;
    uint8_t op;
    if (cfg->mode == MODE_BOOK) {
        ctp_book_req_t req = { .date = cfg->date, .train_id = cfg->train, .from = cfg->from[ri],
                               .to = cfg->to[ri], .cls = CTP_CLASS_ANY, .qty = 1 };
        op = CTP_OP_BOOK;
        body_len = (size_t)ctp_encode_book_req(body, sizeof(body), &req);
    } else {
        ctp_query_req_t req = { .date = cfg->date, .train_id = cfg->train, .from = cfg->from[ri],
                                .to = cfg->to[ri], .cls = CTP_CLASS_ANY };
        op = CTP_OP_QUERY;
        body_len = (size_t)ctp_encode_query_req(body, sizeof(body), &req);
    }

    for (unsigned j = 0; j < cfg->repeat; j++) {
        bench_record_t *r = &a->recs[j];
        size_t out_len = 0;
        r->request_id = rid_base | ((2u + j) & 0x7Fu);
        r->send_ns = nu_now_ns();
        rc = ctp_call(fd, op, r->request_id, body, body_len,
                      &r->status, out, sizeof(out), &out_len);
        if (rc != NU_OK) {
            r->result = classify_rc(rc);
            log_warn(r->request_id, "%s %s failed: %s", user, ctp_opcode_name(op),
                     nu_strerror(rc));
            break;          /* connection unusable */
        }
        r->recv_ns = nu_now_ns();
        if (op == CTP_OP_BOOK) {
            r->result = bench_classify_status(r->status);
            ctp_booked_seat_t seat;
            uint32_t left;
            size_t cnt = 0;
            if (r->status == CTP_ST_OK &&
                ctp_decode_book_res(out, out_len, &left, &seat, 1, &cnt) == 0 && cnt == 1)
                r->order_id = seat.order_id;
        } else {
            r->result = r->status == CTP_ST_OK ? BR_OK : bench_classify_status(r->status);
        }
        log_debug(r->request_id, "%s %s -> %s", user, ctp_opcode_name(op),
                  ctp_status_name(r->status));
    }
    close(fd);
    return NULL;
}

/* Raise RLIMIT_NOFILE's soft limit toward `need`; returns the new soft limit. */
static rlim_t raise_fd_limit(rlim_t need)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) < 0)
        return 0;
    if (rl.rlim_cur < need) {
        rlim_t want = need < rl.rlim_max ? need : rl.rlim_max;
        struct rlimit nr = { want, rl.rlim_max };
        if (setrlimit(RLIMIT_NOFILE, &nr) == 0)
            rl.rlim_cur = want;
    }
    return rl.rlim_cur;
}

/* Logs in a helper account on a fresh connection; returns the fd or -1. */
static int helper_login(const config_t *cfg, unsigned user_no, uint32_t rid)
{
    char user[CTP_MAX_USERNAME + 1], pass[CTP_MAX_PASSWORD + 1];
    int fd = nu_connect_tcp(cfg->host, cfg->port, cfg->connect_ms);
    if (fd < 0)
        return -1;
    nu_set_timeouts(fd, cfg->io_ms, cfg->io_ms);
    security_default_credentials(user_no, user, pass);
    uint16_t st;
    int rc = security_client_login(fd, rid, user, pass, &st, NULL);
    memset(pass, 0, sizeof(pass));
    if (rc != NU_OK || st != CTP_ST_OK) {
        close(fd);
        return -1;
    }
    return fd;
}

/* TRAINS date=0 for the first route: the travel date the server sells now. */
static int fetch_date(const config_t *cfg, unsigned user_no, uint32_t *date)
{
    static uint8_t out[CTP_MAX_BODY];
    static ctp_train_entry_t trains[CTP_TRAINS_MAX];
    uint32_t rid = (uint32_t)user_no << 8;
    int fd = helper_login(cfg, user_no, rid | 1u);
    if (fd < 0)
        return -1;
    ctp_trains_req_t req = { .date = CTP_DATE_DEFAULT, .from = cfg->from[0], .to = cfg->to[0] };
    uint8_t body[CTP_TRAINS_REQ_SIZE];
    ctp_trains_dates_t d;
    size_t out_len = 0, cnt = 0;
    uint16_t st;
    ctp_encode_trains_req(body, sizeof(body), &req);
    int rc = ctp_call(fd, CTP_OP_TRAINS, rid | 2u, body, sizeof(body), &st, out, sizeof(out), &out_len);
    close(fd);
    if (rc != NU_OK || st != CTP_ST_OK ||
        ctp_decode_trains_res(out, out_len, &d, trains, CTP_TRAINS_MAX, &cnt) != 0)
        return -1;
    *date = d.date;
    return 0;
}

/* QUERY one route of the test train; *remaining and *total are its seat counts. */
static int query_route(int fd, const config_t *cfg, uint32_t rid, uint8_t from, uint8_t to,
                       uint32_t *remaining, uint32_t *total)
{
    ctp_query_req_t req = { .date = cfg->date, .train_id = cfg->train, .from = from, .to = to,
                            .cls = CTP_CLASS_ANY };
    uint8_t body[CTP_QUERY_REQ_SIZE], out[32];
    size_t out_len = 0;
    uint32_t id;
    uint16_t st;
    ctp_encode_query_req(body, sizeof(body), &req);
    int rc = ctp_call(fd, CTP_OP_QUERY, rid, body, sizeof(body), &st, out, sizeof(out), &out_len);
    if (rc != NU_OK || st != CTP_ST_OK ||
        ctp_decode_query_res(out, out_len, &id, remaining, total) != 0)
        return -1;
    return 0;
}

/*
 * Parses "1-7" or "1-4,4-7" (station numbers or names). All routes must run
 * the same way, since one train only goes one direction.
 */
static int parse_routes(char *arg, config_t *cfg)
{
    char *save = NULL;
    cfg->nroutes = 0;
    for (char *tok = strtok_r(arg, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *dash = strchr(tok, '-');
        if (!dash || cfg->nroutes == MAX_ROUTES)
            return -1;
        *dash = '\0';
        uint8_t f = rail_station(tok), t = rail_station(dash + 1);
        if (!f || !t || f == t)
            return -1;
        if (cfg->nroutes && (f < t) != (cfg->from[0] < cfg->to[0]))
            return -1;
        cfg->from[cfg->nroutes] = f;
        cfg->to[cfg->nroutes] = t;
        cfg->nroutes++;
    }
    return cfg->nroutes ? 0 : -1;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  -h HOST     server address (default 127.0.0.1)\n"
        "  -p PORT     server port (default 9000)\n"
        "  -n N        number of concurrent connections (default 100)\n"
        "  -u FIRST    first test account number (default 1 -> user0001)\n"
        "  -T TRAIN    train every connection books (default 101; odd = southbound)\n"
        "  -R ROUTES   from-to station pairs, comma separated (default 1-7);\n"
        "              connection i uses route i %% count, e.g. 1-4,4-7 splits the seats\n"
        "  -d DATE     travel date YYYYMMDD (default: ask the server with TRAINS)\n"
        "  -m MODE     book (default, buy tickets) or query (read-only, for throughput)\n"
        "  -k K        requests per connection in query mode (default 10)\n"
        "  -c MS       connect timeout (default 5000)\n"
        "  -t MS       deadline for each request's response (default 10000)\n"
        "  -g MS       deadline for all connections to finish logging in (default 30000)\n"
        "  -o FILE     write per-request latency to a CSV file\n"
        "  -C          skip the remaining-stock check at the end\n"
        "  -v          debug log (one line per request)\n", prog);
}

int main(int argc, char **argv)
{
    config_t cfg = {
        .host = "127.0.0.1", .port = 9000, .nconn = 100, .first_user = 1,
        .train = 101, .nroutes = 1, .from = { CTP_STN_TAIPEI }, .to = { CTP_STN_KAOHSIUNG },
        .mode = MODE_BOOK, .repeat = 1,
        .connect_ms = 5000, .io_ms = 10000, .gate_ms = 30000, .check = 1,
    };
    unsigned query_repeat = 10;
    log_level_t lv = LV_WARN;
    int opt;

    while ((opt = getopt(argc, argv, "h:p:n:u:T:R:d:m:k:c:t:g:o:Cv")) != -1) {
        switch (opt) {
        case 'h': cfg.host = optarg; break;
        case 'p': cfg.port = (uint16_t)atoi(optarg); break;
        case 'n': cfg.nconn = (unsigned)atoi(optarg); break;
        case 'u': cfg.first_user = (unsigned)atoi(optarg); break;
        case 'T': {
            char *end;
            unsigned long t = strtoul(optarg, &end, 10);
            if (*optarg < '1' || *optarg > '9' || *end != '\0' || t > UINT32_MAX) {
                fprintf(stderr, "Bad -T: use a train number such as 101\n");
                return 2;
            }
            cfg.train = (uint32_t)t;
            break;
        }
        case 'R':
            if (parse_routes(optarg, &cfg) != 0) {
                fprintf(stderr, "Bad -R: use pairs like 1-7 or 1-4,4-7, all in one direction\n");
                return 2;
            }
            break;
        case 'd':
            cfg.date = (uint32_t)strtoul(optarg, NULL, 10);
            if (!ctp_date_valid(cfg.date)) {
                fprintf(stderr, "Bad -d: use a real date as YYYYMMDD\n");
                return 2;
            }
            break;
        case 'm':
            if (strcmp(optarg, "book") == 0) cfg.mode = MODE_BOOK;
            else if (strcmp(optarg, "query") == 0) cfg.mode = MODE_QUERY;
            else { usage(argv[0]); return 2; }
            break;
        case 'k': query_repeat = (unsigned)atoi(optarg); break;
        case 'c': cfg.connect_ms = atoi(optarg); break;
        case 't': cfg.io_ms = atoi(optarg); break;
        case 'g': cfg.gate_ms = atoi(optarg); break;
        case 'o': cfg.csv_path = optarg; break;
        case 'C': cfg.check = 0; break;
        case 'v': lv = LV_DEBUG; break;
        default: usage(argv[0]); return 2;
        }
    }
    if (cfg.mode == MODE_QUERY)
        cfg.repeat = query_repeat ? query_repeat : 1;
    if (cfg.nconn == 0 || cfg.first_user == 0 ||
        cfg.first_user + cfg.nconn - 1 > SEC_DEFAULT_ACCOUNTS) {
        fprintf(stderr, "Account range user%04u..user%04u is outside the default accounts 1..%u\n",
                cfg.first_user, cfg.first_user + cfg.nconn - 1, SEC_DEFAULT_ACCOUNTS);
        return 2;
    }
    for (unsigned i = 0; i < cfg.nroutes; i++) {
        if (!ctp_route_matches_train(cfg.train, cfg.from[i], cfg.to[i])) {
            fprintf(stderr, "Train %u does not run %u -> %u: odd trains run southbound "
                            "(1 -> 7), even trains northbound\n",
                    cfg.train, cfg.from[i], cfg.to[i]);
            return 2;
        }
    }
    if (cfg.repeat > 0x7E) {
        fprintf(stderr, "-k is at most 126 (the Request ID sequence has only 7 bits)\n");
        return 2;
    }
    log_init("stress", NULL, lv);
    signal(SIGPIPE, SIG_IGN);

    /* one fd per connection plus stdio and logs; the usual default is 1024 */
    rlim_t need = (rlim_t)cfg.nconn + 64;
    rlim_t got = raise_fd_limit(need);
    if (got < need) {
        fprintf(stderr, "File descriptor limit is only %lu, need %lu: run ulimit -n 4096 first\n",
                (unsigned long)got, (unsigned long)need);
        return 2;
    }

    /* helper account outside this round, used for TRAINS and the final check */
    unsigned helper;
    if (cfg.first_user + cfg.nconn <= SEC_DEFAULT_ACCOUNTS) {
        helper = cfg.first_user + cfg.nconn;
    } else if (cfg.first_user > 1) {
        helper = cfg.first_user - 1;
    } else {
        helper = cfg.first_user;   /* every account is in the round; it only queries */
        fprintf(stderr, "[stress] no spare account: the date and the check use user%04u\n",
                helper);
    }
    if (cfg.date == 0 && fetch_date(&cfg, helper, &cfg.date) != 0) {
        fprintf(stderr, "[stress] round aborted: cannot get the travel date from %s:%u\n",
                cfg.host, cfg.port);
        printf("ABORTED reason=\"cannot get the travel date (TRAINS)\"\n");
        return 2;
    }

    size_t nrec = (size_t)cfg.nconn * cfg.repeat;
    bench_record_t *recs = calloc(nrec, sizeof(*recs));
    worker_arg_t *args = calloc(cfg.nconn, sizeof(*args));
    pthread_t *tids = calloc(cfg.nconn, sizeof(*tids));
    if (!recs || !args || !tids) {
        perror("calloc");
        return 1;
    }

    gate_t gate = { .mu = PTHREAD_MUTEX_INITIALIZER };
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&gate.cv_go, &ca);
    pthread_cond_init(&gate.cv_main, &ca);

    pthread_attr_t ta;
    pthread_attr_init(&ta);
    pthread_attr_setstacksize(&ta, THREAD_STACK_SIZE);

    char dbuf[16];
    fprintf(stderr, "[stress] %s:%u  connections=%u  accounts=user%04u..user%04u  mode=%s%s\n",
            cfg.host, cfg.port, cfg.nconn, cfg.first_user,
            cfg.first_user + cfg.nconn - 1, cfg.mode == MODE_BOOK ? "BOOK" : "QUERY",
            cfg.mode == MODE_QUERY ? " (several per connection)" : "");
    fprintf(stderr, "[stress] train %u on %s, route%s", cfg.train, rail_date(cfg.date, dbuf),
            cfg.nroutes > 1 ? "s" : "");
    for (unsigned i = 0; i < cfg.nroutes; i++)
        fprintf(stderr, "%s %s -> %s", i ? "," : "", ctp_station_name(cfg.from[i]),
                ctp_station_name(cfg.to[i]));
    fprintf(stderr, "\n");

    uint64_t t_start = nu_now_ns();
    unsigned created = 0;
    for (unsigned i = 0; i < cfg.nconn; i++) {
        args[i] = (worker_arg_t){ .idx = i, .user = cfg.first_user + i, .cfg = &cfg,
                                  .gate = &gate, .recs = &recs[(size_t)i * cfg.repeat] };
        int e = pthread_create(&tids[i], &ta, worker_main, &args[i]);
        if (e != 0) {
            gate_fail(&gate, "failed to create thread #%u: %s", i + 1, strerror(e));
            break;
        }
        created++;
    }

    /* Open the gate once every worker is ready; abort on failure or deadline. */
    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    add_ms(&dl, cfg.gate_ms);
    uint64_t gate_ns = 0;

    pthread_mutex_lock(&gate.mu);
    while (!gate.abort_round && gate.ready < cfg.nconn) {
        if (pthread_cond_timedwait(&gate.cv_main, &gate.mu, &dl) == ETIMEDOUT &&
            gate.ready < cfg.nconn && !gate.abort_round) {
            gate.abort_round = 1;
            snprintf(gate.abort_reason, sizeof(gate.abort_reason),
                     "only %u/%u connections logged in within %d ms",
                     gate.ready, cfg.nconn, cfg.gate_ms);
        }
    }
    if (!gate.abort_round) {
        fprintf(stderr, "[stress] all %u connections logged in (%.1f ms), opening the gate\n",
                gate.ready, (double)(nu_now_ns() - t_start) / 1e6);
        gate_ns = nu_now_ns();
        gate.go = 1;
    }
    pthread_cond_broadcast(&gate.cv_go);
    int aborted = gate.abort_round && !gate.go;
    pthread_mutex_unlock(&gate.mu);

    for (unsigned i = 0; i < created; i++)
        pthread_join(tids[i], NULL);

    if (aborted) {
        fprintf(stderr, "[stress] round aborted: %s\n", gate.abort_reason);
        bench_summary_t s;
        bench_summarize(recs, nrec, 0, &s);
        bench_print_report(stdout, &s, "Round aborted (not counted)");
        printf("ABORTED reason=\"%s\"\n", gate.abort_reason);
        bench_print_machine(stdout, &s);
        return 2;
    }

    bench_summary_t s;
    bench_summarize(recs, nrec, gate_ns, &s);
    char title[96];
    snprintf(title, sizeof(title), "%u connections, %s results", cfg.nconn,
             cfg.mode == MODE_BOOK ? "BOOK" : "QUERY");
    bench_print_report(stdout, &s, title);

    if (cfg.check && cfg.mode == MODE_BOOK) {
        /* The whole span covered by all routes: no seat is free there once every
         * route is sold out, and with one route it is that route. */
        uint8_t lo = cfg.from[0], hi = cfg.to[0];
        for (unsigned i = 0; i < cfg.nroutes; i++) {
            uint8_t smin = cfg.from[i] < cfg.to[i] ? cfg.from[i] : cfg.to[i];
            uint8_t smax = cfg.from[i] < cfg.to[i] ? cfg.to[i] : cfg.from[i];
            lo = i == 0 || smin < lo ? smin : lo;
            hi = i == 0 || smax > hi ? smax : hi;
        }
        uint8_t span_from = cfg.from[0] < cfg.to[0] ? lo : hi;
        uint8_t span_to = cfg.from[0] < cfg.to[0] ? hi : lo;
        uint32_t rid = (uint32_t)helper << 8;
        uint32_t remaining = 0, total = 0, r_left[MAX_ROUTES];
        int fd = helper_login(&cfg, helper, rid | 1u);
        int ok = fd >= 0 && query_route(fd, &cfg, rid | 2u, span_from, span_to, &remaining, &total) == 0;
        for (unsigned i = 0; ok && i < cfg.nroutes; i++)
            ok = query_route(fd, &cfg, rid | (3u + i), cfg.from[i], cfg.to[i], &r_left[i], &total) == 0;
        if (fd >= 0)
            close(fd);
        if (ok) {
            printf("---- Seat check (QUERY on a new connection) ----\n");
            printf("  Train %u, %s -> %s: %u / %u seats left\n", cfg.train,
                   ctp_station_name(span_from), ctp_station_name(span_to), remaining, total);
            if (cfg.nroutes == 1) {
                printf("  Successful this round + remaining: %zu + %u = %zu%s\n",
                       s.count[BR_OK], remaining, s.count[BR_OK] + remaining,
                       s.count[BR_OK] + remaining == total
                           ? " (= total seats)"
                           : " (!= total seats: did the server already have orders?)");
            } else {
                for (unsigned i = 0; i < cfg.nroutes; i++)
                    printf("  %s -> %s: %u seats left\n", ctp_station_name(cfg.from[i]),
                           ctp_station_name(cfg.to[i]), r_left[i]);
            }
            printf("CHECK remaining=%u total=%u\n", remaining, total);
        } else {
            printf("CHECK unavailable\n");
        }
    }
    bench_print_machine(stdout, &s);

    if (cfg.csv_path) {
        if (bench_write_csv(cfg.csv_path, recs, nrec) == 0)
            fprintf(stderr, "[stress] per-request latency written to %s\n", cfg.csv_path);
        else
            perror(cfg.csv_path);
    }

    free(recs);
    free(args);
    free(tids);
    return s.unexpected ? 1 : 0;
}
