#!/usr/bin/env python3
"""
test_protocol.py — CTP 協定黑箱測試（D）

以 Python 獨立實作 CTP（struct + zlib.crc32），透過真實 TCP 驗證伺服器端的
libnetutil：兩邊實作一致才會通過，等於交叉驗證位元組格式。

用法：
    python3 tests/test_protocol.py --mock build/mock_server   # 自動啟動 mock server
    python3 tests/test_protocol.py --host 127.0.0.1 --port 9000   # 打正式 Server

正式 Server 需使用預設帳號（user0001/pass0001 ...）、販售日 20261224，且是剛啟動
（本測試用 user0901 起的帳號，在固定車次上訂票，並檢查剩餘座位數）。
v2 的票務檢查需要 B、C 都改成 v2 後才能打正式 Server。
"""
import argparse
import socket
import struct
import subprocess
import sys
import time
import zlib

MAGIC = 0x4354
VERSION = 2
HDR = struct.Struct("!HBBIII")  # magic, version, opcode, length, request_id, crc32
MAX_BODY = 4096

OP = dict(LOGIN=0x01, QUERY=0x02, BOOK=0x03, CANCEL=0x04, ORDER=0x05,
          HEARTBEAT=0x06, LOGOUT=0x07, TRAINS=0x08, RESPONSE=0x80, ERROR=0xFF)
ST = dict(OK=0, SOLD_OUT=1, ALREADY_BOOKED=2, NOT_OWNER=3, AUTH_REQUIRED=4,
          AUTH_FAIL=5, BAD_CRC=6, TOO_LARGE=7, BUSY=8, BAD_MAGIC=9,
          BAD_VERSION=10, BAD_REQUEST=11, NOT_FOUND=12, INTERNAL=13,
          INVALID_ROUTE=14, NOT_SUPPORTED=15)
ST_NAME = {v: k for k, v in ST.items()}

DATE = 20261224          # Server 預設販售日
TAIPEI, TAICHUNG, KAOHSIUNG = 1, 4, 7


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


# ---- v2 Body：與 lib/protocol.c 獨立實作，用來交叉驗證位元組格式 ----

def trains_body(date, frm, to, reserved=0):
    return struct.pack("!IBBH", date, frm, to, reserved)


def query_body(date, train, frm, to, cls=0, reserved=0):
    return struct.pack("!IIBBBB", date, train, frm, to, cls, reserved)


def book_body(date, train, frm, to, cls=0, pref=0, qty=1, reserved=b"\0\0\0"):
    return struct.pack("!IIBBBBB", date, train, frm, to, cls, pref, qty) + reserved


def seat(raw):
    car, row, letter, cls = struct.unpack("!BBcB", raw)
    return car, row, letter.decode(), cls


def parse_trains(pl):
    count, date, first, last = struct.unpack("!HIII", pl[:14])
    assert len(pl) == 14 + 16 * count, len(pl)
    trains = [struct.unpack("!IHHII", pl[14 + 16 * i:30 + 16 * i]) for i in range(count)]
    return (date, first, last), trains   # train = (id, depart, arrive, left_std, left_bus)


def parse_book(pl):
    remaining, count = struct.unpack("!IB", pl[:5])
    assert pl[5:8] == b"\0\0\0" and len(pl) == 8 + 8 * count, pl
    seats = [(struct.unpack("!I", pl[8 + 8 * i:12 + 8 * i])[0], seat(pl[12 + 8 * i:16 + 8 * i]))
             for i in range(count)]
    return remaining, seats


def parse_orders(pl):
    count, reserved = struct.unpack("!HH", pl[:4])
    assert reserved == 0 and len(pl) == 4 + 20 * count, pl
    out = []
    for i in range(count):
        e = pl[4 + 20 * i:24 + 20 * i]
        oid, date, train, frm, to, state, res = struct.unpack("!IIIBBBB", e[:16])
        assert res == 0
        out.append(dict(id=oid, date=date, train=train, frm=frm, to=to, state=state,
                        seat=seat(e[16:20])))
    return out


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
    op, st, _ = c.call(OP["BOOK"], 5, book_body(DATE, 101, TAIPEI, KAOHSIUNG))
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
    blob += b"".join(packet(OP["QUERY"], 101 + i, query_body(DATE, 101, TAIPEI, KAOHSIUNG))
                     for i in range(5))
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


