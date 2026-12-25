#!/usr/bin/env python3
"""Order log replay against the real server: restart keeps the orders, and
each replay rule (half-written tail, broken line, duplicates, other sale
dates, overlaps, lock, -c) behaves as documented.

    python3 tests/test_journal.py [--server build/server]
"""
import argparse
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_protocol import Conn, OP, ST, login_body, u32, book_body, query_body, parse_book, parse_orders

DATE = 20261224
HOST = "127.0.0.1"
passed = 0


def ok(name):
    global passed
    passed += 1
    print(f"  PASS  {name}")


def free_port():
    with socket.socket() as s:
        s.bind((HOST, 0))
        return s.getsockname()[1]


class Server:
    def __init__(self, exe, log, *extra, expect_ready=True, port=None):
        self.port = port or free_port()
        self.out = tempfile.TemporaryFile(mode="w+")
        self.proc = subprocess.Popen([exe, "-p", str(self.port), "-w", "2", "-o", str(log), *extra],
                                     stdout=self.out, stderr=subprocess.STDOUT, start_new_session=True)
        if expect_ready:
            deadline = time.time() + 10
            while "READY" not in self.text():
                if self.proc.poll() is not None or time.time() > deadline:
                    raise AssertionError("server did not start:\n" + self.text())
                time.sleep(0.05)

    def text(self):
        self.out.seek(0)
        return self.out.read()

    def wait_exit(self, timeout=10):
        return self.proc.wait(timeout=timeout)

    def stop(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGINT)
            assert self.proc.wait(timeout=12) == 0, self.text()
        self.out.close()

    def login(self, n):
        c = Conn(HOST, self.port)
        _, st, _ = c.call(OP["LOGIN"], 1, login_body(f"user{n:04}", f"pass{n:04}"))
        assert st == ST["OK"], st
        return c


def book(c, train, frm, to):
    _, st, pl = c.call(OP["BOOK"], 2, book_body(DATE, train, frm, to))
    return st, (parse_book(pl)[1][0] if st == ST["OK"] else None)


def orders(c):
    _, st, pl = c.call(OP["ORDER"], 3, u32(0))
    assert st == ST["OK"], st
    return parse_orders(pl)


def remaining(c, train, frm, to):
    _, st, pl = c.call(OP["QUERY"], 4, query_body(DATE, train, frm, to))
    assert st == ST["OK"], st
    return int.from_bytes(pl[4:8], "big")


def snapshot(srv, users, legs):
    """ORDER of each user and the seats left on each (train, from, to)."""
    state = {}
    for n in users:
        c = srv.login(n)
        state[n] = orders(c)
        c.close()
    c = srv.login(users[0])
    state["left"] = {leg: remaining(c, *leg) for leg in legs}
    c.close()
    return state


def line(verb, oid, account, train, frm, to, row, letter, date=DATE, part=None):
    tail = f" {part}" if part else ""
    return f"{verb} {oid} {account} {date} {train} {frm} {to} 1 {row} {letter}{tail}\n"


def group(first_id, account, seats, train=101, frm=1, to=7):
    """Lines of one multi-seat BOOK; seats = [(row, letter), ...]."""
    n = len(seats)
    return "".join(line("BOOK", first_id + k, account, train, frm, to, row, letter, part=f"{k + 1}/{n}")
                   for k, (row, letter) in enumerate(seats))


def test_restart_keeps_orders(exe, d):
    log = d / "restart.log"
    users = [1, 2, 3]
    legs = [(101, 1, 7), (101, 1, 4), (101, 4, 7), (103, 1, 7)]
    srv = Server(exe, log, "-c")
    try:
        c1, c2, c3 = srv.login(1), srv.login(2), srv.login(3)
        st, (first, _) = book(c1, 101, 1, 4)
        assert st == ST["OK"]
        assert book(c2, 101, 4, 7)[0] == ST["OK"]
        assert book(c3, 103, 1, 7)[0] == ST["OK"]
        assert c1.call(OP["CANCEL"], 5, u32(first))[1] == ST["OK"]
        assert book(c1, 101, 2, 6)[0] == ST["OK"]
        for c in (c1, c2, c3):
            c.close()
        before = snapshot(srv, users, legs)
    finally:
        srv.stop()
    assert len(log.read_text().splitlines()) == 5

    srv = Server(exe, log)
    try:
        assert snapshot(srv, users, legs) == before
        assert "replayed: lines=5 applied=5 skipped=0 active=3" in srv.text(), srv.text()
        c = srv.login(4)
        st, (oid, _) = book(c, 103, 1, 7)
        c.close()
        assert st == ST["OK"] and oid == 5, (st, oid)
        # One account, one active order per train: still enforced after replay.
        c = srv.login(2)
        assert book(c, 101, 1, 2)[0] == ST["ALREADY_BOOKED"]
        c.close()
    finally:
        srv.stop()
    ok("BOOK / CANCEL, restart: ORDER and seats left are unchanged, IDs continue")


