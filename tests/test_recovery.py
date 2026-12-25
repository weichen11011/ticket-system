#!/usr/bin/env python3
"""Crash recovery against the real server.

  - kill -9 the Master: Workers and Writer exit by themselves, the port, the
    journal lock and the IPC names are released, and a new server starts on
    the same port right away with every order intact.
  - kill -9 the Writer: the Master starts a new one, service never stops,
    and every order reaches the log (a restart replays the same state).

    python3 tests/test_recovery.py [--server build/server]
"""
import argparse
import os
import re
import signal
import sys
import time
from pathlib import Path
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_journal import Server, book, orders, remaining
from test_protocol import ST

passed = 0


def ok(name):
    global passed
    passed += 1
    print(f"  PASS  {name}")


def children(pid):
    out = set()
    for task in Path(f"/proc/{pid}/task").glob("*"):
        try:
            out.update(int(x) for x in (task / "children").read_text().split())
        except OSError:
            pass
    return out


def alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    # A zombie is dead for our purposes (nobody may be left to reap it).
    try:
        return Path(f"/proc/{pid}/stat").read_text().split()[2] != "Z"
    except OSError:
        return False


def eventually(cond, seconds=5.0, what="condition"):
    deadline = time.time() + seconds
    while time.time() < deadline:
        value = cond()
        if value:
            return value
        time.sleep(0.02)
    raise AssertionError(f"timed out waiting for {what}")


def test_master_killed(exe, d):
    log = d / "master.log"
    srv = Server(exe, log, "-c")
    port = srv.port
    c1, c2 = srv.login(1), srv.login(2)
    assert book(c1, 101, 1, 7)[0] == ST["OK"]
    assert book(c2, 103, 1, 4)[0] == ST["OK"]
    before = (orders(c1), orders(c2), remaining(c1, 101, 1, 7))
    kids = eventually(lambda: children(srv.proc.pid) if len(children(srv.proc.pid)) == 3 else None,
                      what="2 workers and the writer")
    master = srv.proc.pid
    os.kill(master, signal.SIGKILL)
    srv.proc.wait()
    eventually(lambda: not any(alive(p) for p in kids), what="workers and writer to exit")
    c1.close()
    c2.close()
    ok("kill -9 Master: Workers and Writer exit on their own")

    started = time.time()
    srv.out.close()
    srv = Server(exe, log, port=port)       # same port, same log: replayed
    try:
        assert time.time() - started < 5
        assert not Path(f"/dev/shm/ticket_shm_{master}").exists()
        assert not Path(f"/dev/mqueue/ticket_mq_{master}").exists()
        c1, c2 = srv.login(1), srv.login(2)
        assert (orders(c1), orders(c2), remaining(c1, 101, 1, 7)) == before
        c1.close()
        c2.close()
    finally:
        srv.stop()
    ok("new server on the same port within 5 s: old IPC names removed, orders intact")


def test_writer_killed(exe, d):
    log = d / "writer.log"
    srv = Server(exe, log, "-c")
    try:
        users = [srv.login(n) for n in (1, 2, 3)]
        assert book(users[0], 101, 1, 7)[0] == ST["OK"]
        for round in range(3):   # several deaths in a row, below the restart limit
            writer = int(re.findall(r"(?:writer pid=|restarted pid=)(\d+)", srv.text())[-1])
            os.kill(writer, signal.SIGKILL)
            eventually(lambda: srv.text().count("restarted pid=") == round + 1, what="writer restart")
        assert book(users[1], 103, 1, 7)[0] == ST["OK"]
        assert book(users[2], 105, 1, 7)[0] == ST["OK"]
        before = [orders(c) for c in users] + [remaining(users[0], 101, 1, 7)]
        for c in users:
            c.close()
    finally:
        srv.stop()
    lines = log.read_text().splitlines()
    assert len({l for l in lines}) == 3 and all(l.startswith("BOOK ") for l in lines), lines
    ok("kill -9 Writer three times: restarted each time, service continues")

    srv = Server(exe, log)
    try:
        users = [srv.login(n) for n in (1, 2, 3)]
        assert [orders(c) for c in users] + [remaining(users[0], 101, 1, 7)] == before
        for c in users:
            c.close()
    finally:
        srv.stop()
    ok("every order written while Writers died is replayed after restart")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", default="build/server")
    exe = str(Path(ap.parse_args().server).resolve())
    with tempfile.TemporaryDirectory() as tmp:
        test_master_killed(exe, Path(tmp))
        test_writer_killed(exe, Path(tmp))
    print(f"{passed} passed, 0 failed")


if __name__ == "__main__":
    main()