@case("最大 Body（4096 B）可完整收下；HEARTBEAT/LOGOUT 帶 Body 回 BAD_REQUEST，連線保持")
def t_max_body(h, p):
    c = Conn(h, p)
    # 4096 B 沒超過上限，不能回 TOO_LARGE 或斷線。HEARTBEAT 的 Body 規定是空的，
    # 所以要以 ERROR 回 BAD_REQUEST（docs/protocol.md 第 3、4 節）。
    c.send(packet(OP["HEARTBEAT"], 41, b"\xAA" * MAX_BODY))
    op, req, st, _ = c.recv_packet()
    assert req == 41 and op == OP["ERROR"] and st == ST["BAD_REQUEST"], ST_NAME.get(st)
    op, st, _ = c.call(OP["LOGOUT"], 42, b"\x00")
    assert op == OP["ERROR"] and st == ST["BAD_REQUEST"], ST_NAME.get(st)
    _, st, _ = c.call(OP["HEARTBEAT"], 43)
    assert st == ST["OK"], ST_NAME.get(st)
    c.close()


@case("LOGOUT 後不能再購票")
def t_logout(h, p):
    c = Conn(h, p)
    c.call(OP["LOGIN"], 1, login_body("user0902", "pass0902"))
    _, st, _ = c.call(OP["LOGOUT"], 2)
    assert st == ST["OK"]
    _, st, _ = c.call(OP["BOOK"], 3, book_body(DATE, 101, TAIPEI, KAOHSIUNG))
    assert st == ST["AUTH_REQUIRED"], ST_NAME.get(st)
    c.close()


# ---- v2 ------------------------------------------------------------------
# 每個測試用不同的車次，避免互相影響：
#   101 只查不訂；133、131 訂票格式；129 分段；127 售完與取消；
#   125、126 ORDER；123 ORDER 上限；102 北上

def login(h, p, n):
    c = Conn(h, p)
    _, st, _ = c.call(OP["LOGIN"], 1, login_body(f"user{n:04d}", f"pass{n:04d}"))
    assert st == ST["OK"], ST_NAME.get(st)
    return c


def expect(c, op, body, want, req=50):
    rop, st, pl = c.call(OP[op], req, body)
    assert st == ST[want], f"{op}: got {ST_NAME.get(st)}, want {want}"
    return rop, pl


@case("v2 範例封包與 docs/protocol.md 逐位元組相同")
def t_v2_example(h, p):
    req = packet(OP["BOOK"], 42, book_body(DATE, 101, TAIPEI, KAOHSIUNG, cls=1))
    assert req.hex(" ") == ("43 54 02 03 00 00 00 10 00 00 00 2a 0f 18 10 a3 "
                            "01 35 29 68 00 00 00 65 01 07 01 00 01 00 00 00"), req.hex(" ")


@case("v1 封包回 BAD_VERSION 並關閉")
def t_v1_rejected(h, p):
    c = Conn(h, p)
    c.send(packet(OP["HEARTBEAT"], 7, version=1))
    op, req, st, _ = c.recv_packet()
    assert op == OP["ERROR"] and st == ST["BAD_VERSION"], ST_NAME.get(st)
    assert c.is_closed()
    c.close()


@case("TRAINS：未登入回 AUTH_REQUIRED，登入後不回 BAD_REQUEST")
def t_trains_auth(h, p):
    c = Conn(h, p)
    op, st, _ = c.call(OP["TRAINS"], 1, trains_body(0, TAIPEI, KAOHSIUNG))
    assert op == OP["ERROR"] and st == ST["AUTH_REQUIRED"], ST_NAME.get(st)
    c.close()
    c = login(h, p, 903)
    expect(c, "TRAINS", trains_body(0, TAIPEI, KAOHSIUNG), "OK")
    c.close()


@case("TRAINS date=0：回販售日與 17 班南下車，時刻正確")
def t_trains_south(h, p):
    c = login(h, p, 904)
    _, pl = expect(c, "TRAINS", trains_body(0, TAIPEI, KAOHSIUNG), "OK")
    dates, trains = parse_trains(pl)
    assert dates == (DATE, DATE, DATE), dates
    assert [t[0] for t in trains] == list(range(101, 134, 2))
    assert trains[0] == (101, 360, 540, 50, 0), trains[0]          # 06:00 → 09:00
    assert trains[-1][:3] == (133, 1320, 1500), trains[-1]          # 22:00 → 隔天 01:00
    _, pl = expect(c, "TRAINS", trains_body(DATE, 2, 6), "OK")      # 填真實日期也可以
    _, trains = parse_trains(pl)
    assert trains[0][:3] == (101, 390, 510), trains[0]              # 桃園 06:30 → 台南 08:30
    c.close()


