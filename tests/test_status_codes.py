#!/usr/bin/env python3
"""
test_status_codes.py — 逐一觸發 CTP 的 14 個狀態碼（黑箱，打真正的 build/server）

每個狀態碼都以實際封包觸發，並檢查：
  * 回應的 opcode（RESPONSE 或 ERROR）與 request_id
  * 狀態碼本身與結果欄位
  * 之後連線是否仍可用，或應被 Server 關閉

用法（Linux / WSL，需先 make）：
    python3 tests/test_status_codes.py
    python3 tests/test_status_codes.py --server build/server -v

BUSY 的測試會 mmap Server 的 /dev/shm/ticket_shm_<pid>，直接持有其中的
process-shared semaphore，讓 Server 等鎖逾時；因此必須與 Server 在同一台機器。
"""
import argparse
import ctypes
import mmap
import os
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from test_protocol import Conn, MAX_BODY, OP, ST, ST_NAME, login_body, packet, u32

EVENT = 1          # C 目前只有一個活動
STOCK = 50         # include/ipc.h
HISTORY_MAX = 340  # include/ticket.h TICKET_ORDER_MAX

RESULTS = []
VERBOSE = False


def case(code):
    def deco(fn):
        RESULTS.append((code, fn))
        return fn
    return deco


def name(st):
    return ST_NAME.get(st, st)


def expect(got_op, got_st, op, st, what=""):
    assert got_st == ST[st], f"{what} 預期 {st}，實際 {name(got_st)}"
    assert got_op == OP[op], f"{what} 預期 opcode {op}，實際 {got_op:#x}"


class Ctx:
    """一個正在執行的 Server；各 case 用不同帳號避免互相干擾。"""

    def __init__(self, exe, workdir):
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]
        self.log = Path(workdir) / "server.log"
        self.out = self.log.open("w")
        self.proc = subprocess.Popen(
            [exe, "-p", str(self.port), "-w", "2", "-o", str(Path(workdir) / "orders.log")],
            stdout=self.out, stderr=self.out, start_new_session=True)
        deadline = time.monotonic() + 5
        while "READY " not in self.log.read_text():
            if self.proc.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError("server 無法啟動：\n" + self.log.read_text())
            time.sleep(0.05)
        self.next_user = 1

    def conn(self):
        return Conn("127.0.0.1", self.port)

    def user(self):
        n = self.next_user
        self.next_user += 1
        return n

    def login(self, n=None):
        n = n or self.user()
        c = self.conn()
        op, st, pl = c.call(OP["LOGIN"], 1, login_body(f"user{n:04}", f"pass{n:04}"))
        expect(op, st, "RESPONSE", "OK", "LOGIN")
        return c, n

    def stop(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGINT)
            try:
                self.proc.wait(timeout=12)
            except subprocess.TimeoutExpired:
                os.killpg(self.proc.pid, signal.SIGKILL)
                self.proc.wait()
        self.out.close()


def u32s(payload, n):
    return struct.unpack(f"!{n}I", payload[:4 * n])


# ---------------------------------------------------------------- 一般流程

@case("OK")
def t_ok(ctx):
    c, n = ctx.login()
    op, st, pl = c.call(OP["QUERY"], 2, u32(EVENT))
    expect(op, st, "RESPONSE", "OK", "QUERY")
    event, remaining, total = u32s(pl, 3)
    assert (event, total) == (EVENT, STOCK) and remaining <= STOCK, (event, remaining, total)
    _, st, _ = c.call(OP["HEARTBEAT"], 3)
    assert st == ST["OK"]
    _, st, _ = c.call(OP["LOGOUT"], 4)
    assert st == ST["OK"]
    c.close()


