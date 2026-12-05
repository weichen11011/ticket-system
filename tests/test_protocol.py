#!/usr/bin/env python3
"""
test_protocol.py — CTP 協定黑箱測試（D）

以 Python 獨立實作 CTP（struct + zlib.crc32），透過真實 TCP 驗證伺服器端的
libnetutil：兩邊實作一致才會通過，等於交叉驗證位元組格式。

用法：
    python3 tests/test_protocol.py --mock build/mock_server   # 自動啟動 mock server
    python3 tests/test_protocol.py --host 127.0.0.1 --port 9000   # 打正式 Server

正式 Server 需使用預設帳號（user0001/pass0001 ...），且 user0901 以後的帳號
尚未購票（本測試會用 user0901 起的帳號購票）。
"""
import argparse
import socket
import struct
import subprocess
import sys
import time
import zlib

MAGIC = 0x4354
VERSION = 1
HDR = struct.Struct("!HBBIII")  # magic, version, opcode, length, request_id, crc32
MAX_BODY = 4096

OP = dict(LOGIN=0x01, QUERY=0x02, BOOK=0x03, CANCEL=0x04, ORDER=0x05,
          HEARTBEAT=0x06, LOGOUT=0x07, RESPONSE=0x80, ERROR=0xFF)
ST = dict(OK=0, SOLD_OUT=1, ALREADY_BOOKED=2, NOT_OWNER=3, AUTH_REQUIRED=4,
          AUTH_FAIL=5, BAD_CRC=6, TOO_LARGE=7, BUSY=8, BAD_MAGIC=9,
          BAD_VERSION=10, BAD_REQUEST=11, NOT_FOUND=12, INTERNAL=13)
ST_NAME = {v: k for k, v in ST.items()}


def packet(op, req_id, body=b"", *, magic=MAGIC, version=VERSION,
           length=None, corrupt_crc=False):
    length = len(body) if length is None else length
    head12 = struct.pack("!HBBII", magic, version, op, length, req_id)
    crc = zlib.crc32(head12 + body) & 0xFFFFFFFF
    if corrupt_crc:
        crc ^= 0x1
    return head12 + struct.pack("!I", crc) + body


def login_body(user, pw):
    u, p = user.encode(), pw.encode()
    return bytes([len(u)]) + u + bytes([len(p)]) + p


def u32(v):
    return struct.pack("!I", v)


class Conn:
    def __init__(self, host, port, timeout=3.0):
        self.s = socket.create_connection((host, port), timeout=timeout)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def send(self, data):
        self.s.sendall(data)

    def recv_exact(self, n):
        buf = b""
        while len(buf) < n:
            chunk = self.s.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("peer closed")
            buf += chunk
        return buf

    def recv_packet(self):
        raw = self.recv_exact(HDR.size)
        magic, ver, op, length, req, crc = HDR.unpack(raw)
        assert magic == MAGIC, f"bad magic {magic:#x}"
        assert ver == VERSION
        assert length <= MAX_BODY
        body = self.recv_exact(length)
        assert zlib.crc32(raw[:12] + body) & 0xFFFFFFFF == crc, "server CRC mismatch"
        status = struct.unpack("!H", body[:2])[0] if len(body) >= 2 else None
        return op, req, status, body[2:]

    def call(self, op, req, body=b""):
        self.send(packet(op, req, body))
        rop, rreq, st, payload = self.recv_packet()
        assert rreq == req, f"request id mismatch {rreq} != {req}"
        return rop, st, payload

    def is_closed(self, wait=1.0):
        self.s.settimeout(wait)
        try:
            return self.s.recv(1) == b""
        except (ConnectionResetError, BrokenPipeError):
            return True
        except socket.timeout:
            return False

    def close(self):
        self.s.close()


# --------------------------------------------------------------------------

RESULTS = []


def case(name):
    def deco(fn):
        RESULTS.append((name, fn))
        return fn
    return deco