@case("TRAINS 北上：回 102..134")
def t_trains_north(h, p):
    c = login(h, p, 905)
    _, pl = expect(c, "TRAINS", trains_body(0, KAOHSIUNG, TAIPEI), "OK")
    _, trains = parse_trains(pl)
    assert [t[0] for t in trains] == list(range(102, 135, 2))
    assert trains[0][:3] == (102, 360, 540), trains[0]
    c.close()


@case("BAD_REQUEST：長度、保留位元組、數值範圍、QUERY/BOOK date=0；連線保持")
def t_bad_request(h, p):
    c = login(h, p, 906)
    good = {"TRAINS": trains_body(0, 1, 7), "QUERY": query_body(DATE, 101, 1, 7),
            "BOOK": book_body(DATE, 101, 1, 7)}
    bad = []
    for op, body in good.items():
        bad += [(op, body[:-1]), (op, body + b"\0")]
    bad += [("TRAINS", trains_body(0, 1, 7, reserved=1)),
            ("QUERY", query_body(DATE, 101, 1, 7, reserved=1)),
            ("QUERY", query_body(DATE, 101, 1, 7, cls=3)),
            ("QUERY", query_body(0, 101, 1, 7)),
            ("BOOK", book_body(DATE, 101, 1, 7, reserved=b"\0\0\1")),
            ("BOOK", book_body(DATE, 101, 1, 7, cls=3)),
            ("BOOK", book_body(DATE, 101, 1, 7, pref=3)),
            ("BOOK", book_body(DATE, 101, 1, 7, qty=0)),
            ("BOOK", book_body(DATE, 101, 1, 7, qty=10)),
            ("BOOK", book_body(0, 101, 1, 7))]
    for i, (op, body) in enumerate(bad):
        rop, st, _ = c.call(OP[op], 200 + i, body)
        assert rop == OP["ERROR"] and st == ST["BAD_REQUEST"], f"case {i} {op}: {ST_NAME.get(st)}"
    _, st, _ = c.call(OP["HEARTBEAT"], 299)
    assert st == ST["OK"]
    c.close()


@case("錯誤檢查順序：NOT_FOUND / INVALID_ROUTE / NOT_SUPPORTED")
def t_check_order(h, p):
    c = login(h, p, 907)
    cases = [
        ("TRAINS", trains_body(20261225, 1, 7), "NOT_FOUND"),
        ("TRAINS", trains_body(0, 8, 1), "INVALID_ROUTE"),
        ("TRAINS", trains_body(0, 3, 3), "INVALID_ROUTE"),
        ("QUERY", query_body(20261225, 101, 1, 7), "NOT_FOUND"),
        ("QUERY", query_body(20261225, 101, 8, 8), "NOT_FOUND"),      # 日期在路段之前
        ("QUERY", query_body(DATE, 101, 0, 7), "INVALID_ROUTE"),
        ("QUERY", query_body(DATE, 999, 4, 4), "INVALID_ROUTE"),      # 路段在車次之前
        ("QUERY", query_body(DATE, 999, 1, 7), "NOT_FOUND"),
        ("QUERY", query_body(DATE, 135, 1, 7), "NOT_FOUND"),
        ("QUERY", query_body(DATE, 101, 7, 1), "INVALID_ROUTE"),      # 方向不合
        ("QUERY", query_body(DATE, 102, 1, 7), "INVALID_ROUTE"),
        ("QUERY", query_body(DATE, 101, 1, 7, cls=2), "NOT_SUPPORTED"),
        ("BOOK", book_body(DATE, 101, 7, 1, cls=2), "INVALID_ROUTE"),  # 方向在 NOT_SUPPORTED 之前
        ("BOOK", book_body(DATE, 101, 1, 7, cls=2), "NOT_SUPPORTED"),
    ]
    for i, (op, body, want) in enumerate(cases):
        rop, st, pl = c.call(OP[op], 300 + i, body)
        assert rop == OP["RESPONSE"] and st == ST[want], \
            f"case {i} {op}: got {ST_NAME.get(st)}, want {want}"
    _, pl = expect(c, "QUERY", query_body(DATE, 101, 1, 7), "OK")
    assert struct.unpack("!III", pl) == (101, 50, 50), pl              # 101 沒有人訂過
    c.close()


