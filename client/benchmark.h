/*
 * benchmark.h - per-request results and latency/throughput statistics.
 *
 * Each stress-test thread writes only its own bench_record_t, so no locking
 * is needed; the main thread summarizes after joining all threads.
 */
#ifndef CLIENT_BENCHMARK_H
#define CLIENT_BENCHMARK_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef enum {
    BR_NONE = 0,        /* not sent (round aborted) */
    BR_OK,
    BR_SOLD_OUT,
    BR_ALREADY_BOOKED,
    BR_BUSY,
    BR_OTHER_STATUS,
    BR_TIMEOUT,
    BR_CONN_ERROR,
    BR_PROTO_ERROR,
    BR_CONNECT_FAIL,
    BR_LOGIN_FAIL,
    BR__COUNT
} bench_result_t;

typedef struct {
    bench_result_t result;
    uint16_t       status;      /* CTP status, valid when recv_ns != 0 */
    uint32_t       user_index;
    uint32_t       request_id;
    uint32_t       order_id;
    uint64_t       send_ns;     /* monotonic clock */
    uint64_t       recv_ns;     /* 0 = no response */
} bench_record_t;

typedef struct {
    size_t   total;
    size_t   count[BR__COUNT];
    size_t   samples;           /* requests with a response */
    double   p50_ms, p95_ms, p99_ms, min_ms, max_ms, avg_ms;
    double   elapsed_s;         /* gate open -> last response */
    double   throughput;        /* responses per second */
    size_t   unexpected;        /* everything except OK, SOLD_OUT and NONE */
} bench_summary_t;

const char *bench_result_name(bench_result_t r);
bench_result_t bench_classify_status(uint16_t status);

/* Nearest-rank percentile. Sorts values in place. */
double bench_percentile(double *values, size_t n, double p);

void bench_summarize(const bench_record_t *recs, size_t n, uint64_t gate_ns,
                     bench_summary_t *out);
void bench_print_report(FILE *fp, const bench_summary_t *s, const char *title);

/* Single "RESULT key=value ..." line parsed by tests/test_concurrency.py. */
void bench_print_machine(FILE *fp, const bench_summary_t *s);

int bench_write_csv(const char *path, const bench_record_t *recs, size_t n);

#endif /* CLIENT_BENCHMARK_H */
