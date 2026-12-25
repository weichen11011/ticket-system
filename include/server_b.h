#ifndef SERVER_B_H
#define SERVER_B_H
#include <stdint.h>
#include <sys/types.h>
#include "connbuf.h"
#include "security.h"
/* 每個 Worker 的連線上限、Worker 數量上限與關機等待時間（毫秒）。 */
#define B_MAX_CONN 256
#define B_MAX_WORKERS 64
#define B_DRAIN_MS 3000u

/* 由主程式解析並交給 Master 與 Worker 的啟動設定。 */
typedef struct {
    const char *ip;
    const char *accounts;
    const char *orders;
    const char *admin_dir;
    uint32_t sale_date;
    uint16_t port;
    int workers;
    int reset_orders; /* -c: start with an empty order log instead of replaying it */
    uint64_t partial_ms, idle_ms, write_ms;
} BConfig;
/* Worker 的單一連線槽。fd 為 -1 代表空槽。 */
typedef struct {
    int fd, closing;
    uint32_t registered_events;
    uint64_t last_ms, write_since;
    session_t session;
    connbuf_t cb;
} BConn;
/* 連線逾時判定與 Worker 入口。 */
const char *b_timeout(const BConn *c, const BConfig *cfg, uint64_t now);
int b_worker(int listener, const BConfig *cfg, int index, int admin_fd);
/* 唯讀管理快照的生命週期與匯出介面。 */
int b_admin_open(const char *directory);
void b_admin_close(int fd, const char *directory, int workers);
void b_admin_server(int fd, const pid_t *workers, int count, uint32_t sale_date);
void b_admin_worker(int fd, int index, const BConn *connections, uint64_t now);
/* Master 入口與完整 CTP 封包的分派介面。 */
int b_master(int listener, const BConfig *cfg);
int b_dispatch(BConn *c, const ctp_packet_t *p);
#endif
