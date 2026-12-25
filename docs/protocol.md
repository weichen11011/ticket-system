# Custom Ticket Protocol（CTP）v2：高鐵訂票

負責人：D。實作在 `lib/protocol.c`，介面在 `include/protocol.h`。
參考實作是 `tests/mock_server.c`（第一階段規則），測試在 `tests/test_protocol.c`、`tests/test_protocol.py`。

v2 把系統從「單一活動 50 張票」改成 7 站高鐵訂票，支援南下、北上和分段票。
協定一次放進完整訂票系統需要的欄位；Server 分階段實作，還沒做的功能回 `NOT_SUPPORTED`，之後只改 Server，不用再改協定。

## 1. 封包格式

CTP 跑在 TCP 上。每個封包 = 固定 16 bytes Header + 0 到 4096 bytes Body。
多位元組欄位一律 **Network Byte Order（big-endian）**。

```
 0       2   3   4               8              12              16
 +-------+---+---+---------------+---------------+---------------+
 | Magic |Ver|Op |    Length     |  Request ID   |     CRC32     |
 +-------+---+---+---------------+---------------+---------------+
 |                     Body（Length bytes）                      |
 +---------------------------------------------------------------+
```

| 欄位 | 大小 | 值 / 說明 |
|---|---|---|
| Magic | 2 B | `0x4354`（ASCII `CT`） |
| Version | 1 B | `2`。v2 Server 收到其他版本（包括 1）回 `BAD_VERSION` 並關閉連線 |
| OpCode | 1 B | 見第 3 節 |
| Length | 4 B | Body 位元組數，只計 Body，上限 4096 |
| Request ID | 4 B | 由 Client 產生；回應帶回相同值，用於配對、日誌與測試核對。`0` 保留給「無對應請求」 |
| CRC32 | 4 B | `crc32(Header[0..12) ‖ Body)`，演算法同 RFC 1952（= zlib `crc32`、Python `zlib.crc32`） |

CRC 驗證向量：`crc32("123456789") = 0xCBF43926`。

## 2. 路線、班次、座位

### 車站

站號依路線順序，固定不變。站表是規格的一部分，Client 不必問 Server 就能顯示站名（`ctp_station_name()`）。

| 站號 | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
|---|---|---|---|---|---|---|---|
| 站名 | 台北 Taipei | 桃園 Taoyuan | 新竹 Hsinchu | 台中 Taichung | 嘉義 Chiayi | 台南 Tainan | 高雄 Kaohsiung |

### 班次

- 每班車每站都停。
- 南下從台北出發，北上從高雄出發，06:00 到 22:00 每小時一班，每個方向 17 班，共 34 班。
- 車次：南下單號 101、103 … 133（06:00 是 101，22:00 是 133）；北上雙號 102、104 … 134。單號一定南下（站號遞增），雙號一定北上。
- 相鄰兩站固定 30 分鐘，全程 3 小時。時間以「午夜起算的分鐘數」表示，例如 08:30 = 510；末班車 01:00 到站寫成 1500，**超過 1440 代表隔天**。
- 車票日期一律以起點站的發車日為準。

### 座位與分段

- 每班車 1 節車廂、50 席：第 1 到 12 排每排 A、B、C、D 4 席，第 13 排 A、B 2 席。
- Server 依序配位：1A、1B、1C、1D、2A……13A、13B。
- 7 站之間有 6 個區段。一張票佔用起訖站之間的每個區段；同一席可以分段賣給不同的人，例如台北→台中、台中→高雄共用一席。
- 區段遮罩 `ctp_leg_mask(from, to)`：bit k 代表站 k+1 到站 k+2 之間的區段。台北→台中 = `0x07`、台中→高雄 = `0x38`，兩者不重疊。

## 3. OpCode 與 Body

### 請求（Client → Server）

