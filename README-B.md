# B：Server 與 Process Management（初版）

本目錄是 **B 的 overlay**，不包含 A/C/D 原始碼，也不覆蓋根目錄 Makefile。以 GitHub `weichen11011/ticket-system` main 上讀到的 D 公開標頭、`docs/protocol.md`、Makefile，以及使用者提供的 `ticket-c.zip` 真實 API 為基礎。不要把本資料夾當成獨立完整專案。

## CTP v2 高鐵介面進度

正常啟動仍提供現有單一活動訂票。加上 `-r` 可測試高鐵請求，預設販售日為 20261224，也可用 `-d YYYYMMDD` 指定日期，例如 `build/server -d 20261231 -m /tmp/ticket-rail-admin`。管理工具的 status 會顯示販售日和連線資訊。

高鐵模式先驗證封包格式，再檢查登入、販售日、站號、車次及方向。C 的分段庫存與座位 API 尚未整合，因此通過上述檢查的票務請求暫回 NOT_SUPPORTED。管理工具不會將舊活動庫存當作高鐵餘位。整合 C 後才切換預設服務並驗收分段訂票。

## 1. 檔案
- `include/server_b.h`：B 自己的設定、連線結構及介面。
- `server/server.c`：main、命令列參數、TCP listener。
- `server/process_manager.c`：IPC 生命週期、writer、prefork、signalfd、SIGCHLD、回收/重生、關機。
- `server/worker.c`：每 worker 的 epoll、EPOLLEXCLUSIVE、非阻塞 accept / I/O、連線表及關機 drain。
- `server/timer.c`：半包、閒置、寫入進度逾時。
- `server/dispatch.c`：CTP 請求分派、session 驗證、C API 轉接、狀態碼映射。
- `tests/test_reliability.py`：B 黑箱整合測試，使用 D 的 `tests/test_protocol.py`。

## 2. 在 WSL2 Ubuntu 整合
先將本 ZIP 與 C ZIP 放到 Ubuntu 可讀取的目錄，例如家目錄。下列假設 GitHub repo 尚未 clone，並在家目錄操作；若已 clone，直接進入現有 repo、確認 git status 乾淨與分支即可。

```bash
sudo apt update
sudo apt install -y build-essential git unzip python3
cd ~
git clone https://github.com/weichen11011/ticket-system.git
cd ticket-system
git switch -c feature/server-b
unzip ~/ticket-B.zip -d ~/ticket-B-overlay
cp -r ~/ticket-B-overlay/ticket-B/server .
cp ~/ticket-B-overlay/ticket-B/include/server_b.h include/
cp ~/ticket-B-overlay/ticket-B/tests/test_reliability.py tests/
cp ~/ticket-B-overlay/ticket-B/README-B.md .
```

如果 repo **還沒有** C 的 `service/*.c` 及 `include/ipc.h`, `include/ticket.h`，使用已提供的 C ZIP 做本地整合：

```bash
unzip ~/ticket-c.zip -d ~/ticket-c-overlay
cp -r ~/ticket-c-overlay/ticket-c/service .
cp ~/ticket-c-overlay/ticket-c/include/{ipc,ticket}.h include/
make build/server
ldd build/server
./build/server -p 9000 -w 8 -v
```

若 C 已合併到 repo，請優先使用合併版本，勿覆蓋。B 的 PR 只應包含 B 新增的檔案。根目錄 Makefile 已能自動納入 `server/*.c` 和 `service/*.c`。預設監聽 127.0.0.1，若要跨電腦展示，在受控網路用 `-b 0.0.0.0`（CTP 是明文，僅測試帳密）。

參數：`-p` port，`-w` worker 數（預設 8），`-t` 半包逾時 ms（3000），`-i` 閒置逾時 ms（15000），`-s` 寫入逾時 ms（5000），`-b` bind IP，`-a` 自訂帳號檔，`-o` 訂單 log 路徑，`-v` debug。

## 本機唯讀管理指令

在 WSL2 的 repo 根目錄編譯並啟動：

```bash
make build/server
./build/server -p 9000 -m ~/.ticket-admin-9000
```

在另一個終端使用同一個目錄：

```bash
python3 tools/ticket-admin.py --directory ~/.ticket-admin-9000 status
python3 tools/ticket-admin.py --directory ~/.ticket-admin-9000 clients
python3 tools/ticket-admin.py --directory ~/.ticket-admin-9000 orders
```

`-m` 指定一個尚不存在的本機目錄，建議放在 WSL2 的 Linux 家目錄。Server 以執行帳號專用權限建立目錄，每秒更新快照，正常關機時清理。不同 server 實例請用不同目錄。若 server 被強制終止，舊快照會過期，重新啟動時可指定新目錄。

