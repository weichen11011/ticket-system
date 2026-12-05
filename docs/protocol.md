# Custom Ticket Protocol（CTP）v1

負責人：D。實作在 `lib/protocol.c`，介面在 `include/protocol.h`。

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
| Version | 1 B | `1` |
| OpCode | 1 B | 見第 2 節 |
| Length | 4 B | Body 位元組數，只計 Body，上限 4096 |
| Request ID | 4 B | 由 Client 產生；回應帶回相同值，用於配對、日誌與測試核對。`0` 保留給「無對應請求」 |
| CRC32 | 4 B | `crc32(Header[0..12) ‖ Body)`，演算法同 RFC 1952（= zlib `crc32`、Python `zlib.crc32`） |

CRC 驗證向量：`crc32("123456789") = 0xCBF43926`。

## 2. OpCode 與 Body

### 請求（Client → Server）

| OpCode | 名稱 | Body | 需登入 |
|---|---|---|---|
| `0x01` | LOGIN | `u8 ulen ‖ user ‖ u8 plen ‖ pass`（user 1–32 B、pass 0–64 B） | 否 |
| `0x02` | QUERY | `u32 event_id` | 是 |
| `0x03` | BOOK | `u32 event_id` | 是 |
| `0x04` | CANCEL | `u32 order_id` | 是 |
| `0x05` | ORDER | `u32 event_id` | 是 |
| `0x06` | HEARTBEAT | 空 | 否 |
| `0x07` | LOGOUT | 空 | 是 |

### 回應（Server → Client）

| OpCode | 名稱 | Body |
|---|---|---|
| `0x80` | RESPONSE | `u16 status ‖ 結果欄位` |
| `0xFF` | ERROR | `u16 status` |

**ERROR 只用在封包本身或權限有問題的情況**：CRC 錯、格式錯、未登入、分框失敗。
業務結果一律回 RESPONSE，包含 SOLD_OUT、ALREADY_BOOKED、AUTH_FAIL。

### RESPONSE 結果欄位（皆為 u32）

| 請求 | 狀態 | 結果欄位 |
|---|---|---|
| LOGIN | OK | `user_id` |
| QUERY | OK | `event_id, remaining, total` |
| BOOK | OK | `order_id, remaining` |
| BOOK | SOLD_OUT | `remaining`（= 0） |
| CANCEL | OK | `order_id, remaining` |
| ORDER | OK | `count`，接著 `count` 筆 `{order_id, event_id, state}`；state：1 = ACTIVE、2 = CANCELLED |
| HEARTBEAT / LOGOUT | OK | 無 |
| 其他錯誤狀態 | — | 可只帶 status |

## 3. 狀態碼（u16）

| 值 | 名稱 | 意義 | 用 RESPONSE 或 ERROR 回 | 回完後連線 |
|---|---|---|---|---|
| 0 | OK | 成功 | RESPONSE | 保持 |
| 1 | SOLD_OUT | 已售罄 | RESPONSE | 保持 |
| 2 | ALREADY_BOOKED | 該帳號已有有效訂單 | RESPONSE | 保持 |
| 3 | NOT_OWNER | 訂單不屬於該帳號或已取消 | RESPONSE | 保持 |
| 4 | AUTH_REQUIRED | 未登入 | ERROR | 保持 |
| 5 | AUTH_FAIL | 帳密錯誤 | RESPONSE | 保持 |
| 6 | BAD_CRC | 校驗錯誤 | ERROR | 保持（分框仍正確） |
| 7 | TOO_LARGE | Length > 4096 | ERROR | **關閉** |
| 8 | BUSY | 鎖等待逾時 / Worker 連線已滿 | RESPONSE 或 ERROR | 連線已滿時關閉 |
| 9 | BAD_MAGIC | 非 CTP 流量 | ERROR | **關閉** |
| 10 | BAD_VERSION | 不支援的版本 | ERROR | **關閉** |
| 11 | BAD_REQUEST | 未知 OpCode、Body 格式錯、重複 LOGIN | ERROR | 保持 |
| 12 | NOT_FOUND | 活動不存在 | RESPONSE | 保持 |
| 13 | INTERNAL | 伺服器內部錯誤 | RESPONSE 或 ERROR | 保持 |

Magic、Version、Length 錯誤代表分框已經失準：下一個 Header 從哪裡開始已經無法得知，所以只能關閉連線。
CRC 錯誤時分框仍然正確，丟掉這個封包就能繼續處理下一個。

## 4. 收發規則

**Server 端**（非阻塞，`connbuf`）：

1. 每條連線有自己的收包緩衝（8 KiB）、送出緩衝（16 KiB）和狀態：`HEADER` → `BODY` → `HEADER`。
2. 每次 EPOLLIN 把可讀位元組讀進緩衝。湊滿 16 bytes 時立刻驗證 Magic、Version、Length，**不必等 Body 到齊**就能拒絕過長封包。
3. 湊滿 Body 後驗 CRC。一次讀到多個封包時，用迴圈逐一取出。
4. 回應先寫進送出緩衝。送不完（EAGAIN）時註冊 EPOLLOUT，送完再取消註冊。
5. 緩衝內有殘留資料（收到一半的封包）時，`connbuf_rx_partial_since()` 會回傳開始等待的時間，B 的定時掃描靠它判斷半包逾時。

**Client 端**（阻塞，`netutil`）：每個執行緒一條連線，用 `SO_RCVTIMEO` / `SO_SNDTIMEO` 設讀寫期限，「讀滿 Header、再讀滿 Body」。
`ctp_call()` 會略過 Request ID 不符的遲到回應。

## 5. 登入與 Session

- 連線建立後先送 LOGIN。成功後 Worker 把 `session_t` 存在該連線的狀態裡，連線關閉就失效。
- 同一連線重複 LOGIN 回 BAD_REQUEST。要換帳號，先 LOGOUT。
- 預設測試帳號是 `user0001`–`user2000`，密碼對應 `pass0001`–`pass2000`。也可以用 `security_load_accounts()` 載入帳號檔（每行「帳號 密碼」）。
- 密碼比對與長度無關，避免從回應時間猜出密碼。日誌只記帳號，不記密碼。
- 購票回應遺失時：重新連線、重新登入，**先送 ORDER 查詢**再決定要不要重買。重複購票會被票務層「一帳號一筆有效訂單」的規則擋下。

## 6. 安全性限制

CRC32 只能偵測意外毀損。能改封包的人也能重算校驗值，所以它不驗證來源，也不保護機密性。
原始 TCP 以明文傳輸，展示一律使用測試憑證。

## 7. 範例

`user0001` / `pass0001` 登入，Request ID = 1：

```
43 54 01 01 00 00 00 12 00 00 00 01 [CRC32 4B]
08 75 73 65 72 30 30 30 31 08 70 61 73 73 30 30 30 31
```

可以用 `tests/test_protocol.py` 的 `packet()` 產生任意封包。

## 8. 用 Wireshark 觀察

`docs/ctp.lua` 是 Wireshark 解析器，預設解析 TCP 9000 埠：

```bash
# WSL 內抓 loopback
sudo tcpdump -i lo -w ctp.pcap tcp port 9000
# Windows Wireshark：把 ctp.lua 放到「說明 → 關於 → 資料夾 → 個人 Lua 外掛」後開啟 ctp.pcap
```