@case("AUTH_FAIL")
def t_auth_fail(ctx):
    c = ctx.conn()
    for req, (u, p) in enumerate([("user0001", "wrong"), ("nobody", "pass0001"),
                                   ("user9999", "pass9999")], start=10):
        op, st, _ = c.call(OP["LOGIN"], req, login_body(u, p))
        expect(op, st, "RESPONSE", "AUTH_FAIL", f"LOGIN {u}/{p}")
    # 登入失敗後仍未登入
    op, st, _ = c.call(OP["BOOK"], 20, u32(EVENT))
    expect(op, st, "ERROR", "AUTH_REQUIRED", "登入失敗後 BOOK")
    c.close()


@case("AUTH_REQUIRED")
def t_auth_required(ctx):
    c = ctx.conn()
    for req, (opname, body) in enumerate([("QUERY", u32(EVENT)), ("BOOK", u32(EVENT)),
                                          ("CANCEL", u32(1)), ("ORDER", u32(EVENT)),
                                          ("LOGOUT", b"")], start=30):
        op, st, _ = c.call(OP[opname], req, body)
        expect(op, st, "ERROR", "AUTH_REQUIRED", f"未登入 {opname}")
    # 登入 → 登出 → 又回到未登入
    n = ctx.user()
    c.call(OP["LOGIN"], 40, login_body(f"user{n:04}", f"pass{n:04}"))
    c.call(OP["LOGOUT"], 41)
    op, st, _ = c.call(OP["QUERY"], 42, u32(EVENT))
    expect(op, st, "ERROR", "AUTH_REQUIRED", "LOGOUT 後 QUERY")
    c.close()


@case("NOT_FOUND")
def t_not_found(ctx):
    c, _ = ctx.login()
    for req, (opname, ev) in enumerate([("QUERY", 2), ("BOOK", 0), ("ORDER", 99)], start=50):
        op, st, _ = c.call(OP[opname], req, u32(ev))
        expect(op, st, "RESPONSE", "NOT_FOUND", f"{opname} event={ev}")
    c.close()


@case("ALREADY_BOOKED")
def t_already_booked(ctx):
    c, _ = ctx.login()
    op, st, pl = c.call(OP["BOOK"], 60, u32(EVENT))
    expect(op, st, "RESPONSE", "OK", "第一次 BOOK")
    order_id, _ = u32s(pl, 2)
    op, st, _ = c.call(OP["BOOK"], 61, u32(EVENT))
    expect(op, st, "RESPONSE", "ALREADY_BOOKED", "第二次 BOOK")
    # 取消後可以再買
    _, st, _ = c.call(OP["CANCEL"], 62, u32(order_id))
    assert st == ST["OK"], name(st)
    _, st, pl = c.call(OP["BOOK"], 63, u32(EVENT))
    assert st == ST["OK"], name(st)
    _, st, _ = c.call(OP["CANCEL"], 64, u32(u32s(pl, 1)[0]))  # 歸還庫存給後面的 case
    assert st == ST["OK"], name(st)
    c.close()


@case("NOT_OWNER")
def t_not_owner(ctx):
    a, _ = ctx.login()
    b, _ = ctx.login()
    _, st, pl = a.call(OP["BOOK"], 70, u32(EVENT))
    assert st == ST["OK"], name(st)
    order_id, _ = u32s(pl, 2)
    op, st, _ = b.call(OP["CANCEL"], 71, u32(order_id))
    expect(op, st, "RESPONSE", "NOT_OWNER", "取消別人的訂單")
    op, st, _ = b.call(OP["CANCEL"], 72, u32(999999))
    expect(op, st, "RESPONSE", "NOT_OWNER", "取消不存在的訂單")
    _, st, _ = a.call(OP["CANCEL"], 73, u32(order_id))
    assert st == ST["OK"], name(st)
    op, st, _ = a.call(OP["CANCEL"], 74, u32(order_id))
    expect(op, st, "RESPONSE", "NOT_OWNER", "重複取消")
    a.close()
    b.close()


