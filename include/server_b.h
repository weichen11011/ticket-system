#ifndef SERVER_B_H
#define SERVER_B_H
#include <stdint.h>
#include <sys/types.h>
#include "connbuf.h"
#include "security.h"
#define B_MAX_CONN 256
#define B_MAX_WORKERS 64
#define B_DRAIN_MS 3000u

typedef struct { const char *ip; const char *accounts; const char *orders; uint16_t port; int workers; uint64_t partial_ms, idle_ms, write_ms; } BConfig;
typedef struct { int fd, closing; uint32_t registered_events; uint64_t last_ms, write_since; session_t session; connbuf_t cb; } BConn;
const char *b_timeout(const BConn *c,const BConfig *cfg,uint64_t now);
int b_worker(int listener,const BConfig *cfg,int index);
int b_master(int listener,const BConfig *cfg);
int b_dispatch(BConn *c,const ctp_packet_t *p);
#endif