def test_half_written_tail(exe, d):
    log = d / "tail.log"
    good = line("BOOK", 1, 1, 101, 1, 7, 1, "A")
    log.write_text(good + "BOOK 2 2 2026")
    srv = Server(exe, log)
    try:
        c = srv.login(1)
        assert [o["id"] for o in orders(c)] == [1]
        assert remaining(c, 101, 1, 7) == 49
        c.close()
        assert "cut 13 bytes" in srv.text(), srv.text()
    finally:
        srv.stop()
    assert log.read_text() == good
    ok("half-written last line is cut off and the server starts")


def test_broken_line_refuses(exe, d):
    log = d / "broken.log"
    body = line("BOOK", 1, 1, 101, 1, 7, 1, "A") + "BOOK 2 two\n" + line("BOOK", 3, 3, 101, 1, 7, 1, "B")
    log.write_text(body)
    srv = Server(exe, log, expect_ready=False)
    rc = srv.wait_exit()
    out = srv.text()
    srv.stop()
    assert rc != 0 and "broken.log:2: malformed line" in out, (rc, out)
    assert log.read_text() == body, "a refused log must not be modified"
    ok("broken line in the middle: refuses to start and names line 2")


def test_duplicates_apply_once(exe, d):
    log = d / "dup.log"
    b1 = line("BOOK", 1, 1, 101, 1, 7, 1, "A")
    b2 = line("BOOK", 2, 2, 101, 1, 7, 1, "B")
    c1 = line("CANCEL", 1, 1, 101, 1, 7, 1, "A")
    # A restarted writer can write the same batch again.
    log.write_text(b1 + b2 + c1 + b1 + b2 + c1)
    srv = Server(exe, log)
    try:
        c = srv.login(1)
        assert [(o["id"], o["state"]) for o in orders(c)] == [(1, 2)]
        assert remaining(c, 101, 1, 7) == 49
        st, (oid, seat) = book(c, 101, 1, 7)
        assert st == ST["OK"] and oid == 3 and seat == (1, 1, "A", 1), (st, oid, seat)
        c.close()
        assert "applied=3 skipped=3" in srv.text(), srv.text()
    finally:
        srv.stop()
    ok("events written twice are applied once")


def test_other_sale_date(exe, d):
    log = d / "dates.log"
    log.write_text("".join(line("BOOK", i, i, 101, 1, 7, 1, "ABC"[i - 1], date=20261231)
                           for i in (1, 2, 3)))
    srv = Server(exe, log)
    try:
        c = srv.login(1)
        assert remaining(c, 101, 1, 7) == 50 and orders(c) == []
        st, (oid, _) = book(c, 101, 1, 7)
        assert st == ST["OK"] and oid == 4, (st, oid)
        c.close()
    finally:
        srv.stop()
    ok("other sale date: seats not restored, its order IDs are not reused")


def refuses(exe, d, name, body, reason):
    log = d / f"{name}.log"
    log.write_text(body)
    srv = Server(exe, log, expect_ready=False)
    rc = srv.wait_exit()
    out = srv.text()
    srv.stop()
    assert rc != 0 and reason in out, (rc, out)


def test_invalid_histories(exe, d):
    refuses(exe, d, "overlap",
            line("BOOK", 1, 1, 101, 1, 4, 1, "A") + line("BOOK", 2, 2, 101, 3, 7, 1, "A"),
            "overlap.log:2: BOOK overlaps an active order on the same seat")
    refuses(exe, d, "ghost", line("CANCEL", 1, 1, 101, 1, 7, 1, "A"),
            "ghost.log:1: CANCEL of an order that was never booked")
    refuses(exe, d, "mismatch",
            line("BOOK", 1, 1, 101, 1, 7, 1, "A") + line("CANCEL", 1, 2, 101, 1, 7, 1, "A"),
            "mismatch.log:2: CANCEL does not match its BOOK")
    refuses(exe, d, "seat", line("BOOK", 1, 1, 101, 1, 7, 13, "C"),
            "seat.log:1: invalid date, train, route or seat")
    ok("overlapping seats, CANCEL without BOOK, mismatched CANCEL, bad seat: refused")


