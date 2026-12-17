# ticket-system — 高併發搶票系統

以單場活動 50 張票為示範：100 個帳號各自建立 TCP 連線並登入，再同時送出購票請求，
預期 50 筆成功、50 筆售罄、剩 0 張。

- **Server**：Master + Prefork Worker，每個 Worker 用 epoll 管理多條非阻塞連線
- **IPC**：POSIX Shared Memory + Semaphore 存票務狀態，POSIX Message Queue 負責訂單落地
- **協定**：自訂 CTP（16 bytes Header + 最多 4 KiB Body），規格見 [docs/protocol.md](docs/protocol.md)

## 環境

WSL2 Ubuntu（WSL1 不支援 POSIX Message Queue）、gcc、make、python3。

GTK 版 Client 另外需要 GTK 3（`sudo apt install libgtk-3-dev`）。沒有安裝時 `make` 照常成功，只略過 GUI。

## 編譯與測試

```bash
make          # 編譯 build/libnetutil.so、server、client、stress_test；偵測到 GTK 3 時也編 gui
make lib      # 只編譯 libnetutil.so
make gui      # 只編譯 GTK 版 Client；沒有 GTK 3 時報錯並提示安裝
make test     # 執行全部驗收測試
make clean
```

執行檔與 `libnetutil.so` 都放在 `build/`，以 rpath 互相找到，不需要設 `LD_LIBRARY_PATH`。

要用 sanitizer 檢查記憶體錯誤：

```bash
make BUILD=build-asan CFLAGS='-O1 -g -fsanitize=address,undefined' LDLIBS='-fsanitize=address,undefined' test
```

## 執行

先啟動 Server，再另開終端用 Client 連上去。預設埠都是 9000，測試帳號是 `user0001`–`user2000`，密碼對應 `pass0001`–`pass2000`。

```bash
./build/server -p 9000 -w 8 -v          # 8 個 Worker；Ctrl+C 正常關機並清理 IPC
./build/client -p 9000                  # 互動式 CLI，輸入 help 看指令
./build/gui -p 9000                     # GTK 版 Client（需要 make gui）
./build/stress_test -p 9000 -n 100      # 100 條連線同時搶 101 車次全程票
```

Server 的完整參數、唯讀管理指令（`tools/ticket-admin.py`）和 1,000 連線驗收步驟見 [README-B.md](README-B.md)。

整合驗收（自動啟動 Server、跑壓測與 Client 檢查，結束後關閉）：

```bash
python3 tests/test_concurrency.py --server build/server --clients 1000
python3 tests/test_reliability.py --server build/server --clients 1000   # 需要 ulimit -n 4096
```

## 分工

| 成員 | 負責 | 目錄 |
|---|---|---|
| A | 用戶端 CLI、GTK 版 Client、壓測器、延遲與吞吐量、心跳與自動重連 | `client/` |
| B | Master / Worker、epoll 事件迴圈、逾時掃描、重生與關機（說明見 [README-B.md](README-B.md)） | `server/` |
| C | 共享記憶體、Semaphore、票務規則、Message Queue 與 Order Writer | `service/` |
| D | CTP 協定、CRC32、收發緩衝狀態機、Login 與 Session、Socket 封裝、日誌、Makefile | `lib/`、`include/` |

## 用戶端與壓測（A）

| 檔案 | 內容 |
|---|---|
| `client/client.c` | 互動式 CLI |
| `client/gui.c` | GTK 3 桌面版 Client；所有 socket I/O 在網路執行緒上，視窗不會卡住 |
| `client/rail.h` | CLI、GUI、壓測器共用的站名解析與時間、日期、座位格式 |
| `client/stress_test.c` | pthread 壓測器，一條連線一個執行緒 |
| `client/benchmark.c`、`benchmark.h` | 結果分類、p50 / p95 / p99 延遲（單調時鐘）、吞吐量、CSV 匯出 |
| `tests/test_concurrency.py` | 壓測器與 CLI 的驗收測試，`make test` 會執行 |

### CLI

```bash
./build/client [-h host] [-p port] [-u user -w pass] [-t io_ms] [-H heartbeat_ms] [-r max_retry] [-v]
```

站名可以打英文站名或站號 1–7。單號車次南下（台北 → 高雄）、雙號北上。

| 指令 | 說明 |
|---|---|
| `login <user> <password>`、`login <number>` | 登入；`login 1` 等於 `user0001` / `pass0001`。登入後自動送 `TRAINS date=0` 取得乘車日 |
| `trains <from> <to>` | 列出該路段所有班次的發車、到站時間與剩餘座位；隔天到站顯示成 `01:00+1` |
| `query <train> <from> <to>` | 查某班車某路段的剩餘座位 |
| `book <train> <from> <to>` | 訂一席，例如 `book 101 Taipei Taichung`，回傳車廂與座位 |
| `order` | 列出自己所有日期的訂單（路段、座位、狀態） |
| `cancel <order ID>` | 取消訂單 |
| `logout`、`hb`、`reconnect` | 登出、立刻送一次心跳、手動重連 |
| `sleep <seconds>`、`quit` | 等待（心跳照常，測試用）、離開 |