| OpCode | 名稱 | Body | 需登入 |
|---|---|---|---|
| `0x01` | LOGIN | `u8 ulen ‖ user ‖ u8 plen ‖ pass`（user 1–32 B、pass 0–64 B） | 否 |
| `0x02` | QUERY | 12 B，見下 | 是 |
| `0x03` | BOOK | 16 B，見下 | 是 |
| `0x04` | CANCEL | `u32 order_id` | 是 |
| `0x05` | ORDER | `u32 date`（0 = 所有日期） | 是 |
| `0x06` | HEARTBEAT | 空 | 否 |
| `0x07` | LOGOUT | 空 | 是 |
| `0x08` | TRAINS | 8 B，見下 | 是 |

請求 Body 的長度必須完全符合上表，保留位元組必須為 0，否則回 `BAD_REQUEST`。

**欄位值**

| 欄位 | 型別 | 值 |
|---|---|---|
| date | u32 | 十進位 YYYYMMDD，例如 20261224 = `0x01352968` |
| train_id | u32 | 車次，例如 101 |
| from, to | u8 | 站號 1–7 |
| class | u8 | 0 = 不限（只用在請求）、1 = 標準、2 = 商務 |
| seat_pref | u8 | 0 = 無、1 = 靠窗（A、D）、2 = 靠走道（B、C）。只是提示：符合的座位不夠時，其餘依序配位，不算失敗 |
| qty | u8 | 一次訂幾席，1–9 |
| state | u8 | 1 = ACTIVE、2 = CANCELLED |
| seat | 4 × u8 | 車廂、排、座位（ASCII `A`–`E`）、等級 |

**TRAINS（0x08）**：列出某天、某路段的班次。

| Offset | Size | 欄位 |
|---|---|---|
| 0 | 4 | date；**0 = Server 目前預設販售的那一天** |
| 4 | 1 | from |
| 5 | 1 | to |
| 6 | 2 | 保留，0 |

**QUERY（0x02）**：查某班車某路段的剩餘座位。

| Offset | Size | 欄位 |
|---|---|---|
| 0 | 4 | date，**不得為 0** |
| 4 | 4 | train_id |
| 8 | 1 | from |
| 9 | 1 | to |
| 10 | 1 | class（0 = 不限） |
| 11 | 1 | 保留，0 |

**BOOK（0x03）**：訂 qty 席，每一席是一筆獨立的訂單。

| Offset | Size | 欄位 |
|---|---|---|
| 0 | 4 | date，**不得為 0** |
| 4 | 4 | train_id |
| 8 | 1 | from |
| 9 | 1 | to |
| 10 | 1 | class（0 = 不限） |
| 11 | 1 | seat_pref |
| 12 | 1 | qty |
| 13 | 3 | 保留，0 |

### 日期規則

- Server 預設販售 20261224，可以用 `-d YYYYMMDD` 在啟動時改（必須是真實存在的日期，`ctp_date_valid()`）。
- 只有 TRAINS 可以填 `date = 0`，代表 Server 目前預設販售的那一天；回應會帶回實際日期。
- QUERY、BOOK 一定要填真實日期，填 0 回 `BAD_REQUEST`。這樣使用者看到哪一天就訂哪一天，Server 中途換日期也不會訂錯。
- ORDER 的 0 代表「所有日期」。

**Client 的建議流程**：登入後先送 `TRAINS date=0`，從回應拿到實際日期，之後的 QUERY、BOOK 都填這個日期；收到 `NOT_FOUND` 時重送 `TRAINS date=0` 更新日期。Server 換日期時，Client 不用改程式。

### 回應（Server → Client）

| OpCode | 名稱 | Body |
|---|---|---|
| `0x80` | RESPONSE | `u16 status ‖ 結果欄位` |
| `0xFF` | ERROR | `u16 status` |

**ERROR 只用在封包本身或權限有問題的情況**：CRC 錯、格式錯、未登入、分框失敗。
業務結果一律回 RESPONSE，包含 SOLD_OUT、ALREADY_BOOKED、AUTH_FAIL、NOT_FOUND、INVALID_ROUTE、NOT_SUPPORTED。