@case("BOOK 回應格式；同班車同日第二筆 ALREADY_BOOKED，換車次可訂")
def t_book_flow(h, p):
    c = login(h, p, 901)
    _, pl = expect(c, "BOOK", book_body(DATE, 133, TAIPEI, KAOHSIUNG), "OK")
    remaining, seats = parse_book(pl)
    assert remaining == 49 and len(seats) == 1 and seats[0][1] == (1, 1, "A", 1), (remaining, seats)
    expect(c, "BOOK", book_body(DATE, 133, 2, 3), "ALREADY_BOOKED")
    expect(c, "BOOK", book_body(DATE, 131, 2, 3), "OK")
    c.close()


@case("分段：1→4 與 4→7 共用同一席，1→7 拿下一席，3→5 不重疊")
def t_segments(h, p):
    users = [login(h, p, 1201 + i) for i in range(4)]
    trips = [(TAIPEI, TAICHUNG), (TAICHUNG, KAOHSIUNG), (TAIPEI, KAOHSIUNG), (3, 5)]
    got = []
    for c, (a, b) in zip(users, trips):
        _, pl = expect(c, "BOOK", book_body(DATE, 129, a, b), "OK")
        got.append(parse_book(pl)[1][0][1][1:3])   # (row, letter)
    assert got == [(1, "A"), (1, "A"), (1, "B"), (1, "C")], got
    for (a, b), want in [((1, 7), 47), ((1, 4), 47), ((4, 7), 47), ((1, 2), 48), ((5, 7), 48)]:
        _, pl = expect(users[0], "QUERY", query_body(DATE, 129, a, b), "OK")
        assert struct.unpack("!III", pl)[1] == want, (a, b, pl)
    for c in users:
        c.close()


@case("50 席賣完：第 51 人 SOLD_OUT；取消後空位可再訂；取消別人的回 NOT_OWNER")
def t_sold_out_cancel(h, p):
    first = None
    for i in range(50):
        c = login(h, p, 1301 + i)
        _, pl = expect(c, "BOOK", book_body(DATE, 127, TAIPEI, KAOHSIUNG), "OK")
        if i == 0:
            first = (c, parse_book(pl)[1][0][0])
        else:
            c.close()
        last_remaining = parse_book(pl)[0]
    assert last_remaining == 0
    late = login(h, p, 1351)
    _, pl = expect(late, "BOOK", book_body(DATE, 127, TAICHUNG, KAOHSIUNG), "SOLD_OUT")
    assert struct.unpack("!I", pl) == (0,), pl
    expect(late, "CANCEL", u32(first[1]), "NOT_OWNER")
    owner, oid = first
    _, pl = expect(owner, "CANCEL", u32(oid), "OK")
    assert struct.unpack("!II", pl) == (oid, 1), pl
    expect(owner, "CANCEL", u32(oid), "NOT_OWNER")                     # 已取消
    _, pl = expect(late, "BOOK", book_body(DATE, 127, TAIPEI, KAOHSIUNG), "OK")
    assert parse_book(pl) [1][0][1] == (1, 1, "A", 1)
    _, pl = expect(late, "QUERY", query_body(DATE, 128, KAOHSIUNG, TAIPEI), "OK")
    assert struct.unpack("!III", pl)[1] == 50                          # 北上不受影響
    owner.close()
    late.close()