GUI：`./build/gui [-h host] [-p port] [-u user] [-w password]`。選起訖站（⇄ 切換南下、北上）後列出班次，
選一班按「Book selected train」或直接雙擊訂票；「Live update」每秒更新剩餘座位，不會打斷捲動和選取。

### 乘車日

Client 不寫死日期：登入後先送 `TRAINS date=0` 取得 Server 目前販售的乘車日，之後的 QUERY、BOOK 都填這個日期。
Server 用 `-d` 換日期或重啟換日期時，Client 重連後會重新取得；收到 `NOT_FOUND` 也會重新確認。
BOOK 不會自動改到新日期重送，由使用者確認後再訂。

### 可靠性

CLI 與 GUI 用同一套規則：

- 閒置時每 5 秒送一次 HEARTBEAT。
- 斷線後依 1、2、4 秒間隔重連，重新登入後**先查 ORDER**；BOOK 絕不自動重送，避免重複購票。
- 重連期間的請求失敗只會關閉連線，由重連迴圈接手，不會遞迴重連。
- 從管線或一次貼上多行指令時，每一行都會立刻執行。

### 壓測器

```bash
./build/stress_test [-h host] [-p port] [-n N] [-u first_user] [-T train] [-R routes] [-d date]
                   [-m book|query] [-k K] [-o latency.csv] [-v]
```

- 所有連線搶同一班車（`-T`，預設 101）。`-R` 指定路段，預設 `1-7`（全程）；多個路段如 `-R 1-4,4-7` 時，
  第 i 條連線用第 i % 路段數個路段，用來驗證分段販售：50 席可以同時賣給 50 個 1→4 和 50 個 4→7。
- 開始前用 `TRAINS date=0` 取得乘車日（或用 `-d` 指定），結束後在新連線上 QUERY 全程與各路段的剩餘座位做核對。
- 所有執行緒先登入、在同步閘門等待，再同時送出 BOOK。任何一條登入失敗就中止這一輪，閘門不會卡住。
- 每條執行緒 256 KB stack，並自動調高檔案描述元上限，可以開 1,000 條以上的連線。
- `-m query` 只查詢不購票，用來量吞吐量；`-o` 把每個請求的延遲寫成 CSV。

## 票務與 IPC 模組（C）

負責跨 Worker 的票務狀態共享、分段座位管理、交易同步、
庫存一致性及訂單落地，主要實作於 `service/`，
並提供介面供 Server Worker 呼叫。

| **模組** | **內容** | **主要使用者** |
| --- | --- | --- |
| IPC | POSIX Shared Memory、Semaphore 與 Message Queue 的建立、管理及清理 | B、C |
| Ticket | 班次管理、分段座位庫存、自動配位及帳號訂單狀態 | B、C |
| Transaction | TRAINS / QUERY / BOOK / CANCEL / ORDER 交易處理與一致性控制 | B |
| Order Writer | 接收交易通知、讀取 Journal 並將訂單事件寫入檔案 | C |

### IPC 架構

- **POSIX Shared Memory**：讓所有 Worker 共用班次座位庫存、訂單狀態及交易紀錄。
- **POSIX Semaphore**：使用全域鎖保護票務交易的 Critical Section，避免 Race Condition。
- **POSIX Message Queue**：以非阻塞方式傳遞交易通知，由 Order Writer 負責非同步寫入檔案。
- **Shared Memory Journal**：保存交易事件，避免 Message Queue 滿載時遺失交易紀錄。
- **Lock Timeout**：透過 `sem_timedwait()` 限制鎖等待時間為 20 ms，逾時回傳 `BUSY`。

### 班次與座位管理

| **項目** | **規格** |
| --- | --- |
| 車站 | 台北、桃園、新竹、台中、嘉義、台南、高雄 |
| 區段數量 | 6 個 |
| 南下車次 | 101–133（單號） |
| 北上車次 | 102–134（雙號） |
| 班次數量 | 每個方向 17 班，共 34 班 |
| 發車時間 | 06:00–22:00，每小時一班 |
| 區段行車時間 | 30 分鐘 |
| 每班車座位 | 50 席 |
| 座位配置 | 第 1–12 排 A、B、C、D，第 13 排 A、B |
| 預設販售日期 | 20261224 |
| 車廂與等級 | 第 1 車廂、標準車廂 |

時刻表依車次、行車方向及站號動態計算，
跨日到站時間以超過 1440 分鐘表示。

第一階段僅支援單一販售日期，由 Server Master 啟動時設定。

### 分段座位庫存（Segment Bitmask）

每個座位使用一個 `uint8_t` 儲存 6-bit 區段佔用遮罩，
34 班車、每班 50 席，共使用 1700 Bytes 儲存座位遮罩。

