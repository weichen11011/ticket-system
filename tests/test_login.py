#!/usr/bin/env python3
"""Login protection against the real server.

  - Wrong passwords from separate connections (spread over the workers)
    lock the account for -L ms, then it works again; a success resets the
    count; -L 0 turns the limit off.
  - An account file with salted hashes (build/hashpw) logs in, keeps the
    account IDs, and 1,000 simultaneous logins are timed against the same
    file with plain passwords.

    python3 tests/test_login.py [--server build/server] [--hashpw build/hashpw]
"""
import argparse
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_journal import Server, HOST
from test_protocol import Conn, OP, ST, packet, login_body, u32

passed = 0


def ok(name):
    global passed
    passed += 1
    print(f"  PASS  {name}")


def attempt(srv, user, pw):
    c = Conn(HOST, srv.port)
    try:
        _, st, pl = c.call(OP["LOGIN"], 1, login_body(user, pw))
        return st, (int.from_bytes(pl[:4], "big") if st == ST["OK"] else None)
    finally:
        c.close()


def test_lockout(exe, d):
    srv = Server(exe, d / "lock.log", "-c", "-w", "4", "-L", "1500")
    try:
        for _ in range(5):
            assert attempt(srv, "user0042", "wrong")[0] == ST["AUTH_FAIL"]
        assert attempt(srv, "user0042", "pass0042")[0] == ST["AUTH_FAIL"], "should be locked"
        assert attempt(srv, "user0043", "pass0043")[0] == ST["OK"], "other accounts unaffected"
        assert "account 42 locked" in srv.text(), srv.text()
        time.sleep(1.7)
        assert attempt(srv, "user0042", "pass0042") == (ST["OK"], 42)
        ok("5 wrong passwords lock the account for -L ms on every worker, then it works again")

        for _ in range(4):
            assert attempt(srv, "user0044", "wrong")[0] == ST["AUTH_FAIL"]
        assert attempt(srv, "user0044", "pass0044")[0] == ST["OK"]
        for _ in range(4):
            assert attempt(srv, "user0044", "wrong")[0] == ST["AUTH_FAIL"]
        assert attempt(srv, "user0044", "pass0044")[0] == ST["OK"]
        ok("a successful login resets the failure count")
    finally:
        srv.stop()

    srv = Server(exe, d / "nolock.log", "-c", "-L", "0")
    try:
        for _ in range(10):
            assert attempt(srv, "user0045", "wrong")[0] == ST["AUTH_FAIL"]
        assert attempt(srv, "user0045", "pass0045")[0] == ST["OK"]
    finally:
        srv.stop()
    ok("-L 0 turns the limit off")


def login_all(port, users):
    """Opens one connection per user, sends every LOGIN, then reads every reply."""
    conns = [Conn(HOST, port, timeout=30) for _ in users]
    try:
        start = time.time()
        for i, (c, (user, pw)) in enumerate(zip(conns, users)):
            c.send(packet(OP["LOGIN"], i + 1, login_body(user, pw)))
        statuses = [c.recv_packet()[2] for c in conns]
        return time.time() - start, statuses
    finally:
        for c in conns:
            c.close()


def test_hashed_accounts(exe, hashpw, d):
    n = 1000
    plain = d / "accounts.txt"
    plain.write_text("# name password\n" + "".join(f"rider{i:04} secret-{i:04}\n" for i in range(1, n + 1)))
    hashed = d / "accounts.hashed"
    with plain.open() as src, hashed.open("w") as dst:
        subprocess.run([hashpw], stdin=src, stdout=dst, check=True, timeout=120)
    lines = hashed.read_text().splitlines()
    assert lines[0] == "# name password" and len(lines) == n + 1
    assert all(l.split()[1].startswith("$6$rounds=5000$") for l in lines[1:]), lines[1]
    assert len({l.split()[1] for l in lines[1:]}) == n, "salts must differ"
    # Hashing an already hashed file changes nothing.
    again = subprocess.run([hashpw], input=hashed.read_text(), capture_output=True, text=True,
                           check=True).stdout
    assert again == hashed.read_text()

    srv = Server(exe, d / "hashed.log", "-c", "-w", "8", "-a", str(hashed))
    try:
        assert attempt(srv, "rider0007", "secret-0007") == (ST["OK"], 7)    # ID = line order
        assert attempt(srv, "rider0007", "secret-0008")[0] == ST["AUTH_FAIL"]
        assert attempt(srv, "nobody", "secret-0007")[0] == ST["AUTH_FAIL"]
        assert f"accounts={n} hashed={n}" in srv.text(), srv.text()
        users = [(f"rider{i:04}", f"secret-{i:04}") for i in range(1, n + 1)]
        hashed_s, statuses = login_all(srv.port, users)
        assert statuses == [ST["OK"]] * n, set(statuses)
    finally:
        srv.stop()
    ok("hashed account file: right password OK with the same account ID, wrong or unknown fail")

    srv = Server(exe, d / "plain.log", "-c", "-w", "8", "-a", str(plain))
    try:
        assert "store plain passwords" in srv.text()
        plain_s, statuses = login_all(srv.port, users)
        assert statuses == [ST["OK"]] * n, set(statuses)
    finally:
        srv.stop()
    print(f"        {n} simultaneous logins, 8 workers: plain {plain_s * 1000:.0f} ms, "
          f"hashed (SHA-512 crypt, 5000 rounds) {hashed_s * 1000:.0f} ms")
    # Each worker checks its hashes one after another: allow about 5 ms per check.
    assert hashed_s < plain_s + n * 0.005 / 8 + 1.0, (plain_s, hashed_s)
    ok("1,000 simultaneous logins with hashed passwords stay within the expected cost")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", default="build/server")
    ap.add_argument("--hashpw", default="build/hashpw")
    a = ap.parse_args()
    exe, hashpw = str(Path(a.server).resolve()), str(Path(a.hashpw).resolve())
    print("  " + subprocess.run([hashpw, "-b"], capture_output=True, text=True, check=True).stdout.strip())
    with tempfile.TemporaryDirectory() as tmp:
        test_lockout(exe, Path(tmp))
        test_hashed_accounts(exe, hashpw, Path(tmp))
    print(f"{passed} passed, 0 failed")


if __name__ == "__main__":
    main()
