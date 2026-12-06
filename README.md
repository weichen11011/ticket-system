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

## 票務與 IPC 模組（C）

負責跨 Worker 的票務狀態共享、交易同步、庫存一致性及訂單落地，
主要實作於 `service/`，並提供介面供 Server Worker 呼叫。

| 模組 | 內容 | 主要使用者 |
|---|---|---|
| IPC | POSIX Shared Memory、Semaphore 與 Message Queue 的建立、管理及清理 | B、C |
| Ticket | 票券庫存、帳號訂單狀態及票務規則 | B、C |
| Transaction | QUERY / BOOK / CANCEL / ORDER 交易處理與一致性控制 | B |
| Order Writer | 接收 Message Queue 中的訂單事件並寫入檔案 | C |

### IPC 架構

- **POSIX Shared Memory**：讓所有 Worker 共用票券庫存與訂單狀態。
- **POSIX Semaphore**：保護票務交易的 Critical Section，避免 Race Condition。
- **POSIX Message Queue**：傳遞訂單事件，由 Order Writer 負責非同步寫入檔案。
- **Lock Timeout**：透過 `sem_timedwait()` 限制鎖等待時間，逾時回傳 `BUSY`。

### 票務交易與一致性

| 操作 | 說明 |
|---|---|
| QUERY | 查詢目前剩餘票數 |
| BOOK | 檢查庫存與帳號訂單狀態，成功後扣除庫存 |
| CANCEL | 驗證訂單所有權，取消成功後回補庫存 |
| ORDER | 查詢帳號目前的訂單狀態 |

票務交易透過 Semaphore 保護共享狀態，維持以下規則：

- 剩餘票數不得小於 0。
- 同一帳號最多只能持有一筆有效訂單。
- 最後一張票只能由一個購票請求成功取得。
- 使用者不得取消其他帳號的訂單。
- 同一筆訂單不得重複取消或重複回補庫存。
- 庫存檢查、訂單狀態更新及庫存扣除必須在同一個 Critical Section 內完成。

### 訂單落地

透過 POSIX Message Queue 將訂單事件交給 Order Writer，
將票務交易與檔案 I/O 分離，降低檔案寫入對 Worker 處理請求的影響。

Shared Memory 負責執行期間的即時票務狀態，
Order Writer 負責記錄訂單事件。

### 驗收項目

- 100 個帳號同時購買 50 張票：預期 50 筆成功、50 筆售罄、剩餘 0 張。
- 多個 Worker 同時操作共享庫存，不發生超賣。
- 同一帳號重複購票，最多只有一筆有效訂單。
- 多個帳號競爭最後一張票，只有一筆購票成功。
- 取消訂單後正確回補庫存。
- 重複取消訂單不會造成庫存重複增加。
- 非訂單所有者不得取消訂單。
- Semaphore 等待逾時時回傳 `BUSY`。
- Message Queue 可傳遞訂單事件並由 Order Writer 寫入檔案。
- 正常關機時清理相關 IPC 資源。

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
