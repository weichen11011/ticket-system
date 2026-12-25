#include "server_b.h"
#include "ipc.h"
#include "logger.h"
#include "netutil.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>
_Static_assert(SEC_MAX_ACCOUNTS == TICKET_ACCOUNT_MAX, "ticket index must cover every account");
#define WRITER_RESTART_MAX 5
#define WRITER_RESTART_WINDOW_MS 10000u
/* 啟動指定槽位的 Worker，並在子行程關閉 Master 專用的 signalfd。 */
static pid_t spawn(int listener, int sfd, int journal, const BConfig *cfg, int index, int admin_fd)
{
    pid_t master = getpid();
    pid_t p = fork();
    if (p == 0) {
        /* Master 死亡時收到 SIGTERM（已封鎖，由 signalfd 讀取），照一般關機流程排空。 */
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != master)
            (void)kill(getpid(), SIGTERM);
        close(sfd);
        close(journal); /* only the Master and the Writer hold the journal (and its flock) */
        _exit(b_worker(listener, cfg, index + 1, admin_fd));
    }
    if (p > 0)
        log_info(0, "worker slot=%d pid=%ld", index + 1, (long)p);
    return p;
}
/* 子行程異常退出後確認共享鎖可用。持鎖者死亡時 tx_lock() 會撤銷未完成的交易並修復；
 * 只有修復失敗（ENOTRECOVERABLE）或鎖持續忙碌時才回報不健康。 */