@case("BAD_REQUEST")
def t_bad_request(ctx):
    c, _ = ctx.login()
    bad = [
        ("未知 opcode 0x42", 0x42, b""),
        ("BOOK body 只有 2 bytes", OP["BOOK"], b"\x00\x01"),
        ("QUERY body 8 bytes", OP["QUERY"], u32(1) + u32(1)),
        ("LOGIN 長度欄位超出 body", OP["LOGIN"], b"\x20user0001"),
        ("HEARTBEAT 帶 body", OP["HEARTBEAT"], b"\x00"),
        ("LOGOUT 帶 body", OP["LOGOUT"], b"\x00"),
    ]
    for req, (what, opcode, body) in enumerate(bad, start=80):
        op, st, _ = c.call(opcode, req, body)
        expect(op, st, "ERROR", "BAD_REQUEST", what)
    # BAD_REQUEST 不關閉連線、不登出
    op, st, _ = c.call(OP["QUERY"], 99, u32(EVENT))
    expect(op, st, "RESPONSE", "OK", "BAD_REQUEST 之後 QUERY")
    c.close()


# ---------------------------------------------------------------- 分框錯誤

@case("BAD_CRC")
def t_bad_crc(ctx):
    c = ctx.conn()
    c.send(packet(OP["HEARTBEAT"], 100, corrupt_crc=True))
    op, req, st, _ = c.recv_packet()
    assert req == 100
    expect(op, st, "ERROR", "BAD_CRC")
    _, st, _ = c.call(OP["HEARTBEAT"], 101)
    assert st == ST["OK"], "BAD_CRC 後連線應仍可用"
    c.close()


@case("TOO_LARGE")
def t_too_large(ctx):
    c = ctx.conn()
    c.send(packet(OP["QUERY"], 110, b"", length=MAX_BODY + 1))
    op, req, st, _ = c.recv_packet()
    assert req == 110
    expect(op, st, "ERROR", "TOO_LARGE")
    assert c.is_closed(), "TOO_LARGE 後應關閉連線"
    c.close()


@case("BAD_MAGIC")
def t_bad_magic(ctx):
    c = ctx.conn()
    c.send(packet(OP["HEARTBEAT"], 120, magic=0x4854))
    op, _, st, _ = c.recv_packet()
    expect(op, st, "ERROR", "BAD_MAGIC")
    assert c.is_closed(), "BAD_MAGIC 後應關閉連線"
    c.close()


@case("BAD_VERSION")
def t_bad_version(ctx):
    c = ctx.conn()
    c.send(packet(OP["HEARTBEAT"], 130, version=2))
    op, _, st, _ = c.recv_packet()
    expect(op, st, "ERROR", "BAD_VERSION")
    assert c.is_closed(), "BAD_VERSION 後應關閉連線"
    c.close()


# ---------------------------------------------------------------- 需要特殊狀態

@case("BUSY")
def t_busy(ctx):
    """測試程式直接持有 Server 的交易鎖，Server 等 20ms 逾時後應回 BUSY。"""
    libc = ctypes.CDLL(None, use_errno=True)
    libc.sem_wait.argtypes = libc.sem_post.argtypes = [ctypes.c_void_p]
    shm = Path(f"/dev/shm/ticket_shm_{ctx.proc.pid}")
    assert shm.exists(), f"找不到 {shm}"
    c, _ = ctx.login()
    with shm.open("r+b") as f:
        mm = mmap.mmap(f.fileno(), 0)
        lock = ctypes.addressof(ctypes.c_char.from_buffer(mm))  # sem_t 位於 Shared 開頭
        assert libc.sem_wait(lock) == 0, os.strerror(ctypes.get_errno())
        try:
            for req, (opname, body) in enumerate([("QUERY", u32(EVENT)), ("BOOK", u32(EVENT)),
                                                  ("ORDER", u32(EVENT))], start=140):
                op, st, _ = c.call(OP[opname], req, body)
                expect(op, st, "RESPONSE", "BUSY", f"持鎖時 {opname}")
        finally:
            libc.sem_post(lock)
            del lock
            mm.close()
    op, st, _ = c.call(OP["QUERY"], 150, u32(EVENT))
    expect(op, st, "RESPONSE", "OK", "放鎖後 QUERY")
    _, st, pl = c.call(OP["ORDER"], 151, u32(EVENT))
    assert st == ST["OK"] and u32s(pl, 1)[0] == 0, "BUSY 的 BOOK 不應產生訂單"
    c.close()