| **Bit** | **對應區段** |
| --- | --- |
| Bit 0 | 台北－桃園 |
| Bit 1 | 桃園－新竹 |
| Bit 2 | 新竹－台中 |
| Bit 3 | 台中－嘉義 |
| Bit 4 | 嘉義－台南 |
| Bit 5 | 台南－高雄 |

南下與北上共用相同的區段遮罩計算方式。

- **座位檢查**：`(seat_mask & legs) == 0`
- **訂票佔用**：`seat_mask |= legs`
- **取消釋放**：`seat_mask &= ~legs`

Server 依序分配第一個符合條件的座位，
同一座位可以出售給不同且不重疊的路段。

例如台北至台中與台中至高雄可以共用同一座位，
但台北至台中與新竹至嘉義不可共用同一座位。

### 票務交易與一致性

| **操作** | **說明** |
| --- | --- |
| TRAINS | 查詢指定日期、方向的班次、時刻及路段剩餘座位 |
| QUERY | 查詢指定日期、車次及路段的可訂座位數 |
| BOOK | 檢查日期、車次、路段、帳號訂單狀態及座位庫存，成功後自動配位 |
| CANCEL | 驗證訂單所有權及狀態，取消成功後釋放對應區段 |
| ORDER | 查詢帳號歷史訂單，包含已取消訂單，最多回傳最新 204 筆 |

票務交易透過 Semaphore 保護共享狀態，維持以下規則：

- 每班車的每個區段最多容納 50 位乘客。
- 同一座位不得存在區段重疊的有效訂單。
- 同一座位可以由不同路段的乘客分段使用。
- 同一帳號在同一天、同一班車最多只能持有一筆有效訂單。
- 使用者不得取消其他帳號的訂單。
- 同一筆訂單不得重複取消或重複釋放座位。
- 座位搜尋、訂單建立及區段佔用標記必須在同一個 Critical Section 內完成。
- 取消訂單時只釋放該訂單佔用的區段，不影響其他乘客。
- 不存在的日期或車次回傳 `NOT_FOUND`。
- 不合法的路段或行車方向回傳 `INVALID_ROUTE`。
- 商務車廂及一次購買多張票回傳 `NOT_SUPPORTED`。
- Semaphore 等待逾時回傳 `BUSY`。

### 訂單落地

成功的 BOOK 與 CANCEL 交易會在 Critical Section 內
將交易事件記錄至 Shared Memory Journal，
並透過 POSIX Message Queue 通知 Order Writer。

Order Writer 由獨立行程執行，主動讀取 Journal，
並在 Critical Section 外將交易紀錄寫入 `orders.log`，
降低檔案 I/O 對 Worker 處理請求的影響。

交易紀錄包含：

- 交易類型（BOOK / CANCEL）
- 訂單 ID
- 帳號 ID
- 乘車日期
- 車次
- 起站與迄站
- 車廂、排數及座位

即使 Message Queue 滿載，Order Writer 仍可透過 Journal
取得尚未寫入的交易紀錄。

Shared Memory 負責執行期間的即時票務狀態，
Order Writer 負責記錄訂單事件。

### 驗收項目

- 50 個帳號購買同一班車全程票，全部成功，第 51 人回傳 `SOLD_OUT`。
- 50 人購買台北至台中、50 人購買台中至高雄，100 筆訂單全部成功。
- 分段座位全部售出後，再購買全程票回傳 `SOLD_OUT`。
- 部分重疊的路段不得分配至同一座位。
- 南下與北上車次均可正常訂票，錯誤方向回傳 `INVALID_ROUTE`。
- 座位依序分配，第一張為 1A，第 49、50 張為 13A、13B。
- 同一帳號重複購買同一天、同一班車的車票回傳 `ALREADY_BOOKED`。
- 同一帳號購買不同車次的車票可以成功。
- 取消訂單後正確釋放對應區段，並可重新訂票。
- 重複取消訂單不會造成座位重複釋放。
- 非訂單所有者不得取消訂單。
- 同一帳號重複訂票、取消 205 次後，仍可正常查詢歷史訂單。
- 非販售日期回傳 `NOT_FOUND`。
- 商務車廂及一次購買多張票回傳 `NOT_SUPPORTED`。
- 101 車次 06:00 發車、09:00 到站。
- 133 車次末站到站時間為 1500 分鐘（隔天 01:00）。
- 多個 Process 同時進行分段訂票，任何區段均不得超賣。
- Semaphore 等待逾時時回傳 `BUSY`。
- Message Queue 與 Journal 可配合 Order Writer 完成訂單落地。
- 正常關機時清理相關 IPC 資源。

測試程式：

| **檔案** | **用途** |
| --- | --- |
| `tests/demo.c` | 票務功能、分段座位及多行程競爭測試 |
| `tests/test_race_condition.py` | 自動化測試及交易紀錄完整性驗證 |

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