static int lock_healthy(void)
{
    for (int i = 0; i < 5; i++) {
        if (tx_lock() == 0) {
            tx_unlock();
            return 1;
        }
        if (errno != ETIMEDOUT)
            return 0;
    }
    return 0;
}
/* 逾期時送出 SIGKILL，並等待核心交回子行程的退出狀態。 */
static void force_reap(pid_t p)
{
    if (p <= 0)
        return;
    (void)kill(p, SIGKILL);
    while (waitpid(p, NULL, 0) < 0 && errno == EINTR) {
    }
}
/* 先通知 Worker 排空回應，期限到後強制回收。 */
static void stop_workers(pid_t *p, int n)
{
    for (int i = 0; i < n; i++)
        if (p[i] > 0)
            (void)kill(p[i], SIGTERM);
    uint64_t deadline = nu_now_ms() + B_DRAIN_MS + 1000;
    for (;;) {
        int left = 0;
        for (int i = 0; i < n; i++)
            if (p[i] > 0) {
                pid_t r = waitpid(p[i], NULL, WNOHANG);
                if (r == p[i] || (r < 0 && errno == ECHILD))
                    p[i] = 0;
                else
                    left++;
            }
        if (!left)
            return;
        if (nu_now_ms() >= deadline)
            break;
        usleep(20000);
    }
    for (int i = 0; i < n; i++)
        if (p[i] > 0) {
            force_reap(p[i]);
            p[i] = 0;
        }
}
/* Master 建立共享資源、監看子行程並協調關機。 */
int b_master(int listener, const BConfig *cfg)
{
    pid_t workers[B_MAX_WORKERS] = {0}, writer = -1;
    int sfd = -1, admin_fd = -1, journal = -1, ipc = 0, rc = 1, stop = 0;
    sigset_t mask;
    /* 在 fork 前封鎖指定訊號，讓 Master 透過 signalfd 讀取。 */
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) < 0)
        goto done;
    sfd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (sfd < 0)
        goto done;
    /* 依販售日期建立票務 IPC，再依選項啟用管理快照。 */
    ipc_remove_stale();
    if (ipc_init_date(cfg->sale_date) < 0) {
        log_error(0, "ipc_init failed errno=%d", errno);
        goto done;
    }
    ipc = 1;
    if (cfg->admin_dir) {
        admin_fd = b_admin_open(cfg->admin_dir);
        if (admin_fd < 0) {
            log_error(0, "admin directory unavailable: %s (errno=%d)", cfg->admin_dir, errno);
            goto done;
        }
    }
    /* 重播訂單日誌，還原座位、訂單與下一個訂單編號；日誌有誤就拒絕啟動。 */
    JournalStats js;
    journal = journal_open(cfg->orders, cfg->reset_orders, &js);
    if (journal < 0) {
        log_error(0, "order log rejected: %s", js.error);
        goto done;
    }
    if (cfg->reset_orders)
        log_info(0, "order log %s cleared", cfg->orders);
    else
        log_info(0, "order log %s replayed: lines=%u applied=%u skipped=%u active=%u", cfg->orders,
                 js.lines, js.applied, js.skipped, js.active);
    if (js.dropped)
        log_warn(0,
                 "order log: dropped %u lines of multi-seat BOOKs that were never written in full",
                 js.dropped);
    if (js.trimmed)
        log_warn(0, "order log: cut %lu bytes of a half-written last line", js.trimmed);
    /* C writer inherits blocked signals; orderly stop uses MQ sentinel, forced fallback uses SIGKILL. */
    writer = writer_start(journal);
    if (writer <= 0) {
        log_error(0, "writer_start failed");
        goto done;
    }
    log_info(0, "writer pid=%ld", (long)writer);
    /* 全部 Worker 建立後才輸出 READY，供啟動腳本判斷。 */
    for (int i = 0; i < cfg->workers; i++) {
        workers[i] = spawn(listener, sfd, journal, cfg, i, admin_fd);
        if (workers[i] < 0)
            goto done;
    }
    log_info(0, "master pid=%ld listen=%s:%u workers=%d", (long)getpid(), cfg->ip, cfg->port,
             cfg->workers);
    printf("READY %u\n", cfg->port);
    fflush(stdout);
    rc = 0;
    uint64_t last_admin = 0, writer_window = 0;
    int writer_restarts = 0;
    /* 等待子行程或關機訊號。有啟用管理模式時定期更新快照。 */
    while (!stop) {
        if (admin_fd >= 0) {
            uint64_t now = nu_now_ms();
            if (!last_admin || now - last_admin >= 1000) {
                b_admin_server(admin_fd, workers, cfg->workers, cfg->sale_date);
                last_admin = now;
            }
        }
        struct pollfd f = {.fd = sfd, .events = POLLIN};
        int r = poll(&f, 1, admin_fd >= 0 ? 1000 : -1);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            rc = 1;
            break;
        }
        if (f.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            rc = 1;
            break;
        }
        struct signalfd_siginfo si;
        int child = 0;
        while (read(sfd, &si, sizeof si) == sizeof si) {
            if (si.ssi_signo == SIGINT || si.ssi_signo == SIGTERM)
                stop = 1;
            else if (si.ssi_signo == SIGCHLD)
                child = 1;
        }
        if (stop)
            break;
        if (!child)
            continue;
        /* Never use waitpid(-1): C's writer_stop owns writer reaping in normal shutdown. */
        int status;
        pid_t rwriter = waitpid(writer, &status, WNOHANG);
        if (rwriter == writer) {
            /* 未寫入的事件仍在共享記憶體，新的 Writer 從 event_done 接著寫；
             * 重複寫入的最後一批由重播規則處理。短時間內反覆死亡就停止服務。 */
            uint64_t now = nu_now_ms();
            if (now - writer_window >= WRITER_RESTART_WINDOW_MS) {
                writer_window = now;
                writer_restarts = 0;
            }
            writer = -1;
            if (++writer_restarts > WRITER_RESTART_MAX) {
                log_error(0, "writer died %d times in %u ms; stopping service", writer_restarts,
                          WRITER_RESTART_WINDOW_MS);
                rc = 1;
                break;
            }
            if (!lock_healthy()) {
                log_error(0, "ticket lock unusable after the writer died; controlled stop");
                rc = 1;
                break;
            }
            if (journal_repair(journal) < 0) {
                log_error(0, "order log repair failed errno=%d", errno);
                rc = 1;
                break;
            }
            writer = writer_start(journal);
            if (writer <= 0) {
                log_error(0, "writer restart failed");
                rc = 1;
                break;
            }
            log_warn(0, "writer died (status=%d); restarted pid=%ld", status, (long)writer);
        }
        /* 逐槽回收已退出的 Worker。共享鎖可用時，在相同槽位補建。 */
        for (int i = 0; i < cfg->workers; i++) {
            pid_t p = workers[i];
            if (p <= 0)
                continue;
            pid_t dead = waitpid(p, &status, WNOHANG);
            if (dead != p)
                continue;
            workers[i] = 0;
            log_warn(0, "worker died pid=%ld slot=%d", (long)p, i + 1);
            if (!lock_healthy()) {
                log_error(0, "ticket lock unusable after a worker died; controlled stop");
                rc = 1;
                stop = 1;
                break;
            }
            workers[i] = spawn(listener, sfd, journal, cfg, i, admin_fd);
            if (workers[i] <= 0) {
                rc = 1;
                stop = 1;
                break;
            }
            log_info(0, "respawn old=%ld new=%ld", (long)p, (long)workers[i]);
        }
    }
/* 先回收 Worker，再停止訂單寫入行程，最後移除管理快照與 IPC。 */
done:
    close(listener);
    stop_workers(workers, cfg->workers);
    if (writer > 0) {
        if (writer_stop(writer) < 0) {
            log_error(
                0,
                "writer_stop failed; forced cleanup"); /* writer_stop may already have reaped writer. Check before kill. */
            pid_t r = waitpid(writer, NULL, WNOHANG);
            if (r == 0)
                force_reap(writer);
            rc = 1;
        }
    }
    if (journal >= 0)
        close(journal);
    if (admin_fd >= 0)
        b_admin_close(admin_fd, cfg->admin_dir, cfg->workers);
    if (ipc)
        ipc_cleanup();
    if (sfd >= 0)
        close(sfd);
    log_info(0, "shutdown complete rc=%d", rc);
    return rc;
}
