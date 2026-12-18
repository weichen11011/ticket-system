#include "server_b.h"
#include "ipc.h"
#include "logger.h"
#include "netutil.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>
static pid_t spawn(int listener, int sfd, const BConfig *cfg, int index, int admin_fd)
{
    pid_t p = fork();
    if (p == 0) {
        close(sfd);
        _exit(b_worker(listener, cfg, index + 1, admin_fd));
    }
    if (p > 0)
        log_info(0, "worker slot=%d pid=%ld", index + 1, (long)p);
    return p;
}
static int lock_healthy(void)
{ /* Probe, never blindly post a lock after a crash. */
    struct timespec t;
    if (clock_gettime(CLOCK_REALTIME, &t) < 0)
        return 0;
    t.tv_nsec += 100000000;
    if (t.tv_nsec >= 1000000000) {
        t.tv_sec++;
        t.tv_nsec -= 1000000000;
    }
    int r;
    do {
        r = sem_timedwait(&shared->lock, &t);
    } while (r < 0 && errno == EINTR);
    if (r < 0)
        return 0;
    return sem_post(&shared->lock) == 0;
}
static void force_reap(pid_t p)
{
    if (p <= 0)
        return;
    (void)kill(p, SIGKILL);
    while (waitpid(p, NULL, 0) < 0 && errno == EINTR) {
    }
}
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
int b_master(int listener, const BConfig *cfg)
{
    pid_t workers[B_MAX_WORKERS] = {0}, writer = -1;
    int sfd = -1, admin_fd = -1, ipc = 0, rc = 1, stop = 0;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) < 0)
        goto done;
    sfd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (sfd < 0)
        goto done;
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
    /* C writer inherits blocked signals; orderly stop uses MQ sentinel, forced fallback uses SIGKILL. */
    writer = writer_start(cfg->orders);
    if (writer <= 0) {
        log_error(0, "writer_start failed");
        goto done;
    }
    log_info(0, "writer pid=%ld", (long)writer);
    for (int i = 0; i < cfg->workers; i++) {
        workers[i] = spawn(listener, sfd, cfg, i, admin_fd);
        if (workers[i] < 0)
            goto done;
    }
    log_info(0, "master pid=%ld listen=%s:%u workers=%d", (long)getpid(), cfg->ip, cfg->port,
             cfg->workers);
    printf("READY %u\n", cfg->port);
    fflush(stdout);
    rc = 0;
    uint64_t last_admin = 0;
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
            log_error(0, "writer died; stopping service");
            writer = -1;
            rc = 1;
            break;
        }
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
                log_error(0, "possible semaphore owner death; controlled stop, restart required");
                rc = 1;
                stop = 1;
                break;
            }
            workers[i] = spawn(listener, sfd, cfg, i, admin_fd);
            if (workers[i] <= 0) {
                rc = 1;
                stop = 1;
                break;
            }
            log_info(0, "respawn old=%ld new=%ld", (long)p, (long)workers[i]);
        }
    }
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
    if (admin_fd >= 0)
        b_admin_close(admin_fd, cfg->admin_dir, cfg->workers);
    if (ipc)
        ipc_cleanup();
    if (sfd >= 0)
        close(sfd);
    log_info(0, "shutdown complete rc=%d", rc);
    return rc;
}