@case("LOGIN 成功，回傳 user_id")
def t_login_ok(h, p):
    c = Conn(h, p)
    op, st, pl = c.call(OP["LOGIN"], 1, login_body("user0007", "pass0007"))
    assert op == OP["RESPONSE"] and st == ST["OK"], ST_NAME.get(st)
    assert struct.unpack("!I", pl[:4])[0] == 7
    c.close()


@case("錯誤密碼回 AUTH_FAIL")
def t_login_fail(h, p):
    c = Conn(h, p)
    _, st, _ = c.call(OP["LOGIN"], 1, login_body("user0007", "nope"))
    assert st == ST["AUTH_FAIL"], ST_NAME.get(st)
    c.close()


@case("未登入送 BOOK 回 AUTH_REQUIRED")
def t_book_unauth(h, p):
    c = Conn(h, p)
    op, st, _ = c.call(OP["BOOK"], 5, u32(1))
    assert op == OP["ERROR"] and st == ST["AUTH_REQUIRED"], ST_NAME.get(st)
    c.close()


@case("HEARTBEAT 不需登入")
def t_heartbeat(h, p):
    c = Conn(h, p)
    _, st, _ = c.call(OP["HEARTBEAT"], 9)
    assert st == ST["OK"]
    c.close()


@case("逐位元組送入 LOGIN 仍正確解析")
def t_byte_by_byte(h, p):
    c = Conn(h, p)
    for b in packet(OP["LOGIN"], 77, login_body("user0011", "pass0011")):
        c.send(bytes([b]))
        time.sleep(0.002)
    _, req, st, _ = c.recv_packet()
    assert req == 77 and st == ST["OK"], ST_NAME.get(st)
    c.close()


@case("半包跨兩次送出")
def t_half_packet(h, p):
    c = Conn(h, p)
    pkt = packet(OP["HEARTBEAT"], 3)
    c.send(pkt[:10])
    time.sleep(0.3)
    c.send(pkt[10:])
    _, req, st, _ = c.recv_packet()
    assert req == 3 and st == ST["OK"]
    c.close()


@case("連續封包一次送出，依序回應")
def t_pipelined(h, p):
    c = Conn(h, p)
    blob = packet(OP["LOGIN"], 100, login_body("user0012", "pass0012"))
    blob += b"".join(packet(OP["QUERY"], 101 + i, u32(1)) for i in range(5))
    blob += packet(OP["HEARTBEAT"], 106)
    c.send(blob)
    reqs = []
    for _ in range(7):
        _, req, st, _ = c.recv_packet()
        assert st == ST["OK"], ST_NAME.get(st)
        reqs.append(req)
    assert reqs == list(range(100, 107)), reqs
    c.close()


@case("CRC 錯誤回 BAD_CRC，連線仍可用")
def t_bad_crc(h, p):
    c = Conn(h, p)
    c.send(packet(OP["HEARTBEAT"], 21, corrupt_crc=True))
    op, req, st, _ = c.recv_packet()
    assert op == OP["ERROR"] and req == 21 and st == ST["BAD_CRC"], ST_NAME.get(st)
    _, st, _ = c.call(OP["HEARTBEAT"], 22)
    assert st == ST["OK"]
    c.close()


@case("Body 被竄改（翻一個位元）回 BAD_CRC")
def t_flip_bit(h, p):
    c = Conn(h, p)
    pkt = bytearray(packet(OP["LOGIN"], 23, login_body("user0013", "pass0013")))
    pkt[-1] ^= 0x01
    c.send(bytes(pkt))
    _, req, st, _ = c.recv_packet()
    assert req == 23 and st == ST["BAD_CRC"], ST_NAME.get(st)
    c.close()


@case("Length 超過 4 KiB 回 TOO_LARGE 並關閉連線")
def t_too_large(h, p):
    c = Conn(h, p)
    c.send(packet(OP["QUERY"], 31, b"", length=MAX_BODY + 1))
    op, req, st, _ = c.recv_packet()
    assert op == OP["ERROR"] and req == 31 and st == ST["TOO_LARGE"], ST_NAME.get(st)
    assert c.is_closed()
    c.close()