@case("INTERNAL")
def t_internal(ctx):
    """同一帳號的歷史訂單達 340 筆上限後，再 BOOK 回 INTERNAL（service/ticket.c）。"""
    c, _ = ctx.login()
    for i in range(HISTORY_MAX):
        _, st, pl = c.call(OP["BOOK"], 1000 + 2 * i, u32(EVENT))
        assert st == ST["OK"], f"第 {i + 1} 次 BOOK：{name(st)}"
        _, st, _ = c.call(OP["CANCEL"], 1001 + 2 * i, u32(u32s(pl, 1)[0]))
        assert st == ST["OK"], f"第 {i + 1} 次 CANCEL：{name(st)}"
    op, st, _ = c.call(OP["BOOK"], 2000, u32(EVENT))
    expect(op, st, "RESPONSE", "INTERNAL", f"第 {HISTORY_MAX + 1} 次 BOOK")
    # 庫存沒有被吃掉
    _, st, pl = c.call(OP["QUERY"], 2001, u32(EVENT))
    assert st == ST["OK"] and u32s(pl, 2)[1] == STOCK, u32s(pl, 3)
    c.close()


@case("SOLD_OUT")
def t_sold_out(ctx):
    """最後執行：用 50 個新帳號買光，第 51 個回 SOLD_OUT 且 remaining = 0。"""
    conns, first_order = [], None
    for i in range(STOCK):
        c, _ = ctx.login()
        _, st, pl = c.call(OP["BOOK"], 3000 + i, u32(EVENT))
        assert st == ST["OK"], f"第 {i + 1} 張：{name(st)}"
        order_id, remaining = u32s(pl, 2)
        assert remaining == STOCK - 1 - i, remaining
        first_order = first_order or order_id
        conns.append(c)
    c, _ = ctx.login()
    op, st, pl = c.call(OP["BOOK"], 3100, u32(EVENT))
    expect(op, st, "RESPONSE", "SOLD_OUT", "第 51 張")
    assert u32s(pl, 1)[0] == 0, "SOLD_OUT 的 remaining 應為 0"
    # 有人取消後又買得到
    _, st, _ = conns[0].call(OP["CANCEL"], 3101, u32(first_order))
    assert st == ST["OK"], name(st)
    _, st, _ = c.call(OP["BOOK"], 3102, u32(EVENT))
    assert st == ST["OK"], f"取消一張後 BOOK：{name(st)}"
    for x in conns + [c]:
        x.close()


def main():
    global VERBOSE
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", default="build/server")
    ap.add_argument("-v", "--verbose", action="store_true")
    a = ap.parse_args()
    VERBOSE = a.verbose
    exe = str(Path(a.server).resolve())

    covered = {code for code, _ in RESULTS}
    missing = set(ST) - covered
    assert not missing, f"未涵蓋的狀態碼：{missing}"

    failed = 0
    with tempfile.TemporaryDirectory() as d:
        ctx = Ctx(exe, d)
        try:
            for code, fn in RESULTS:
                try:
                    fn(ctx)
                    print(f"  PASS  {ST[code]:>2} {code}")
                except Exception as e:  # noqa: BLE001
                    failed += 1
                    print(f"  FAIL  {ST[code]:>2} {code}: {type(e).__name__}: {e}")
        finally:
            ctx.stop()
            if failed or VERBOSE:
                print(ctx.log.read_text()[-3000:])
    print(f"\n{len(RESULTS) - failed} passed, {failed} failed（共 {len(ST)} 個狀態碼）")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
