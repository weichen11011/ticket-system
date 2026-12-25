#include "server_b.h"
#include "security.h"
#include "netutil.h"
#include "ticket.h"
#include "logger.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
/* 解析整數參數，拒絕超出範圍或含多餘字元的輸入。 */
static long number(const char *s, long lo, long hi)
{
    char *e;
    errno = 0;
    long v = strtol(s, &e, 10);
    return errno || !*s || *e || v < lo || v > hi ? -1 : v;
}
int main(int argc, char **argv)
{
    /* 命令列選項可覆寫以下啟動預設值。 */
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
    uint64_t lock_ms = SEC_LOCK_MS;
    /* 先驗證連接埠、Worker 數、逾時與販售日期，再啟動服務。 */
    while ((opt = getopt(argc, argv, "p:w:t:i:s:b:a:o:m:d:L:crvh")) != -1) {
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
        case 'c':
            cfg.reset_orders = 1;
            break;
        case 'L':
            v = number(optarg, 0, 3600000);
            if (v < 0)
                goto usage;
            lock_ms = (uint64_t)v;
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
    /* 啟動 Master 前先準備日誌與帳號資料，供子行程繼承。 */
    if (log_init("master", NULL, level) < 0)
        return 1;
    signal(SIGPIPE, SIG_IGN);
    if (cfg.accounts) {
        int n = security_load_accounts(cfg.accounts);
        if (n < 0) {
            log_error(0, "account file failed");
            return 1;
        }
        size_t hashed = security_hashed_accounts();
        log_info(0, "accounts=%d hashed=%zu", n, hashed);
        if (hashed < (size_t)n)
            log_warn(0, "%zu accounts in %s store plain passwords; convert them with build/hashpw",
                     (size_t)n - hashed, cfg.accounts);
    }
    /* 登入失敗計數在 fork 前建立，所有 Worker 共用。 */
    if (security_init_lockout(SEC_FAIL_LIMIT, lock_ms) < 0) {
        log_error(0, "login lockout table failed");
        return 1;
    }
    /* 建立共用監聽 Socket，交由 Master 管理後續行程與關機。 */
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
        "usage: %s [-p port] [-w workers] [-t partial_ms] [-i idle_ms] [-s write_ms] [-b ip] [-a accounts] [-L lock_ms] [-o orders.log] [-c] [-m admin_dir] [-r | -d YYYYMMDD] [-v]\n",
        argv[0]);
    return opt == 'h' ? 0 : 2;
}