- `status` 顯示目前庫存、有效訂單，以及各 worker 的連線數和已登入連線數。
- `clients` 顯示 worker、帳號 ID、帳號名、登入狀態與閒置秒數。每列代表一條 TCP 連線。
- `orders` 顯示此 server 本次執行中最新建立的 20 筆訂單，包含有效與已取消訂單。

庫存和訂單來自同一份票務快照；worker 各自更新連線快照，時間可能略有差異。

## 3. 正式驗收：1,000 條同時在線連線（尚未執行的整合測試）
在 repo 根目錄另開終端；勿與正在運作的 server 使用相同 port 或 log。測試自行啟動 server 與臨時 log。

```bash
make build/server
ulimit -n 4096
python3 tests/test_reliability.py              # 正式預設 1,000 條
python3 tests/test_reliability.py --clients 100 # 基礎除錯，可選
```

正式目標：8 個 Worker × 每個最多 256 條連線（設定容量 2,048，不代表實測容量），1,000 個帳號同時在線，50 成功、950 售罄、剩餘 0 張。測試流程：保持 1,000 條已登入連線（預設），從日誌核對 8 個 Worker 的 PID 與 active 數、加總必須等於 1,000，逐一送出 BOOK 再收回應，檢查成功/售罄、最終庫存、半包逾時、健康連線、閒置 worker SIGKILL 重生、SIGINT 清 IPC、再次啟動。這個 Python 測試不使用 A 的 pthread 閘門，因此不能取代課程要求的正式併發壓測。千條連線測試將 idle timeout 調到 60 秒以便建立全部連線。A 的正式測試應依協定每 5 秒發 HEARTBEAT。

手動檢查：
```bash
ps -o pid,ppid,stat,cmd -C server
ls /dev/shm
ls /dev/mqueue
# 依 log 確認 worker PID，不能誤殺 master / writer
kill -9 <WORKER_PID>
```
每秒 `active=N` 日誌含 worker PID。Ctrl+C 後應只確認本次 master PID 對應的 IPC 名稱已消失，不能要求整個系統的 IPC 資料夾為空。

## 4. 整合差異與未定案事項（請先與 C、D 對齊）
1. C `ticket_book/cancel` 沒有回傳同一交易鎖內的 remaining。初版交易成功後呼叫 `ticket_query` 取稍後快照；若額外查詢 timeout，回 OK + 訂單 ID + `UINT32_MAX` 表示未知庫存，而不將已成交訂單誤報為失敗。這個 sentinel **尚未被 D 協定定義**，需與 C/D 確認或擴充 C 的交易輸出；正式交付前必須修正。`ORDER` 只支援 C 目前的有效訂單，未購票回 OK,count=0，不回歷史取消紀錄。
2. D 的協定規格要求 HEARTBEAT/LOGOUT body 為空，但 D 原有 `test_protocol.py` 的最大 Body 測試預期 HEARTBEAT 帶 4096 bytes 也回 OK。B 初版按文件嚴格驗證，該案例預期會失敗，需 D 決定修改測試或規格，其他測試也需實測。
3. 每 worker 256 連線。滿載暫時從 epoll 移除 listener，讓其他 worker 接收；有空位才重新註冊。這是為避免拒絕本可由其他 worker 服務的連線而採用的策略，與文件逐條回 BUSY 不同；若所有 worker 都滿，新連線可能在 backlog 等待。正式過載 BUSY 策略仍須定案。
4. Worker 正常重生前 Master 用 C shared semaphore 的 100ms 探測確認可取得鎖，成功取得才釋放。若疑似鎖持有者死亡，受控停止、不盲目 sem_post、不自動復原訂單，需重新啟動。探測只是保守判斷，競爭下可能誤判；非 robust semaphore 無法可靠追蹤 owner。Order Writer 由 C 建立；繼承 blocked termination signal，正常由 queue sentinel 停止，失敗時才 SIGKILL 並回收。Master 不用 waitpid(-1)，避免偷回收 C 的 writer。
5. C 的 MQ 非阻塞，容量 10，可能丟事件。實際執行 C 原版 make test：50 成功/50 售罄；同帳號 1 成功/9 重複；有效訂單 50、剩餘 0；MQ BOOK 11/51、CANCEL 1/1。B 不改寫 C。
6. 本次透過 GitHub connector 讀到 D 的正式 API、根 Makefile 與 protocol 文件，但 sandbox 無法解析 github.com，無法 clone 原始 lib 進本地執行。B C 程式使用依讀到的 D API 整理的暫時標頭與真正 C 標頭執行 `gcc -fsyntax-only -Wall -Wextra -Wshadow -Werror` 通過；Python `py_compile` 通過。這不是實際 link 或 TCP 驗收。暫時標頭沒有包含在交付 ZIP。100/1000 TCP、EPOLLOUT 壓力、signal/timeout、IPC 整合皆需在 WSL 真正執行驗收。
