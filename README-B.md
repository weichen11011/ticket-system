# B-server 使用與驗收

## 啟動與管理

在 Linux 或 WSL 的專案根目錄執行：

```bash
make build/server
./build/server -p 9000 -w 8 -d 20261224 -m ~/.ticket-admin-9000
```

預設監聽 127.0.0.1:9000，建立 8 個 Worker，販售日為 20261224。使用 `-d YYYYMMDD` 選擇有效日期，`-r` 保留為相容參數。每個 Worker 最多維持 256 條連線，`-w` 可設定 1–64。其他選項包括監聽位址 `-b`、帳號檔 `-a`、訂單日誌 `-o`、除錯日誌 `-v`，以及毫秒單位的半包、閒置和寫入逾時 `-t/-i/-s`。

`-m` 指定尚不存在的本機目錄。Master 與 Worker 每秒發布唯讀快照，正常關機時清除。在另一個終端讀取：

```bash
python3 tools/ticket-admin.py --directory ~/.ticket-admin-9000 status
python3 tools/ticket-admin.py --directory ~/.ticket-admin-9000 clients
python3 tools/ticket-admin.py --directory ~/.ticket-admin-9000 orders
```

- **status** 顯示販售日、有效訂單數、34 班列車各六段的剩餘座位，以及各 Worker 的連線與登入數。區段欄位一律由台北排列到高雄，北上車也用相同欄位。全程可訂席數請用 QUERY 查指定起訖站。
- **clients** 顯示帳號、Worker 和閒置時間。各 Worker 快照獨立更新。
- **orders** 顯示最新建立的 20 筆訂單，含日期、車次、起訖站、座位和取消狀態。若共享鎖忙碌，本輪庫存與訂單快照顯示暫時無法讀取。

## 請求與程序

Master 在 fork 前初始化 C 的販售日和共享庫存，再啟動 writer 與 Worker。Worker 使用 epoll 處理 TCP，由 D 的函式庫處理封包、CRC、登入與回應編碼。B 將 TRAINS、QUERY、BOOK、CANCEL、ORDER 轉給 C 的票務服務。BOOK 和 CANCEL 回傳該交易的區段餘位；ORDER 包含取消紀錄，最多 204 筆。合法日期若無紀錄，回 OK 與空清單。

Worker 滿載時暫停接收新連線，騰出位置後再接收。Master 偵測 Worker 結束時先探測共享鎖，鎖可用才重建 Worker。SIGINT 或 SIGTERM 會啟動正常關機、回收子程序並清理該實例的 IPC。

## 測試

```bash
make
make test
python3 tests/test_reliability.py --server build/server --clients 1000
```

B 的測試會自行啟動真實 server。驗證項目包括預設與指定販售日、南北班表與訂票、區段餘位、取消與再訂、跨日期查單、管理快照、1,000 條登入連線競訂同車全程票、兩批各 50 人分段共用座位、Worker 重生與 IPC 清理。可用 `--clients 100` 執行較小規模的測試。