@case("一次訂多張：全有或全無、每席一筆訂單；靠窗 A/D、靠走道 B/C；全部取消後才能再訂")
def t_multi_seat(h, p):
    seats_of = lambda pl: [s[1][:3] for s in parse_book(pl)[1]]
    a = login(h, p, 1701)
    _, pl = expect(a, "BOOK", book_body(DATE, 121, TAIPEI, KAOHSIUNG, pref=1, qty=3), "OK")
    left, booked = parse_book(pl)
    assert left == 47 and seats_of(pl) == [(1, 1, "A"), (1, 1, "D"), (1, 2, "A")], booked
    ids = [b[0] for b in booked]
    assert ids == list(range(ids[0], ids[0] + 3)), ids
    expect(a, "BOOK", book_body(DATE, 121, TAIPEI, TAICHUNG), "ALREADY_BOOKED")
    b = login(h, p, 1702)
    _, pl = expect(b, "BOOK", book_body(DATE, 121, TAIPEI, KAOHSIUNG, pref=2, qty=2), "OK")
    assert seats_of(pl) == [(1, 1, "B"), (1, 1, "C")], pl
    for n in range(1703, 1707):                                        # 4 x 9 seats: 9 left
        c = login(h, p, n)
        expect(c, "BOOK", book_body(DATE, 121, TAIPEI, KAOHSIUNG, qty=9), "OK")
        c.close()
    c = login(h, p, 1707)
    _, pl = expect(c, "BOOK", book_body(DATE, 121, TAIPEI, KAOHSIUNG, qty=5), "OK")
    assert parse_book(pl)[0] == 4
    c.close()
    late = login(h, p, 1708)
    _, pl = expect(late, "BOOK", book_body(DATE, 121, TAIPEI, KAOHSIUNG, qty=5), "SOLD_OUT")
    assert struct.unpack("!I", pl) == (4,), pl                         # nothing was booked
    _, pl = expect(late, "QUERY", query_body(DATE, 121, TAIPEI, KAOHSIUNG), "OK")
    assert struct.unpack("!III", pl)[1] == 4
    _, pl = expect(late, "BOOK", book_body(DATE, 121, TAIPEI, KAOHSIUNG, pref=1, qty=4), "OK")
    assert parse_book(pl)[0] == 0 and len(parse_book(pl)[1]) == 4
    _, pl = expect(a, "CANCEL", u32(ids[1]), "OK")
    assert struct.unpack("!II", pl) == (ids[1], 1), pl
    expect(a, "BOOK", book_body(DATE, 121, TAIPEI, KAOHSIUNG), "ALREADY_BOOKED")  # 2 still active
    for oid in (ids[0], ids[2]):
        expect(a, "CANCEL", u32(oid), "OK")
    _, pl = expect(a, "BOOK", book_body(DATE, 121, TAIPEI, KAOHSIUNG, qty=3), "OK")
    assert parse_book(pl)[0] == 0
    _, pl = expect(a, "ORDER", u32(DATE), "OK")
    states = sorted(o["state"] for o in parse_orders(pl) if o["train"] == 121)
    assert states == [1, 1, 1, 2, 2, 2], states
    for c in (a, b, late):
        c.close()


@case("北上訂票；南下車次走北上方向回 INVALID_ROUTE")
def t_north_book(h, p):
    c = login(h, p, 1601)
    _, pl = expect(c, "BOOK", book_body(DATE, 102, KAOHSIUNG, TAIPEI), "OK")
    assert parse_book(pl)[0] == 49
    expect(c, "BOOK", book_body(DATE, 101, KAOHSIUNG, TAIPEI), "INVALID_ROUTE")
    c.close()


@case("ORDER：列出欄位、日期篩選、取消後狀態")
def t_orders(h, p):
    c = login(h, p, 1401)
    _, pl = expect(c, "BOOK", book_body(DATE, 125, 2, 6), "OK")
    oid = parse_book(pl)[1][0][0]
    expect(c, "BOOK", book_body(DATE, 126, 7, 5), "OK")
    _, pl = expect(c, "ORDER", u32(0), "OK")
    orders = parse_orders(pl)
    assert [(o["train"], o["frm"], o["to"], o["state"]) for o in orders] == \
        [(125, 2, 6, 1), (126, 7, 5, 1)], orders
    assert orders[0]["id"] == oid and orders[0]["date"] == DATE and orders[0]["seat"] == (1, 1, "A", 1)
    _, pl = expect(c, "ORDER", u32(DATE), "OK")
    assert len(parse_orders(pl)) == 2
    _, pl = expect(c, "ORDER", u32(20261225), "OK")
    assert parse_orders(pl) == []
    expect(c, "CANCEL", u32(oid), "OK")
    _, pl = expect(c, "ORDER", u32(0), "OK")
    assert parse_orders(pl)[0]["state"] == 2
    c.close()


@case("同帳號訂票、取消 205 次後 ORDER 仍成功，回最新 204 筆")
def t_order_limit(h, p):
    c = login(h, p, 1501)
    last = None
    for i in range(205):
        _, pl = expect(c, "BOOK", book_body(DATE, 123, 2, 3), "OK", req=1000 + 2 * i)
        last = parse_book(pl)[1][0][0]
        expect(c, "CANCEL", u32(last), "OK", req=1001 + 2 * i)
    _, pl = expect(c, "ORDER", u32(0), "OK")
    orders = parse_orders(pl)
    assert len(orders) == 204 and orders[-1]["id"] == last, (len(orders), orders[-1])
    assert all(o["state"] == 2 for o in orders)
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
