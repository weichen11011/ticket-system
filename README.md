# C — IPC & Ticket Service
Ubuntu/WSL: sudo apt install build-essential python3; make test
Standalone test uses fork, not TCP. Master calls ipc_init(), writer_start("orders.log") before forking workers. Workers call ticket_* with authenticated numeric account IDs, event ID 1, and valid output pointers. Master must stop/reap all workers before writer_stop() and ipc_cleanup(). Do not reap writer via generic SIGCHLD handler before writer_stop; coordinate with B. Writer must not inherit blocked termination signals if external termination is needed. If writer_stop fails, master must terminate/reap writer before cleanup. On suspected lock-owner death stop/reap workers and recreate IPC; never blindly sem_post. No automatic recovery implemented here.
D must map internal TicketStatus to wire status codes. Fixed 4096 lifetime order slots, 50 tickets. No slot reuse. 20ms semaphore timeout may return BUSY under load. MQ nonblocking capacity 10 (Linux default); log can lose events and event order may differ from transaction order. BOOK and CANCEL are separate log records; no crash durability. Log is truncated on each run. For full log acceptance coordinate queue capacity (Linux /proc/sys/fs/mqueue/msg_max) and workload; increasing capacity alone does not guarantee durability. IPC names contain master PID; inspect /dev/shm and /dev/mqueue for this run's names only. Requires Linux POSIX MQ support. Test validates shared state, reports log completeness separately. No actual TCP or 1000-client test included.
# ticket-system — 高併發搶票系統

以單場活動 50 張票為示範：100 個帳號各自建立 TCP 連線並登入，再同時送出購票請求，
預期 50 筆成功、50 筆售罄、剩 0 張。

- **Server**：Master + Prefork Worker，每個 Worker 用 epoll 管理多條非阻塞連線
- **IPC**：POSIX Shared Memory + Semaphore 存票務狀態，POSIX Message Queue 負責訂單落地
- **協定**：自訂 CTP（16 bytes Header + 最多 4 KiB Body），規格見 [docs/protocol.md](docs/protocol.md)

## 環境

WSL2 Ubuntu（WSL1 不支援 POSIX Message Queue）、gcc、make、python3。

## 編譯與測試

```bash
make          # 編譯 build/libnetutil.so，以及已有原始碼的 server / client
make lib      # 只編譯 libnetutil.so
make test     # 執行全部驗收測試
make clean
```

執行檔與 `libnetutil.so` 都放在 `build/`，以 rpath 互相找到，不需要設 `LD_LIBRARY_PATH`。

要用 sanitizer 檢查記憶體錯誤：

```bash
make BUILD=build-asan CFLAGS='-O1 -g -fsanitize=address,undefined' LDLIBS='-fsanitize=address,undefined' test
```

## 分工

| 成員 | 負責 | 目錄 |
|---|---|---|
| A | 用戶端 CLI、壓測器、延遲與吞吐量、心跳與自動重連 | `client/` |
| B | Master / Worker、epoll 事件迴圈、逾時掃描、重生與關機 | `server/` |
| C | 共享記憶體、Semaphore、票務規則、Message Queue 與 Order Writer | `service/` |
| D | CTP 協定、CRC32、收發緩衝狀態機、Login 與 Session、Socket 封裝、日誌、Makefile | `lib/`、`include/` |

## libnetutil 模組（D）

| 標頭 | 內容 | 主要使用者 |
|---|---|---|
| `protocol.h` | Header 與 Body 編解碼、CRC32、OpCode 與狀態碼 | 全部 |
| `connbuf.h` | 非阻塞收包狀態機（半包、連續封包）、送出緩衝、半包計時 | B |
| `security.h` | 帳密驗證、`session_t`、授權檢查、Client 登入流程 | A、B |
| `netutil.h` | listen / connect（含逾時）、完整收發、`ctp_call()`、單調時鐘 | A、B |
| `logger.h` | 一行一筆、含角色、PID、Request ID 的日誌 | 全部 |

`tests/mock_server.c` 是單行程的 epoll 參考伺服器，示範 connbuf 在事件迴圈中的接法，
在 B、C 完成前也讓協定測試能跑在真實 TCP 上：

```bash
./build/mock_server -p 9000 -v                # 另開終端
python3 tests/test_protocol.py --port 9000    # 也可以打正式 Server
```

## Git 流程

各自在分支開發，`main` 只能透過 PR 合併，且需要 1 位組員 approve。