### RESPONSE 結果欄位（接在 u16 status 之後）

| 請求 | 狀態 | 結果欄位 |
|---|---|---|
| LOGIN | OK | `u32 user_id` |
| TRAINS | OK | `u16 count`、`u32 date`、`u32 first_date`、`u32 last_date`，接著 count × 16 B 班次資料 |
| QUERY | OK | `u32 train_id`、`u32 remaining`、`u32 total` |
| BOOK | OK | `u32 remaining`、`u8 count`、3 B 保留，接著 count × 8 B 已訂座位 |
| BOOK | SOLD_OUT | `u32 remaining`（少於 qty；沒有訂到任何座位） |
| CANCEL | OK | `u32 order_id`、`u32 remaining`（該車次、路段、等級） |
| ORDER | OK | `u16 count`、2 B 保留，接著 count × 20 B 訂單項目 |
| HEARTBEAT / LOGOUT | OK | 無 |
| 其他狀態 | — | 可以只帶 status |

- TRAINS 回應的 `date` 是這份班次表實際是哪一天；`first_date`、`last_date` 是可訂日期範圍（第一階段只賣一天，三個日期相同）。
- BOOK 是全有或全無：剩餘座位少於 qty 時，一席都不訂。
- ORDER 會列出取消的訂單，一次最多 204 筆；超過時回**最新的** 204 筆。

**班次資料（16 B）**

| Offset | Size | 欄位 |
|---|---|---|
| 0 | 4 | train_id |
| 4 | 2 | 在 from 站的發車時間 |
| 6 | 2 | 在 to 站的到站時間 |
| 8 | 4 | 剩餘座位，標準 |
| 12 | 4 | 剩餘座位，商務 |

**已訂座位（8 B）**

| Offset | Size | 欄位 |
|---|---|---|
| 0 | 4 | order_id |
| 4 | 4 | seat：車廂、排、座位、等級 |

**訂單項目（20 B）**

| Offset | Size | 欄位 |
|---|---|---|
| 0 | 4 | order_id |
| 4 | 4 | date |
| 8 | 4 | train_id |
| 12 | 1 | from |
| 13 | 1 | to |
| 14 | 1 | state |
| 15 | 1 | 保留，0 |
| 16 | 4 | seat：車廂、排、座位、等級 |

**容量上限**：4096 B 的 Body 扣掉 status 與標頭，一次最多 255 班（`CTP_TRAINS_MAX`）、204 筆訂單（`CTP_ORDERS_MAX`）、9 個已訂座位。
TRAINS、QUERY、BOOK 的請求 Body 和回應裡的各個項目都補齊到 4 的倍數；回應開頭的 status 只有 2 B，所以整個回應 Body 不一定是 4 的倍數。

## 4. 狀態碼（u16）

| 值 | 名稱 | 意義 | 用 RESPONSE 或 ERROR 回 | 回完後連線 |
|---|---|---|---|---|
| 0 | OK | 成功 | RESPONSE | 保持 |
| 1 | SOLD_OUT | 剩餘座位少於 qty | RESPONSE | 保持 |
| 2 | ALREADY_BOOKED | 該帳號在同一班車、同一天已有有效訂單 | RESPONSE | 保持 |
| 3 | NOT_OWNER | 訂單不屬於該帳號或已取消 | RESPONSE | 保持 |
| 4 | AUTH_REQUIRED | 未登入 | ERROR | 保持 |
| 5 | AUTH_FAIL | 帳密錯誤 | RESPONSE | 保持 |
| 6 | BAD_CRC | 校驗錯誤 | ERROR | 保持（分框仍正確） |
| 7 | TOO_LARGE | Length > 4096 | ERROR | **關閉** |
| 8 | BUSY | 鎖等待逾時 / Worker 連線已滿 | RESPONSE 或 ERROR | 連線已滿時關閉 |
| 9 | BAD_MAGIC | 非 CTP 流量 | ERROR | **關閉** |
| 10 | BAD_VERSION | 不支援的版本（包括 v1） | ERROR | **關閉** |
| 11 | BAD_REQUEST | 未知 OpCode、Body 格式錯、數值超出範圍、重複 LOGIN | ERROR | 保持 |
| 12 | NOT_FOUND | 日期不在販售範圍，或車次不存在 | RESPONSE | 保持 |
| 13 | INTERNAL | 伺服器內部錯誤 | RESPONSE 或 ERROR | 保持 |
| 14 | INVALID_ROUTE | 站號不存在、from 等於 to，或行車方向跟車次不合 | RESPONSE | 保持 |
| 15 | NOT_SUPPORTED | 請求是合法的 CTP v2，但這版 Server 還沒提供（見第 5 節） | RESPONSE | 保持 |

