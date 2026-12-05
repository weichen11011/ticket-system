/*
 * logger.c — 含 PID 與 Request ID 的日誌
 */
#include "logger.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int         g_fd = STDERR_FILENO;
static int         g_own_fd;
static log_level_t g_level = LV_INFO;
static char        g_role[32] = "proc";

static const char *lv_name(log_level_t lv)
{
    switch (lv) {
    case LV_DEBUG: return "DEBUG";
    case LV_INFO:  return "INFO ";
    case LV_WARN:  return "WARN ";
    case LV_ERROR: return "ERROR";
    default:       return "?????";
    }
}

void log_set_role(const char *role)
{
    if (role)
        snprintf(g_role, sizeof(g_role), "%s", role);
}

void log_set_level(log_level_t min_level)
{
    g_level = min_level;
}

log_level_t log_get_level(void)
{
    return g_level;
}

log_level_t log_level_parse(const char *s)
{
    if (!s)                          return LV_INFO;
    if (strcasecmp(s, "debug") == 0) return LV_DEBUG;
    if (strcasecmp(s, "warn") == 0)  return LV_WARN;
    if (strcasecmp(s, "error") == 0) return LV_ERROR;
    if (strcasecmp(s, "off") == 0)   return LV_OFF;
    return LV_INFO;
}

int log_init(const char *role, const char *path, log_level_t min_level)
{
    log_close();
    log_set_role(role);
    g_level = min_level;
    if (path == NULL || path[0] == '\0') {
        g_fd = STDERR_FILENO;
        return 0;
    }
    /* O_APPEND：多個行程共用同一檔案時，每次 write 都附加在檔尾 */
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) {
        g_fd = STDERR_FILENO;
        return -1;
    }
    g_fd = fd;
    g_own_fd = 1;
    return 0;
}

void log_close(void)
{
    if (g_own_fd && g_fd >= 0)
        close(g_fd);
    g_fd = STDERR_FILENO;
    g_own_fd = 0;
}

static void log_vwrite(log_level_t lv, uint32_t request_id,
                       const char *fmt, va_list ap)
{
    char line[1024];
    struct timeval tv;
    struct tm tm;
    int saved_errno = errno;

    gettimeofday(&tv, NULL);
    localtime_r(&tv.tv_sec, &tm);

    int n = snprintf(line, sizeof(line),
                     "%04d-%02d-%02d %02d:%02d:%02d.%03ld %s [%s pid=%d] ",
                     tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                     tm.tm_hour, tm.tm_min, tm.tm_sec, (long)(tv.tv_usec / 1000),
                     lv_name(lv), g_role, (int)getpid());
    if (request_id != LOG_NO_REQ)
        n += snprintf(line + n, sizeof(line) - (size_t)n, "req=%u ", request_id);
    else
        n += snprintf(line + n, sizeof(line) - (size_t)n, "req=- ");

    if (n < (int)sizeof(line) - 1) {
        int m = vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
        n = (m < 0) ? n : n + m;
    }
    if (n > (int)sizeof(line) - 2)
        n = (int)sizeof(line) - 2;     /* 過長截斷 */
    line[n++] = '\n';

    /* 單次 write：行內容不會與其他行程交錯 */
    ssize_t w;
    do {
        w = write(g_fd, line, (size_t)n);
    } while (w < 0 && errno == EINTR);
    errno = saved_errno;
}

void log_write(log_level_t lv, uint32_t request_id, const char *fmt, ...)
{
    if (lv < g_level || g_level == LV_OFF)
        return;
    va_list ap;
    va_start(ap, fmt);
    log_vwrite(lv, request_id, fmt, ap);
    va_end(ap);
}

void log_packet(log_level_t lv, const char *dir, const ctp_header_t *h)
{
    log_write(lv, h->request_id, "%s %s op=0x%02X len=%u crc=%08X",
              dir, ctp_opcode_name(h->opcode), h->opcode, h->length, h->crc32);
}
