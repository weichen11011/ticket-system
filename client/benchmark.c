/* benchmark.c - result classification and latency/throughput statistics. */
#include "benchmark.h"

#include "protocol.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static const char *const k_names[BR__COUNT] = {
    [BR_NONE]           = "not_sent",
    [BR_OK]             = "ok",
    [BR_SOLD_OUT]       = "sold_out",
    [BR_ALREADY_BOOKED] = "already_booked",
    [BR_BUSY]           = "busy",
    [BR_OTHER_STATUS]   = "other_status",
    [BR_TIMEOUT]        = "timeout",
    [BR_CONN_ERROR]     = "conn_error",
    [BR_PROTO_ERROR]    = "proto_error",
    [BR_CONNECT_FAIL]   = "connect_fail",
    [BR_LOGIN_FAIL]     = "login_fail",
};

static const char *const k_labels[BR__COUNT] = {
    [BR_NONE]           = "Not sent (round aborted)",
    [BR_OK]             = "Success (OK)",
    [BR_SOLD_OUT]       = "Sold out (SOLD_OUT)",
    [BR_ALREADY_BOOKED] = "Already booked (ALREADY_BOOKED)",
    [BR_BUSY]           = "Busy (BUSY)",
    [BR_OTHER_STATUS]   = "Other status code",
    [BR_TIMEOUT]        = "Timeout (no response)",
    [BR_CONN_ERROR]     = "Connection lost",
    [BR_PROTO_ERROR]    = "Protocol error",
    [BR_CONNECT_FAIL]   = "Connect failed",
    [BR_LOGIN_FAIL]     = "Login failed",
};

const char *bench_result_name(bench_result_t r)
{
    return (r >= 0 && r < BR__COUNT) ? k_names[r] : "?";
}

bench_result_t bench_classify_status(uint16_t status)
{
    switch (status) {
    case CTP_ST_OK:             return BR_OK;
    case CTP_ST_SOLD_OUT:       return BR_SOLD_OUT;
    case CTP_ST_ALREADY_BOOKED: return BR_ALREADY_BOOKED;
    case CTP_ST_BUSY:           return BR_BUSY;
    default:                    return BR_OTHER_STATUS;
    }
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

double bench_percentile(double *values, size_t n, double p)
{
    if (n == 0)
        return 0.0;
    qsort(values, n, sizeof(double), cmp_double);
    /* nearest-rank: the ceil(p/100 * n)-th smallest value */
    size_t rank = (size_t)ceil(p / 100.0 * (double)n);
    if (rank < 1)
        rank = 1;
    if (rank > n)
        rank = n;
    return values[rank - 1];
}

void bench_summarize(const bench_record_t *recs, size_t n, uint64_t gate_ns,
                     bench_summary_t *out)
{
    memset(out, 0, sizeof(*out));
    out->total = n;

    double *lat = malloc((n ? n : 1) * sizeof(double));
    uint64_t last_ns = gate_ns;
    double sum = 0.0;

    for (size_t i = 0; i < n; i++) {
        const bench_record_t *r = &recs[i];
        out->count[r->result]++;
        if (r->recv_ns && r->recv_ns >= r->send_ns) {
            double ms = (double)(r->recv_ns - r->send_ns) / 1e6;
            lat[out->samples++] = ms;
            sum += ms;
            if (r->recv_ns > last_ns)
                last_ns = r->recv_ns;
        }
    }

    if (out->samples) {
        out->avg_ms = sum / (double)out->samples;
        out->p50_ms = bench_percentile(lat, out->samples, 50);
        out->p95_ms = bench_percentile(lat, out->samples, 95);
        out->p99_ms = bench_percentile(lat, out->samples, 99);
        out->min_ms = lat[0];                    /* already sorted */
        out->max_ms = lat[out->samples - 1];
    }
    free(lat);

    if (gate_ns && last_ns > gate_ns) {
        out->elapsed_s = (double)(last_ns - gate_ns) / 1e9;
        out->throughput = (double)out->samples / out->elapsed_s;
    }

    out->unexpected = out->count[BR_ALREADY_BOOKED] + out->count[BR_BUSY] +
                      out->count[BR_OTHER_STATUS] + out->count[BR_TIMEOUT] +
                      out->count[BR_CONN_ERROR] + out->count[BR_PROTO_ERROR] +
                      out->count[BR_CONNECT_FAIL] + out->count[BR_LOGIN_FAIL];
}

void bench_print_report(FILE *fp, const bench_summary_t *s, const char *title)
{
    fprintf(fp, "\n==== %s ====\n", title ? title : "Stress test results");
    fprintf(fp, "  Connections: %zu\n", s->total);
    for (int r = BR_OK; r < BR__COUNT; r++)
        if (s->count[r] || r == BR_OK || r == BR_SOLD_OUT)
            fprintf(fp, "  %s: %zu\n", k_labels[r], s->count[r]);
    if (s->count[BR_NONE])
        fprintf(fp, "  %s: %zu\n", k_labels[BR_NONE], s->count[BR_NONE]);
    fprintf(fp, "  Unexpected errors: %zu\n", s->unexpected);
    fprintf(fp, "---- Latency (request sent -> response received) ----\n");
    fprintf(fp, "  Samples: %zu\n", s->samples);
    if (s->samples) {
        fprintf(fp, "  p50 / p95 / p99: %.3f / %.3f / %.3f ms\n",
                s->p50_ms, s->p95_ms, s->p99_ms);
        fprintf(fp, "  min / avg / max: %.3f / %.3f / %.3f ms\n",
                s->min_ms, s->avg_ms, s->max_ms);
        fprintf(fp, "---- Throughput ----\n");
        fprintf(fp, "  Round time: %.3f ms (gate opened -> last response)\n",
                s->elapsed_s * 1e3);
        fprintf(fp, "  Throughput: %.1f responses/s\n", s->throughput);
    }
    fflush(fp);
}

void bench_print_machine(FILE *fp, const bench_summary_t *s)
{
    fprintf(fp, "RESULT total=%zu", s->total);
    for (int r = 0; r < BR__COUNT; r++)
        fprintf(fp, " %s=%zu", k_names[r], s->count[r]);
    fprintf(fp, " unexpected=%zu samples=%zu p50_ms=%.3f p95_ms=%.3f p99_ms=%.3f"
                " elapsed_ms=%.3f throughput=%.1f\n",
            s->unexpected, s->samples, s->p50_ms, s->p95_ms, s->p99_ms,
            s->elapsed_s * 1e3, s->throughput);
    fflush(fp);
}

int bench_write_csv(const char *path, const bench_record_t *recs, size_t n)
{
    FILE *fp = fopen(path, "w");
    if (!fp)
        return -1;
    fprintf(fp, "user,request_id,result,status,order_id,latency_ms\n");
    for (size_t i = 0; i < n; i++) {
        const bench_record_t *r = &recs[i];
        double ms = (r->recv_ns && r->recv_ns >= r->send_ns)
                        ? (double)(r->recv_ns - r->send_ns) / 1e6 : -1.0;
        fprintf(fp, "user%04u,%u,%s,%s,%u,%.3f\n", r->user_index, r->request_id,
                bench_result_name(r->result),
                r->recv_ns ? ctp_status_name(r->status) : "-",
                r->order_id, ms);
    }
    return fclose(fp);
}