Magic、Version、Length 錯誤代表分框已經失準：下一個 Header 從哪裡開始已經無法得知，所以只能關閉連線。
CRC 錯誤時分框仍然正確，丟掉這個封包就能繼續處理下一個。

### 錯誤檢查順序

同一個請求有多種錯誤時，回最前面那一個。所有人的實作和測試都照這個順序：

1. Body 長度錯、保留位元組不是 0、數值超出範圍（class > 2、seat_pref > 2、qty 不在 1–9），或 QUERY/BOOK 的 date 填 0：以 ERROR 回 `BAD_REQUEST`。（`ctp_decode_*_req()` 負責這一條）
2. 還沒登入：`AUTH_REQUIRED`。（實際上 `session_authorize()` 在解 Body 之前就先檢查）
3. 日期不在販售範圍：`NOT_FOUND`。
4. 站號不存在，或 from 等於 to：`INVALID_ROUTE`。
5. 車次不存在：`NOT_FOUND`。
6. 行車方向跟車次不合（單號要南下、雙號要北上）：`INVALID_ROUTE`。
7. class 是 2：`NOT_SUPPORTED`。

## 5. 第一階段 Server

第一階段之後的功能只改 Server（主要是 C 的票務邏輯）。選位與一次訂多張已經完成，Client（`client`、`gui`）會送 seat_pref、qty，並顯示每一席。

| 功能 | 欄位 | 第一階段 | 之後 |
|---|---|---|---|
| 日期 | date | 一個販售日，`-d` 指定；其他日期 `NOT_FOUND` | 多個日期 |
| 車次 | train_id | 34 班，南下 101–133、北上 102–134 | 不變 |
| 分段 | from, to | 任何合法路段，座位依區段分段販售 | 不變 |
| 等級 | class | 只有標準；2 回 `NOT_SUPPORTED`；TRAINS 商務剩餘座位為 0；class 0 視為標準 | 商務車廂 |
| 選位 | seat_pref | **已完成**：先配符合偏好的座位（靠窗 A、D；靠走道 B、C；第 13 排只有 13A 靠窗、13B 靠走道），不夠再依序配位 | — |
| 張數 | qty | **已完成**：1–9，全有或全無；每一席是一筆訂單，訂單編號連續 | — |
| 每人限制 | — | 每班車每天一次 BOOK（最多 9 席）：還有任何一席有效就回 `ALREADY_BOOKED`，全部取消後才能再訂。同一人不能在同一班車先訂台北→台中、再訂台中→高雄 | 不變 |

## 6. 收發規則

**Server 端**（非阻塞，`connbuf`）：

1. 每條連線有自己的收包緩衝（8 KiB）、送出緩衝（16 KiB）和狀態：`HEADER` → `BODY` → `HEADER`。
2. 每次 EPOLLIN 把可讀位元組讀進緩衝。湊滿 16 bytes 時立刻驗證 Magic、Version、Length，**不必等 Body 到齊**就能拒絕過長封包。
3. 湊滿 Body 後驗 CRC。一次讀到多個封包時，用迴圈逐一取出。
4. 回應先寫進送出緩衝。送不完（EAGAIN）時註冊 EPOLLOUT，送完再取消註冊。
5. 緩衝內有殘留資料（收到一半的封包）時，`connbuf_rx_partial_since()` 會回傳開始等待的時間，B 的定時掃描靠它判斷半包逾時。

