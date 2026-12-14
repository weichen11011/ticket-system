/*
 * stress_test.c - multi-threaded load generator.
 *
 * One thread per connection, one test account per thread. All threads log in,
 * wait at a shared gate (sending heartbeats so idle timeouts do not fire), and
 * send BOOK/QUERY together once every connection is ready. Any connect, login
 * or heartbeat failure aborts the round so no thread waits forever.
 *
 * Request ID = (account << 8) | seq: 1 = LOGIN, 2+ = BOOK/QUERY, 0x80+ = HEARTBEAT.
 *
 *   ./build/stress_test -n 1000 -p 9000 -o lat.csv
 */
#include "benchmark.h"

#include "logger.h"
#include "netutil.h"
#include "protocol.h"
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

typedef enum { MODE_BOOK, MODE_QUERY } mode_t_;

typedef struct {
    const char *host;
    uint16_t    port;
    unsigned    nconn;
    unsigned    first_user;
    uint32_t    event_id;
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

    uint8_t body[4], out[64];
    ctp_put_u32(body, cfg->event_id);
    uint8_t op = cfg->mode == MODE_BOOK ? CTP_OP_BOOK : CTP_OP_QUERY;

    for (unsigned j = 0; j < cfg->repeat; j++) {
        bench_record_t *r = &a->recs[j];
        size_t out_len = 0;
        r->request_id = rid_base | ((2u + j) & 0x7Fu);
        r->send_ns = nu_now_ns();
        rc = ctp_call(fd, op, r->request_id, body, sizeof(body),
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
            if (r->status == CTP_ST_OK && out_len >= 4)
                r->order_id = ctp_get_u32(out);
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

/* Query stock on a fresh connection to verify OK count + remaining == total. */
static int check_remaining(const config_t *cfg, unsigned checker_user,
                           uint32_t *remaining, uint32_t *total)
{
    char user[CTP_MAX_USERNAME + 1], pass[CTP_MAX_PASSWORD + 1];
    int fd = nu_connect_tcp(cfg->host, cfg->port, cfg->connect_ms);
    if (fd < 0)
        return -1;
    nu_set_timeouts(fd, cfg->io_ms, cfg->io_ms);
    security_default_credentials(checker_user, user, pass);
    uint16_t st;
    uint32_t rid = (uint32_t)checker_user << 8;
    int rc = security_client_login(fd, rid | 1u, user, pass, &st, NULL);
    if (rc != NU_OK || st != CTP_ST_OK) {
        close(fd);
        return -1;
    }
    uint8_t body[4], out[16];
    size_t out_len = 0;
    ctp_put_u32(body, cfg->event_id);
    rc = ctp_call(fd, CTP_OP_QUERY, rid | 2u, body, 4, &st, out, sizeof(out), &out_len);
    close(fd);
    if (rc != NU_OK || st != CTP_ST_OK || out_len < 12)
        return -1;
    *remaining = ctp_get_u32(out + 4);
    *total = ctp_get_u32(out + 8);
    return 0;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  -h HOST     server address (default 127.0.0.1)\n"
        "  -p PORT     server port (default 9000)\n"
        "  -n N        number of concurrent connections (default 100)\n"
        "  -u FIRST    first test account number (default 1 -> user0001)\n"
        "  -e EVENT    event ID (default 1)\n"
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
        .event_id = 1, .mode = MODE_BOOK, .repeat = 1,
        .connect_ms = 5000, .io_ms = 10000, .gate_ms = 30000, .check = 1,
    };
    unsigned query_repeat = 10;
    log_level_t lv = LV_WARN;
    int opt;

    while ((opt = getopt(argc, argv, "h:p:n:u:e:m:k:c:t:g:o:Cv")) != -1) {
        switch (opt) {
        case 'h': cfg.host = optarg; break;
        case 'p': cfg.port = (uint16_t)atoi(optarg); break;
        case 'n': cfg.nconn = (unsigned)atoi(optarg); break;
        case 'u': cfg.first_user = (unsigned)atoi(optarg); break;
        case 'e': cfg.event_id = (uint32_t)strtoul(optarg, NULL, 10); break;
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

    fprintf(stderr, "[stress] %s:%u  connections=%u  accounts=user%04u..user%04u  mode=%s%s\n",
            cfg.host, cfg.port, cfg.nconn, cfg.first_user,
            cfg.first_user + cfg.nconn - 1, cfg.mode == MODE_BOOK ? "BOOK" : "QUERY",
            cfg.mode == MODE_QUERY ? " (several per connection)" : "");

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
        unsigned checker = cfg.first_user + cfg.nconn;   /* not used by this round */
        uint32_t remaining = 0, total = 0;
        if (checker <= SEC_DEFAULT_ACCOUNTS &&
            check_remaining(&cfg, checker, &remaining, &total) == 0) {
            printf("---- Stock check (QUERY on a new connection) ----\n");
            printf("  Remaining / total tickets: %u / %u\n", remaining, total);
            printf("  Successful this round + remaining: %zu + %u = %zu%s\n",
                   s.count[BR_OK], remaining, s.count[BR_OK] + remaining,
                   s.count[BR_OK] + remaining == total
                       ? " (= total tickets)"
                       : " (!= total tickets: did the server already have orders?)");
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
