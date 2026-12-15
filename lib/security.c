/*
 * security.c — Login Handshake、Session 驗證
 */
#include "security.h"
#include "logger.h"
#include "netutil.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char user[CTP_MAX_USERNAME + 1];
    char pass[CTP_MAX_PASSWORD + 1];
} account_t;

static account_t *g_accounts;     /* NULL = 使用預設帳號規則 */
static size_t     g_account_count;

void session_init(session_t *s)
{
    memset(s, 0, sizeof(*s));
}

void session_logout(session_t *s)
{
    session_init(s);
}

/* 與長度無關的比較，避免以回應時間猜密碼 */
static int ct_equal(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    size_t n = la > lb ? la : lb;
    unsigned char diff = (unsigned char)(la != lb);
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = i < la ? (unsigned char)a[i] : 0;
        unsigned char cb = i < lb ? (unsigned char)b[i] : 0;
        diff |= ca ^ cb;
    }
    return diff == 0;
}

void security_default_credentials(unsigned n,
                                  char user[CTP_MAX_USERNAME + 1],
                                  char pass[CTP_MAX_PASSWORD + 1])
{
    snprintf(user, CTP_MAX_USERNAME + 1, "user%04u", n);
    snprintf(pass, CTP_MAX_PASSWORD + 1, "pass%04u", n);
}

int security_load_accounts(const char *path)
{
    free(g_accounts);
    g_accounts = NULL;
    g_account_count = 0;
    if (path == NULL)
        return 0;

    FILE *fp = fopen(path, "r");
    if (!fp)
        return -1;
    account_t *list = calloc(SEC_MAX_ACCOUNTS, sizeof(*list));
    if (!list) {
        fclose(fp);
        return -1;
    }

    char line[256];
    size_t n = 0;
    while (n < SEC_MAX_ACCOUNTS && fgets(line, sizeof(line), fp)) {
        char u[128], p[128];
        if (line[0] == '#' || sscanf(line, "%127s %127s", u, p) != 2)
            continue;
        if (strlen(u) > CTP_MAX_USERNAME || strlen(p) > CTP_MAX_PASSWORD)
            continue;
        strcpy(list[n].user, u);
        strcpy(list[n].pass, p);
        n++;
    }
    fclose(fp);
    g_accounts = list;
    g_account_count = n;
    return (int)n;
}

ctp_status_t security_check_credentials(const char *user, const char *pass,
                                        uint32_t *user_id)
{
    if (g_accounts) {
        for (size_t i = 0; i < g_account_count; i++) {
            if (strcmp(g_accounts[i].user, user) == 0) {
                if (!ct_equal(g_accounts[i].pass, pass))
                    return CTP_ST_AUTH_FAIL;
                *user_id = (uint32_t)(i + 1);
                return CTP_ST_OK;
            }
        }
        return CTP_ST_AUTH_FAIL;
    }

    /* 預設規則：user%04u / pass%04u，1 <= n <= SEC_DEFAULT_ACCOUNTS */
    if (strncmp(user, "user", 4) != 0)
        return CTP_ST_AUTH_FAIL;
    char *end;
    unsigned long n = strtoul(user + 4, &end, 10);
    if (*end != '\0' || n == 0 || n > SEC_DEFAULT_ACCOUNTS)
        return CTP_ST_AUTH_FAIL;

    char eu[CTP_MAX_USERNAME + 1], ep[CTP_MAX_PASSWORD + 1];
    security_default_credentials((unsigned)n, eu, ep);
    if (strcmp(eu, user) != 0)   /* 擋掉 "user01" 這類非標準寫法 */
        return CTP_ST_AUTH_FAIL;
    if (!ct_equal(ep, pass))
        return CTP_ST_AUTH_FAIL;
    *user_id = (uint32_t)n;
    return CTP_ST_OK;
}

ctp_status_t session_login(session_t *s, const uint8_t *body, size_t len)
{
    char user[CTP_MAX_USERNAME + 1], pass[CTP_MAX_PASSWORD + 1];

    if (s->authenticated)
        return CTP_ST_BAD_REQUEST;
    if (ctp_decode_login(body, len, user, pass) < 0)
        return CTP_ST_BAD_REQUEST;

    uint32_t uid = 0;
    ctp_status_t st = security_check_credentials(user, pass, &uid);
    memset(pass, 0, sizeof(pass));
    if (st != CTP_ST_OK)
        return st;

    s->authenticated = 1;
    s->user_id = uid;
    memcpy(s->username, user, sizeof(s->username));
    s->login_ms = nu_now_ms();
    return CTP_ST_OK;
}

ctp_status_t session_authorize(const session_t *s, uint8_t opcode)
{
    switch (opcode) {
    case CTP_OP_LOGIN:
    case CTP_OP_HEARTBEAT:
        return CTP_ST_OK;
    case CTP_OP_LOGOUT:
    case CTP_OP_QUERY:
    case CTP_OP_BOOK:
    case CTP_OP_CANCEL:
    case CTP_OP_ORDER:
    case CTP_OP_TRAINS:
        return s->authenticated ? CTP_ST_OK : CTP_ST_AUTH_REQUIRED;
    default:
        return CTP_ST_BAD_REQUEST;
    }
}

int security_client_login(int fd, uint32_t request_id,
                          const char *user, const char *pass,
                          uint16_t *status, uint32_t *user_id)
{
    uint8_t body[2 + CTP_MAX_USERNAME + CTP_MAX_PASSWORD];
    int blen = ctp_encode_login(body, sizeof(body), user, pass);
    if (blen < 0) {
        if (status)
            *status = CTP_ST_BAD_REQUEST;
        return NU_PROTO;
    }

    uint16_t st = CTP_ST_INTERNAL;
    uint8_t out[4];
    size_t out_len = 0;
    int rc = ctp_call(fd, CTP_OP_LOGIN, request_id, body, (size_t)blen,
                      &st, out, sizeof(out), &out_len);
    memset(body, 0, sizeof(body));
    if (rc != NU_OK)
        return rc;
    if (status)
        *status = st;
    if (st == CTP_ST_OK && user_id && out_len >= 4)
        *user_id = ctp_get_u32(out);
    log_debug(request_id, "login user=%s -> %s", user, ctp_status_name(st));
    return NU_OK;
}