**Client 端**（阻塞，`netutil`）：每個執行緒一條連線，用 `SO_RCVTIMEO` / `SO_SNDTIMEO` 設讀寫期限，「讀滿 Header、再讀滿 Body」。
`ctp_call()` 會略過 Request ID 不符的遲到回應。

**編解碼函式**（`include/protocol.h`）：

- 請求：`ctp_encode_{trains,query,book}_req()` 給 Client；`ctp_decode_{trains,query,book}_req()` 給 Server，回傳 `CTP_ST_OK` 或 `CTP_ST_BAD_REQUEST`。CANCEL、ORDER 的 Body 只有一個 u32，用 `ctp_decode_u32_body()`。
- 回應結果欄位：`ctp_encode_{trains,query,book,order}_res()` 給 Server，寫的是 status 之後的部分，直接交給 `connbuf_tx_response()`；`ctp_decode_*_res()` 給 Client。
- 輔助：`ctp_station_valid()`、`ctp_station_name()`、`ctp_train_southbound()`、`ctp_route_matches_train()`、`ctp_leg_mask()`、`ctp_date_valid()`。

## 7. 登入與 Session

- 連線建立後先送 LOGIN。成功後 Worker 把 `session_t` 存在該連線的狀態裡，連線關閉就失效。
- 同一連線重複 LOGIN 回 BAD_REQUEST。要換帳號，先 LOGOUT。
- 預設測試帳號是 `user0001`–`user2000`，密碼對應 `pass0001`–`pass2000`。也可以用 `security_load_accounts()` 載入帳號檔（每行「帳號 密碼」）。
- 密碼比對與長度無關，避免從回應時間猜出密碼。日誌只記帳號，不記密碼。
- 購票回應遺失時：重新連線、重新登入，**先送 ORDER 查詢**再決定要不要重買。

## 8. 範例：訂一席

已登入的使用者訂 2026-12-24、101 車次、台北→高雄、標準車廂 1 席，Request ID = 42。CRC 以 Python `zlib.crc32` 算出，`tests/test_protocol.c` 與 `tests/test_protocol.py` 都把這兩個封包當成固定測試資料。

請求（BOOK，16 B Body）：

```
43 54 02 03 00 00 00 10 00 00 00 2a 0f 18 10 a3    header：v2、BOOK、length 16、req 42、CRC
01 35 29 68                                        date 20261224
00 00 00 65                                        train 101
01 07 01 00                                        from 1、to 7、class 1、seat_pref 0
01 00 00 00                                        qty 1、保留
```

回應（RESPONSE，18 B Body）：OK，剩 49 席，訂單 17，1 車 1 排 A 座，標準。

```
43 54 02 80 00 00 00 12 00 00 00 2a ea 8a 2b 04    header：v2、RESPONSE、length 18、req 42、CRC
00 00                                              status OK
00 00 00 31                                        remaining 49
01 00 00 00                                        count 1、保留
00 00 00 11 01 01 41 01                            order 17、車廂 1、排 1、座位 'A'、等級 1
```

可以用 `tests/test_protocol.py` 的 `packet()`、`book_body()` 等函式產生任意封包。

## 9. 安全性限制

CRC32 只能偵測意外毀損。能改封包的人也能重算校驗值，所以它不驗證來源，也不保護機密性。
原始 TCP 以明文傳輸，展示一律使用測試憑證。

## 10. 用 Wireshark 觀察

`docs/ctp.lua` 是 Wireshark 解析器，預設解析 TCP 9000 埠，會依 Request ID 對應請求，把回應的結果欄位逐一展開：

```bash
# WSL 內抓 loopback
sudo tcpdump -i lo -w ctp.pcap tcp port 9000
# Windows Wireshark：把 ctp.lua 放到「說明 → 關於 → 資料夾 → 個人 Lua 外掛」後開啟 ctp.pcap
```