@case("非 CTP 流量（HTTP）回 BAD_MAGIC 並關閉")
def t_bad_magic(h, p):
    c = Conn(h, p)
    c.send(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    _, _, st, _ = c.recv_packet()
    assert st == ST["BAD_MAGIC"], ST_NAME.get(st)
    assert c.is_closed()
    c.close()


@case("最大 Body（4096 B）可被接受")
def t_max_body(h, p):
    c = Conn(h, p)
    # HEARTBEAT 帶大 body：伺服器應能收下並回應（不在意內容）
    c.send(packet(OP["HEARTBEAT"], 41, b"\xAA" * MAX_BODY))
    _, req, st, _ = c.recv_packet()
    assert req == 41 and st == ST["OK"], ST_NAME.get(st)
    c.close()


@case("登入後購票、同帳號重複購票")
def t_book_flow(h, p):
    c = Conn(h, p)
    _, st, _ = c.call(OP["LOGIN"], 1, login_body("user0901", "pass0901"))
    assert st == ST["OK"]
    _, st, pl = c.call(OP["BOOK"], 2, u32(1))
    assert st in (ST["OK"], ST["SOLD_OUT"]), ST_NAME.get(st)
    if st == ST["OK"]:
        _, st2, _ = c.call(OP["BOOK"], 3, u32(1))
        assert st2 == ST["ALREADY_BOOKED"], ST_NAME.get(st2)
    c.close()


@case("LOGOUT 後不能再購票")
def t_logout(h, p):
    c = Conn(h, p)
    c.call(OP["LOGIN"], 1, login_body("user0902", "pass0902"))
    _, st, _ = c.call(OP["LOGOUT"], 2)
    assert st == ST["OK"]
    _, st, _ = c.call(OP["BOOK"], 3, u32(1))
    assert st == ST["AUTH_REQUIRED"], ST_NAME.get(st)
    c.close()


def t_partial_timeout(h, p, timeout_s):
    c = Conn(h, p)
    c.send(packet(OP["HEARTBEAT"], 1)[:7])
    other = Conn(h, p)
    t0 = time.time()
    closed = c.is_closed(wait=timeout_s + 3)
    dt = time.time() - t0
    assert closed, "server did not close half-packet connection"
    assert dt >= timeout_s - 0.5, f"closed too early ({dt:.1f}s)"
    _, st, _ = other.call(OP["HEARTBEAT"], 2)   # 其他連線不受影響
    assert st == ST["OK"]
    c.close()
    other.close()


# --------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=0)
    ap.add_argument("--mock", help="mock_server 執行檔路徑（自動啟動）")
    ap.add_argument("--partial-timeout", type=float, default=0,
                    help="測試半包逾時（秒）；mock 模式預設 2")
    args = ap.parse_args()

    proc = None
    if args.mock:
        port = args.port or 19000 + (int(time.time()) % 1000)
        proc = subprocess.Popen([args.mock, "-p", str(port), "-t", "2000"],
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                text=True)
        line = proc.stdout.readline()
        if not line.startswith("READY"):
            proc.kill()
            sys.exit("mock_server failed to start")
        args.port = port
        args.partial_timeout = args.partial_timeout or 2
    elif not args.port:
        ap.error("need --port or --mock")

    tests = list(RESULTS)
    if args.partial_timeout:
        tests.append((f"不完整封包 {args.partial_timeout:g}s 後被關閉，其他連線不受影響",
                      lambda h, p: t_partial_timeout(h, p, args.partial_timeout)))

    failed = 0
    try:
        for name, fn in tests:
            try:
                fn(args.host, args.port)
                print(f"  PASS  {name}")
            except Exception as e:  # noqa: BLE001
                failed += 1
                print(f"  FAIL  {name}: {type(e).__name__}: {e}")
    finally:
        if proc:
            proc.terminate()
            proc.wait(timeout=5)

    print(f"\n{len(tests) - failed} passed, {failed} failed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
