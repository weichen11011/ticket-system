#include "server_b.h"
/* 依序檢查寫入停滯、不完整封包與閒置時間，回傳第一個到期原因。 */
const char *b_timeout(const BConn *c, const BConfig *cfg, uint64_t now)
{
    uint64_t partial = connbuf_rx_partial_since(&c->cb.rx);
    if (c->write_since && now - c->write_since >= cfg->write_ms)
        return "write timeout";
    if (partial && now >= partial && now - partial >= cfg->partial_ms)
        return "partial packet timeout";
    if (now - c->last_ms >= cfg->idle_ms)
        return "idle timeout";
    return 0;
}
