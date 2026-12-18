#include "server_b.h"
#include "ipc.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ADMIN_ORDER_LIMIT 20
#define ADMIN_NAME_SIZE 32

/* 先寫入僅擁有者可讀寫的暫存檔，避免公開寫到一半的快照。 */
static FILE *snapshot_open(int dir, const char *name, char temp[ADMIN_NAME_SIZE])
{
    snprintf(temp, ADMIN_NAME_SIZE, ".%s.tmp", name);
    int fd = openat(dir, temp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return NULL;
    FILE *file = fdopen(fd, "w");
    if (!file)
        close(fd);
    return file;
}

/* 寫完後以重新命名發布快照。若寫入或發布失敗，就移除暫存檔。 */
static void snapshot_publish(int dir, const char *name, const char *temp, FILE *file)
{
    int failed = ferror(file);
    if (fclose(file) == 0 && !failed && renameat(dir, temp, dir, name) == 0)
        return;
    unlinkat(dir, temp, 0);
}

/* 建立僅擁有者可存取的快照目錄，保留目錄描述元供後續操作。 */
int b_admin_open(const char *directory)
{
    if (mkdir(directory, 0700) < 0)
        return -1;
    int fd = open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int saved = errno;
    if (fd >= 0) {
        struct stat info;
        if (fstat(fd, &info) == 0) {
            if ((info.st_mode & 0777) == 0700)
                return fd;
            saved = EACCES;
        } else {
            saved = errno;
        }
        close(fd);
    }
    rmdir(directory);
    errno = saved;
    return -1;
}

/* 關機時移除 Master 與 Worker 的快照與暫存檔。 */
void b_admin_close(int fd, const char *directory, int workers)
{
    unlinkat(fd, "server.tsv", 0);
    unlinkat(fd, ".server.tsv.tmp", 0);
    for (int i = 1; i <= workers; i++) {
        char name[ADMIN_NAME_SIZE];
        snprintf(name, sizeof name, "worker-%d.tsv", i);
        unlinkat(fd, name, 0);
        snprintf(name, sizeof name, ".worker-%d.tsv.tmp", i);
        unlinkat(fd, name, 0);
    }
    close(fd);
    rmdir(directory);
}

/* 從共享記憶體複製票務快照，釋放共享鎖後才寫檔。 */
void b_admin_server(int fd, const pid_t *workers, int count, uint32_t sale_date)
{
    uint8_t seats[TICKET_TRAIN_COUNT][TICKET_SEAT_COUNT];
    unsigned rows = 0, active = 0;
    Order orders[ADMIN_ORDER_LIMIT];
    int available = sem_trywait(&shared->lock) == 0;
    if (available) {
        memcpy(seats, shared->seats, sizeof seats);
        for (unsigned i = 0; i < shared->count; i++)
            active += shared->orders[i].ticket.state == ORDER_ACTIVE;
        /* Slots are reused after cancellation, so slot order is not age order. */
        rows = orders_newest(orders, ADMIN_ORDER_LIMIT, 0, 0);
        tx_unlock();
    }

    /* 共享鎖忙碌時仍發布 Worker PID 與販售日期，略過這輪票務資料。 */
    char temp[ADMIN_NAME_SIZE];
    FILE *file = snapshot_open(fd, "server.tsv", temp);
    if (!file)
        return;
    for (int i = 0; i < count; i++)
        fprintf(file, "worker\t%d\t%ld\n", i + 1, (long)workers[i]);
    fprintf(file, "rail\t%u\n", sale_date);
    if (available) {
        fprintf(file, "active\t%u\n", active);
        for (unsigned train = 0; train < TICKET_TRAIN_COUNT; train++) {
            fprintf(file, "legs\t%u", 101 + train);
            for (unsigned leg = 0; leg < CTP_LEG_COUNT; leg++) {
                unsigned remaining = 0;
                for (unsigned seat = 0; seat < TICKET_SEAT_COUNT; seat++)
                    remaining += !(seats[train][seat] & (1u << leg));
                fprintf(file, "\t%u", remaining);
            }
            fputc('\n', file);
        }
        for (unsigned i = 0; i < rows; i++) {
            const TicketOrder *t = &orders[i].ticket;
            fprintf(file, "order\t%u\t%u\t%u\t%u\t%u\t%u\t%u-%u%c\t%u\n", t->order_id,
                    orders[i].account, t->date, t->train_id, t->from, t->to, t->seat.car,
                    t->seat.row, t->seat.seat, t->state);
        }
    }
    snapshot_publish(fd, "server.tsv", temp, file);
}

/* 匯出連線與閒置秒數，寫出前替換使用者名稱中的控制字元。 */
void b_admin_worker(int fd, int index, const BConn *connections, uint64_t now)
{
    char name[ADMIN_NAME_SIZE], temp[ADMIN_NAME_SIZE];
    snprintf(name, sizeof name, "worker-%d.tsv", index);
    FILE *file = snapshot_open(fd, name, temp);
    if (!file)
        return;
    fprintf(file, "%ld\n", (long)getpid());
    for (unsigned i = 0; i < B_MAX_CONN; i++) {
        const BConn *conn = &connections[i];
        if (conn->fd < 0)
            continue;
        const session_t *session = &conn->session;
        fprintf(file, "%" PRIu32 "\t%" PRIu64 "\t", session->authenticated ? session->user_id : 0,
                (now - conn->last_ms) / 1000);
        if (session->authenticated) {
            for (const unsigned char *c = (const unsigned char *)session->username; *c; c++)
                fputc(*c < 32 || *c == 127 ? '?' : *c, file);
        }
        fputc('\n', file);
    }
    snapshot_publish(fd, name, temp, file);
}