def test_multi_seat_restart(exe, d):
    log = d / "multi.log"
    srv = Server(exe, log, "-c")
    try:
        c = srv.login(1)
        _, st, pl = c.call(OP["BOOK"], 2, book_body(DATE, 101, 1, 7, pref=1, qty=3))
        assert st == ST["OK"] and len(parse_book(pl)[1]) == 3
        before = (orders(c), remaining(c, 101, 1, 7))
        c.close()
    finally:
        srv.stop()
    assert [l.split()[-1] for l in log.read_text().splitlines()] == ["1/3", "2/3", "3/3"]
    srv = Server(exe, log)
    try:
        c = srv.login(1)
        assert (orders(c), remaining(c, 101, 1, 7)) == before
        assert book(c, 101, 1, 2)[0] == ST["ALREADY_BOOKED"]
        c.close()
    finally:
        srv.stop()
    ok("multi-seat BOOK is journaled as k/n and replayed whole")


def test_unfinished_multi_seat(exe, d):
    # At the end of the log: cut off, like a half-written line.
    log = d / "unfinished.log"
    head = line("BOOK", 1, 1, 103, 1, 7, 1, "A")
    log.write_text(head + group(2, 2, [(1, "A"), (1, "B"), (1, "C")])[:-1].rsplit("\n", 1)[0] + "\n")
    srv = Server(exe, log)
    try:
        c = srv.login(2)
        assert orders(c) == [] and remaining(c, 101, 1, 7) == 50
        st, (oid, _) = book(c, 101, 1, 7)
        assert st == ST["OK"] and oid == 2, (st, oid)    # the dropped IDs are free again
        c.close()
        assert "dropped 2 lines" in srv.text(), srv.text()
    finally:
        srv.stop()
    lines = log.read_text().splitlines()
    assert len(lines) == 2 and lines[1].startswith("BOOK 2 2 ") and "/" not in lines[1], lines

    # In the middle: the writer wrote it again in full after a restart.
    log = d / "rewritten.log"
    seats = [(1, "A"), (1, "B"), (1, "C")]
    full = group(1, 1, seats)
    log.write_text("".join(full.splitlines(True)[:2]) + full + line("CANCEL", 2, 1, 101, 1, 7, 1, "B"))
    srv = Server(exe, log)
    try:
        c = srv.login(1)
        assert sorted((o["id"], o["state"]) for o in orders(c)) == [(1, 1), (2, 2), (3, 1)]
        assert remaining(c, 101, 1, 7) == 48
        c.close()
        assert "dropped 2 lines" in srv.text(), srv.text()
    finally:
        srv.stop()

    refuses(exe, d, "orphan-part", line("BOOK", 1, 1, 101, 1, 7, 1, "B", part="2/3"),
            "orphan-part.log:1: seat 2/3 of a BOOK without its first seat")
    ok("unfinished multi-seat BOOK: dropped (and cut off at the end); a stray seat is refused")


def test_one_server_per_log(exe, d):
    log = d / "shared.log"
    first = Server(exe, log, "-c")
    try:
        second = Server(exe, log, expect_ready=False)
        rc = second.wait_exit()
        out = second.text()
        second.stop()
        assert rc != 0 and "is in use by another server" in out, (rc, out)
    finally:
        first.stop()
    ok("a second server on the same log is refused")


def test_reset_option(exe, d):
    log = d / "reset.log"
    log.write_text(line("BOOK", 1, 1, 101, 1, 7, 1, "A"))
    srv = Server(exe, log, "-c")
    try:
        c = srv.login(1)
        assert orders(c) == [] and remaining(c, 101, 1, 7) == 50
        c.close()
    finally:
        srv.stop()
    assert log.read_text() == ""
    ok("-c starts from an empty log")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", default="build/server")
    exe = str(Path(ap.parse_args().server).resolve())
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        test_restart_keeps_orders(exe, d)
        test_half_written_tail(exe, d)
        test_broken_line_refuses(exe, d)
        test_duplicates_apply_once(exe, d)
        test_other_sale_date(exe, d)
        test_invalid_histories(exe, d)
        test_multi_seat_restart(exe, d)
        test_unfinished_multi_seat(exe, d)
        test_one_server_per_log(exe, d)
        test_reset_option(exe, d)
    print(f"{passed} passed, 0 failed")


if __name__ == "__main__":
    main()
