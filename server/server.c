#include "server_b.h"
#include "netutil.h"
#include "ticket.h"
#include "logger.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
static long number(const char *s, long lo, long hi)
{
    char *e;
    errno = 0;
    long v = strtol(s, &e, 10);
    return errno || !*s || *e || v < lo || v > hi ? -1 : v;
}
int main(int argc, char **argv)
{
    BConfig cfg = {.sale_date = TICKET_DEFAULT_DATE,
                   .ip = "127.0.0.1",
                   .orders = "orders.log",
                   .port = 9000,
                   .workers = 8,
                   .partial_ms = 3000,
                   .idle_ms = 15000,
                   .write_ms = 5000};
    int opt;
    long v;
    log_level_t level = LV_INFO;
    while ((opt = getopt(argc, argv, "p:w:t:i:s:b:a:o:m:d:rvh")) != -1) {
        switch (opt) {
        case 'p':
            v = number(optarg, 1, 65535);
            if (v < 0)
                goto usage;
            cfg.port = (uint16_t)v;
            break;
        case 'w':
            v = number(optarg, 1, B_MAX_WORKERS);
            if (v < 0)
                goto usage;
            cfg.workers = (int)v;
            break;
        case 't':
            v = number(optarg, 1, 3600000);
            if (v < 0)
                goto usage;
            cfg.partial_ms = (uint64_t)v;
            break;
        case 'i':
            v = number(optarg, 1, 3600000);
            if (v < 0)
                goto usage;
            cfg.idle_ms = (uint64_t)v;
            break;
        case 's':
            v = number(optarg, 1, 3600000);
            if (v < 0)
                goto usage;
            cfg.write_ms = (uint64_t)v;
            break;
        case 'b':
            cfg.ip = optarg;
            break;
        case 'a':
            cfg.accounts = optarg;
            break;
        case 'o':
            cfg.orders = optarg;
            break;
        case 'm':
            cfg.admin_dir = optarg;
            break;
        case 'r':
            break; /* Rail service is now the default. */
        case 'd':
            if (strlen(optarg) != 8 || strspn(optarg, "0123456789") != 8)
                goto usage;
            cfg.sale_date = (uint32_t)strtoul(optarg, NULL, 10);
            if (!ctp_date_valid(cfg.sale_date))
                goto usage;
            break;
        case 'v':
            level = LV_DEBUG;
            break;
        default:
            goto usage;
        }
    }
    if (optind != argc)
        goto usage;
    if (log_init("master", NULL, level) < 0)
        return 1;
    signal(SIGPIPE, SIG_IGN);
    if (cfg.accounts && security_load_accounts(cfg.accounts) < 0) {
        log_error(0, "account file failed");
        return 1;
    }
    int fd = nu_listen_tcp(cfg.ip, cfg.port, 2048, 1);
    if (fd < 0) {
        perror("listen");
        return 1;
    }
    int rc = b_master(fd, &cfg);
    log_close();
    return rc;
usage:
    fprintf(
        stderr,
        "usage: %s [-p port] [-w workers] [-t partial_ms] [-i idle_ms] [-s write_ms] [-b ip] [-a accounts] [-o orders.log] [-m admin_dir] [-r | -d YYYYMMDD] [-v]\n",
        argv[0]);
    return opt == 'h' ? 0 : 2;
}
