/*
 * logger.h — 含時間、角色、PID 與 Request ID 的日誌
 *
 * 輸出格式（一行一筆，單次 write() 寫入，多行程 / 多執行緒不會交錯）：
 *   2026-12-04 13:05:21.042 INFO  [worker-3 pid=4321] req=17 BOOK user0012 -> OK
 *
 * 用法：
 *   log_init("master", "server.log", LV_INFO);   // path 為 NULL 則寫 stderr
 *   ... fork() 後在子行程 ...
 *   log_set_role("worker-3");
 *   log_info(req_id, "BOOK %s -> %s", user, ctp_status_name(st));
 *
 * 安全：呼叫端不得把密碼或 LOGIN body 傳進日誌。
 */
#ifndef CTP_LOGGER_H
#define CTP_LOGGER_H

#include <stdint.h>

#include "protocol.h"

typedef enum {
    LV_DEBUG = 0,
    LV_INFO,
    LV_WARN,
    LV_ERROR,
    LV_OFF
} log_level_t;

/* 不需要 Request ID 時傳這個 */
#define LOG_NO_REQ 0u

int  log_init(const char *role, const char *path, log_level_t min_level);
void log_set_role(const char *role);
void log_set_level(log_level_t min_level);
log_level_t log_get_level(void);
/* 從字串解析等級（"debug"/"info"/"warn"/"error"/"off"），不認得回傳 LV_INFO */
log_level_t log_level_parse(const char *s);
void log_close(void);

void log_write(log_level_t lv, uint32_t request_id, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* 記錄封包摘要：dir 為 "RX" / "TX" */
void log_packet(log_level_t lv, const char *dir, const ctp_header_t *h);

#define log_debug(req, ...) log_write(LV_DEBUG, (req), __VA_ARGS__)
#define log_info(req, ...)  log_write(LV_INFO,  (req), __VA_ARGS__)
#define log_warn(req, ...)  log_write(LV_WARN,  (req), __VA_ARGS__)
#define log_error(req, ...) log_write(LV_ERROR, (req), __VA_ARGS__)

#endif /* CTP_LOGGER_H */
