/*
 * security.h — Login Handshake 與連線內 Session 驗證
 *
 * 帳號來源：
 *   1. 預設：user0001 .. user<N> 對應密碼 pass0001 .. pass<N>（N = SEC_DEFAULT_ACCOUNTS）
 *   2. 若呼叫 security_load_accounts(path)，改用檔案內的帳號（每行 "帳號 密碼"）。
 *      密碼欄以 '$' 開頭時是 crypt(3) 的加鹽雜湊（tools/hashpw 產生），否則是明文。
 *      帳號編號 = 檔案中的順序，所以帳號只能往後加。
 * 帳號表應在 Master fork() 前載入，Worker 繼承唯讀副本。
 *
 * 日誌一律只記帳號，不記密碼。
 */
#ifndef CTP_SECURITY_H
#define CTP_SECURITY_H

#include <stddef.h>
#include <stdint.h>

#include "protocol.h"

#define SEC_DEFAULT_ACCOUNTS 2000u
#define SEC_MAX_ACCOUNTS     4096u
#define SEC_MAX_SECRET       160u     /* 帳號檔密碼欄最長（雜湊）  */
#define SEC_FAIL_LIMIT       5u       /* 連續失敗幾次後暫停        */
#define SEC_LOCK_MS          30000u   /* 暫停多久（毫秒）          */

/* 每條連線一份，放在 B 的連線狀態裡；連線關閉即失效 */
typedef struct {
    int      authenticated;
    uint32_t user_id;                        /* 1-based，交給票務層當帳號鍵 */
    char     username[CTP_MAX_USERNAME + 1];
    uint64_t login_ms;                       /* 單調時鐘 */
} session_t;

void session_init(session_t *s);

/* 載入帳號檔；回傳載入筆數，失敗回傳 -1。path 為 NULL 則回到預設帳號 */
int security_load_accounts(const char *path);
/* 帳號檔中以雜湊儲存密碼的筆數 */
size_t security_hashed_accounts(void);

/*
 * 登入失敗限制：同一帳號連續失敗 limit 次後暫停 lock_ms 毫秒（不是永久鎖定），
 * 成功登入會歸零。計數放在共享匿名記憶體，必須在 fork() 前呼叫，所有 Worker 共用。
 * limit 或 lock_ms 為 0 表示不限制。沒有呼叫時也不限制。
 */
int security_init_lockout(unsigned limit, uint64_t lock_ms);

/* 驗證帳密：OK 時寫入 *user_id；否則回傳 CTP_ST_AUTH_FAIL */
ctp_status_t security_check_credentials(const char *user, const char *pass,
                                        uint32_t *user_id);

/*
 * Server：處理 LOGIN body。
 *   CTP_ST_OK          登入成功，s 已更新
 *   CTP_ST_AUTH_FAIL   帳密錯誤
 *   CTP_ST_BAD_REQUEST Body 格式錯誤，或此連線已登入
 */
ctp_status_t session_login(session_t *s, const uint8_t *body, size_t len);
void         session_logout(session_t *s);

/*
 * Server：檢查此連線能否執行 opcode。
 *   LOGIN / HEARTBEAT 不需登入；LOGOUT / QUERY / BOOK / CANCEL / ORDER 需要。
 *   未知 OpCode 回傳 CTP_ST_BAD_REQUEST。
 */
ctp_status_t session_authorize(const session_t *s, uint8_t opcode);

/*
 * Client：在阻塞 socket 上完成 Login Handshake。
 * 回傳 nu_result_t；成功連線時 *status 為伺服器回覆（OK / AUTH_FAIL ...），
 * OK 時 *user_id 為伺服器給的帳號編號（可為 NULL）。
 */
int security_client_login(int fd, uint32_t request_id,
                          const char *user, const char *pass,
                          uint16_t *status, uint32_t *user_id);

/* 依編號產生預設測試帳號（壓測器用）；n 從 1 開始 */
void security_default_credentials(unsigned n,
                                  char user[CTP_MAX_USERNAME + 1],
                                  char pass[CTP_MAX_PASSWORD + 1]);

#endif /* CTP_SECURITY_H */
