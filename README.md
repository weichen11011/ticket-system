# ticket-system — 高併發高鐵訂票系統

以 C 語言在 Linux 上實作的多行程訂票伺服器，模擬台北到高雄的高鐵訂票：7 個車站、南北各 17 班共 34 班車、
每班 50 席，同一個座位可以分段賣給不重疊的路段。上千個帳號同時連線搶同一班車時，不會超賣也不會重複配位。

- **Server**：Master + Prefork Worker，每個 Worker 用 epoll 管理最多 256 條非阻塞連線，最多 64 個 Worker
- **IPC**：POSIX Shared Memory + Semaphore 存放座位與訂單，POSIX Message Queue 通知 Order Writer 寫入訂單日誌
- **協定**：自訂 CTP v2（16 bytes Header + 最多 4 KiB Body、CRC32），規格見 [docs/protocol.md](docs/protocol.md)
- **用戶端**：互動式 CLI、GTK 3 桌面版、pthread 壓測器，都支援心跳與斷線自動重連

實測結果：1,000 條連線同時搶 50 席，剛好 50 筆成功、950 筆售罄；單一 Server 最多可同時維持 **16,384 條**已登入連線
（見[測試結果與效能](#測試結果與效能)）。

## 系統架構

```
┌──────────────────────────┐                  ┌────────────────────────────────────┐
│ Client（A）              │   CTP v2 / TCP   │ Server（B）                        │
│ CLI / GUI / stress_test  │ ───────────────► │ Master：signalfd、fork、重生       │
└──────────────────────────┘                  │ Worker × N：epoll，各 256 條連線   │
                                              │ libnetutil（D）：組包、CRC、登入   │
                                              └──────────────────┬─────────────────┘
                                                                 │ ticket_*()
                                              ┌──────────────────▼─────────────────┐
                                              │ Shared Memory（C）                 │
                                              │ 座位遮罩、訂單表、Journal          │
                                              │ Semaphore：等 20 ms → BUSY         │
                                              └──────────────────┬─────────────────┘
                                                                 │ Message Queue
                                              ┌──────────────────▼─────────────────┐
                                              │ Order Writer（C）→ orders.log      │
                                              └────────────────────────────────────┘
```

1. Master 在 fork 前建好 listen socket（127.0.0.1:9000）和共享記憶體，再啟動 Order Writer 與 N 個 Worker。
2. 每個 Worker 用 epoll 接收連線（`EPOLLEXCLUSIVE`，新連線只叫醒一個 Worker），以 D 的 connbuf 從位元組流切出完整封包。
3. dispatch 依序檢查 Body 格式（`BAD_REQUEST`）、登入狀態（`AUTH_REQUIRED`），再呼叫 C 的票務函式。
4. 票務函式在 Semaphore 保護下完成「找座位、建訂單、標記區段」，放鎖後通知 Message Queue。
5. Order Writer 從共享記憶體的 Journal 依序把 BOOK / CANCEL 寫入 `orders.log`，檔案 I/O 不會拖慢 Worker。

## 環境

WSL2 Ubuntu（WSL1 不支援 POSIX Message Queue）、gcc、make、python3。

GTK 版 Client 另外需要 GTK 3（`sudo apt install libgtk-3-dev`）。沒有安裝時 `make` 照常成功，只略過 GUI。

## 編譯與測試

```bash
make          # 編譯 build/libnetutil.so、server、client、stress_test；偵測到 GTK 3 時也編 gui
make lib      # 只編譯 libnetutil.so
make gui      # 只編譯 GTK 版 Client；沒有 GTK 3 時報錯並提示安裝
make test     # 執行全部驗收測試（見下表）
make clean
```

執行檔與 `libnetutil.so` 都放在 `build/`，以 rpath 互相找到，不需要設 `LD_LIBRARY_PATH`。

`make test` 依序執行：

| 測試 | 內容 |
|---|---|
| `build/test_protocol` | C 單元測試：編解碼、CRC、半包、連續封包、送出緩衝、登入（219 項） |
| `tests/test_protocol.py` | Python 獨立實作的協定黑箱測試，打 `mock_server`（27 項） |
| `tests/test_race_condition.py` | 執行 `build/demo`：C 的票務規則、分段座位、訂單位置重複利用、多行程競爭與訂單日誌 |
| `tests/test_concurrency.py` | 壓測器與 CLI 驗收：搶票、分段販售、斷線重連、乘車日（32 項） |
| `tests/test_reliability.py` | 真 Server 驗收：1,000 條登入連線、半包逾時、Worker 重生、正常關機與 IPC 清理 |

要用 sanitizer 檢查記憶體錯誤，先完整編一份 ASan / UBSan 版，再把它的 Server 交給整合測試：

```bash
make BUILD=build-asan CFLAGS='-O1 -g -fsanitize=address,undefined' LDLIBS='-fsanitize=address,undefined'
make BUILD=build-asan CFLAGS='-O1 -g -fsanitize=address,undefined' LDLIBS='-fsanitize=address,undefined' test
python3 tests/test_concurrency.py --server build-asan/server --clients 100
python3 tests/test_reliability.py --server build-asan/server --clients 100
```

第二行的 `test` 只會用 ASan 版跑 C 單元測試、`mock_server` 和 `demo`；Python 整合測試預設用 `build/server`，
所以要用 `--server` 指定 ASan 版 Server 才會檢查到它。

## 執行

先啟動 Server，再另開終端用 Client 連上去。預設埠都是 9000，測試帳號是 `user0001`–`user2000`，密碼對應 `pass0001`–`pass2000`。

```bash
./build/server -p 9000 -w 8 -v          # 8 個 Worker；Ctrl+C 正常關機並清理 IPC
./build/client -p 9000                  # 互動式 CLI，輸入 help 看指令
./build/gui -p 9000                     # GTK 版 Client（需要 make gui）
./build/stress_test -p 9000 -n 100      # 100 條連線同時搶 101 車次全程票
```

展示時可以用 `./demo.sh start` 一次啟動 Server 與 GUI，關掉 GUI 視窗時 Server 會正常關機並清理 IPC；
`./demo.sh stop` 從另一個終端關閉兩者。訂單日誌寫到 `build/demo-orders.log`。

整合驗收（自動啟動 Server、跑壓測與 Client 檢查，結束後關閉）：

```bash
python3 tests/test_concurrency.py --server build/server --clients 1000
python3 tests/test_reliability.py --server build/server --clients 1000   # 需要 ulimit -n 4096
```

## 測試結果與效能

以下數字在 WSL2 Ubuntu（16 核、16 GB）上測得，Client 與 Server 在同一台機器，走 loopback。

| 項目 | 結果 |
|---|---|
| `make test`、ASan / UBSan 版整合測試 | 全部通過，沒有記憶體錯誤或洩漏 |
| 協定測試直連真 Server | 26 / 26 |
| 1,000 條連線同時 BOOK 同一班車全程票 | 50 OK、950 SOLD_OUT、剩 0 席；p50 0.07 ms、p99 0.66 ms |
| 2,000 條連線（帳號上限）同時 BOOK | 50 OK、1,950 SOLD_OUT；p50 0.07 ms、p99 0.42 ms，約 3.2 萬次回應 / 秒 |
| 2,000 條連線各送 10 次 QUERY | 20,000 次全部成功，約 23 萬次回應 / 秒，p99 2.1 ms |
| 同一帳號 BOOK + CANCEL 20,000 次 | 全部成功，`orders.log` 40,000 行一筆不漏 |

### 最高連線數

每個 Worker 最多 256 條連線（`B_MAX_CONN`），Worker 最多 64 個（`B_MAX_WORKERS`），所以單一 Server 最多
**64 × 256 = 16,384 條**連線；預設 `-w 8` 是 2,048 條。另外寫測試程式讓每條連線都 LOGIN、每 4 秒送一次 HEARTBEAT 實測：

| Worker 數 | 開啟連線 | 成功登入並維持 12 秒 | Server 記憶體 |
|---|---|---|---|
| 8 | 2,048 | 2,048 | 33 MB |
| 8 | 2,100 | 2,048（多的 52 條在 backlog 等待） | 32 MB |
| 64 | 16,384 | 16,384 | 243 MB |
| 64 | 16,500 | 16,384（多的 116 條在 backlog 等待） | 242 MB |

- 16,384 條連線同時搶同一班車：0.15 秒內全部回應，50 OK，沒有超賣。
- 超過上限的連線不會被拒絕，也不回 BUSY，而是留在 listen backlog（2,048）裡等待，有空位才被接受；已連上的連線不受影響。
- 測試帳號只有 2,000 個，但同一帳號可以在多條連線同時登入，所以 16,384 條都能登入。`stress_test` 一條連線用一個帳號，最多測到 2,000 條。

## 分工

| 成員 | 負責 | 目錄 |
|---|---|---|
| A | 用戶端 CLI、GTK 版 Client、壓測器、延遲與吞吐量、心跳與自動重連 | `client/` |
| B | Master / Worker、epoll 事件迴圈、逾時掃描、重生與關機、管理快照 | `server/`、`tools/` |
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

### GUI

```bash
./build/gui [-h host] [-p port] [-u user] [-w password]
```

帳號預填 `user0001` / `pass0001`，按 Log in 登入。選起訖站（⇄ 切換南下、北上）後列出班次的發車、到站與剩餘座位，
選一班按「Book selected train」或直接雙擊訂票，訂到的車廂與座位顯示在「Your ticket」，「My orders」可以取消訂單。
「Live update」每秒更新剩餘座位，不會打斷捲動和選取。

### 乘車日

Client 不寫死日期：登入後先送 `TRAINS date=0` 取得 Server 目前販售的乘車日，之後的 QUERY、BOOK 都填這個日期。
Server 用 `-d` 換日期或重啟換日期時，Client 重連後會重新取得；收到 `NOT_FOUND` 也會重新確認。
BOOK 不會自動改到新日期重送，由使用者確認後再訂。

### 可靠性

CLI 與 GUI 用同一套規則：

- 閒置時每 5 秒送一次 HEARTBEAT（Server 閒置 15 秒會關閉連線）。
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

## Server 與程序管理（B）

| 檔案 | 內容 |
|---|---|
| `server/server.c` | 命令列參數、建立 listen socket |
| `server/process_manager.c` | Master：初始化 IPC、啟動 Order Writer 與 Worker、signalfd、重生與關機 |
| `server/worker.c` | Worker：epoll 事件迴圈、接收連線、非阻塞收發、關機時送完回應再關閉 |
| `server/timer.c` | 半包、閒置、寫入卡住三種逾時 |
| `server/dispatch.c` | 解析請求、檢查登入、呼叫 C 的票務函式、轉換狀態碼並編碼回應 |
| `server/admin.c`、`tools/ticket-admin.py` | 每秒發布唯讀快照；在另一個終端查看庫存、連線與訂單 |
| `tests/test_reliability.py` | 真 Server 的可靠性驗收，`make test` 會執行 |

```bash
./build/server [-p port] [-w workers] [-t partial_ms] [-i idle_ms] [-s write_ms] [-b ip]
               [-a accounts] [-o orders.log] [-m admin_dir] [-d YYYYMMDD] [-v]
```

| 參數 | 預設 | 說明 |
|---|---|---|
| `-p` | 9000 | 監聽埠 |
| `-w` | 8 | Worker 數，1–64；每個 Worker 最多 256 條連線 |
| `-t` / `-i` / `-s` | 3000 / 15000 / 5000 | 半包、閒置、寫入卡住的逾時（毫秒） |
| `-b` | 127.0.0.1 | 監聽位址；CTP 是明文，跨電腦展示只在受控網路用 `0.0.0.0` |
| `-d` | 20261224 | 販售日 |
| `-o` | `orders.log` | 訂單日誌 |
| `-m` | 不啟用 | 管理快照目錄（必須尚不存在），用 `tools/ticket-admin.py` 讀取 |

- **連線分配**：listen socket 以 `EPOLLEXCLUSIVE` 註冊，每次最多 accept 16 條。Worker 滿 256 條時把 listen socket
  移出自己的 epoll，讓其他 Worker 接；有空位再加回來。
- **逾時**：`epoll_wait` 每 250 ms 醒來，每秒掃一次三種逾時，並在日誌印出 `active=N`。
- **重生**：Worker 結束時，Master 先以 100 ms 探測共享鎖，確定鎖沒有卡在死掉的 Worker 手上，才重新 fork。
- **關機**：收到 SIGINT 或 SIGTERM 後，Worker 送完手上的回應再關閉連線，Master 停止 Order Writer 並刪除共享記憶體與 Message Queue。

管理快照的用法與各欄位說明見 [README-B.md](README-B.md)。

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

目前僅支援單一販售日期，由 Server Master 啟動時設定（`-d`）。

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

### 訂單表與 Journal 容量

| **項目** | **容量** | **說明** |
| --- | --- | --- |
| 訂單表 | 16,384 格（`ORDER_SLOTS`） | 用完一輪後重複利用已取消訂單的位置，最舊的紀錄先被覆蓋 |
| Journal | 32,768 筆事件（`EVENT_RING`） | 環狀緩衝區，Order Writer 寫入後才可覆蓋 |

每張有效訂單至少獨占一個「座位 × 區段」，所以同時有效的訂單最多 34 × 50 × 6 = 10,200 筆。
訂單表大於這個數字（以 `_Static_assert` 檢查），因此一定找得到已取消的位置可以重複利用，
有效訂單永遠不會被覆蓋，訂票與取消的次數沒有上限。

- 訂單 ID 由獨立的序號遞增產生，不等於陣列位置；位置重複利用前，第 N 筆訂單就在第 N - 1 格，CANCEL 直接定位。
- ORDER 與管理快照依訂單 ID 由新到舊挑選（`orders_newest()`），不受位置重複利用影響。
- Order Writer 落後一整圈 Journal 時，BOOK 與 CANCEL 回傳 `BUSY`，不會覆蓋尚未寫入檔案的事件。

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
- 訂票、取消次數超過訂單表大小後仍可訂票，有效訂單不被覆蓋，ORDER 由新到舊。
- Journal 滿載時 BOOK 與 CANCEL 回傳 `BUSY`，且不改變任何狀態。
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
| `tests/demo.c` | 票務功能、分段座位、訂單位置重複利用及多行程競爭測試 |
| `tests/test_race_condition.py` | 自動化測試及交易紀錄完整性驗證 |

## libnetutil 模組（D）

| 標頭 | 內容 | 主要使用者 |
|---|---|---|
| `protocol.h` | Header 與 Body 編解碼、CRC32、OpCode 與狀態碼 | 全部 |
| `connbuf.h` | 非阻塞收包狀態機（半包、連續封包）、送出緩衝、半包計時 | B |
| `security.h` | 帳密驗證、`session_t`、授權檢查、Client 登入流程 | A、B |
| `netutil.h` | listen / connect（含逾時）、完整收發、`ctp_call()`、單調時鐘 | A、B |
| `logger.h` | 一行一筆、含角色、PID、Request ID 的日誌 | 全部 |

協定規格（封包格式、各 OpCode 的 Body、狀態碼與錯誤檢查順序）見 [docs/protocol.md](docs/protocol.md)；
`docs/ctp.lua` 是 Wireshark 解析器，用法見規格最後一節。

`tests/mock_server.c` 是單行程的 epoll 參考伺服器，依同一份規格實作，示範 connbuf 在事件迴圈中的接法，
也讓 `make test` 不必啟動正式 Server 就能驗證協定。`tests/test_protocol.py` 是另外用 Python 獨立實作的 CTP，
可以打 mock，也可以打正式 Server：

```bash
./build/mock_server -p 9000 -v                # 另開終端
python3 tests/test_protocol.py --port 9000    # 改成正式 Server 的埠也可以
```

## Git 流程

各自在分支開發，`main` 只能透過 PR 合併，且需要 1 位組員 approve。
