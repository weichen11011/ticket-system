#!/usr/bin/env python3
"""Acceptance tests for the stress tester and the CLI client.

Usage:
    tests/test_concurrency.py                        # starts build/mock_server
    tests/test_concurrency.py --server build/server  # starts the real server
    tests/test_concurrency.py --port 9000            # uses a freshly started server
    tests/test_concurrency.py --server build/server --clients 1000
"""
import argparse
import os
import re
import resource
import select
import socket
import subprocess
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
STRESS = os.path.join(BUILD, "stress_test")
CLIENT = os.path.join(BUILD, "client")
TICKETS = 50

passed = failed = 0


def check(name, cond, detail=""):
    global passed, failed
    if cond:
        passed += 1
        print(f"  PASS  {name}")
    else:
        failed += 1
        print(f"  FAIL  {name}{': ' + detail if detail else ''}")


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_port(port, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.5).close()
            return True
        except OSError:
            time.sleep(0.1)
    return False


class Server:
    """Runs a server for the duration of a test; SIGINT on stop so it frees IPC."""

    def __init__(self, path, port, idle_ms=None):
        self.port = port
        args = [path, "-p", str(port)]
        if os.path.basename(path) == "server":
            args += ["-w", "4", "-o", os.path.join(BUILD, f"orders-test-{port}.log")]
        if os.path.basename(path) == "mock_server":
            # TEMP (CTP v2 migration): the clients still send v1 bodies, so run the
            # mock in legacy mode. Remove "-L" once client/ speaks v2.
            args += ["-L"]
        if idle_ms:
            args += ["-i", str(idle_ms)]
        self.log = open(os.path.join(BUILD, f"server-test-{port}.log"), "w")
        self.proc = subprocess.Popen(args, stdout=self.log, stderr=subprocess.STDOUT)
        if not wait_port(port):
            self.stop()
            raise RuntimeError(f"{path} did not start on port {port}")

    def stop(self):
        if self.proc.poll() is None:
            self.proc.send_signal(2)  # SIGINT
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.log.close()


def parse_result(out):
    m = re.search(r"^RESULT (.*)$", out, re.M)
    if not m:
        return None
    return {k: float(v) if "." in v else int(v)
            for k, v in (kv.split("=") for kv in m.group(1).split())}


def run_stress(port, n, extra=()):
    p = subprocess.run([STRESS, "-p", str(port), "-n", str(n), *extra],
                       capture_output=True, text=True, timeout=120)
    return p.returncode, p.stdout, p.stderr


def run_client(port, script, extra=(), timeout=30):
    p = subprocess.run([CLIENT, "-p", str(port), *extra], input=script,
                       capture_output=True, text=True, timeout=timeout)
    return p.stdout + p.stderr


def test_stress(port, n):
    print(f"[1] {n} connections book {TICKETS} tickets at once")
    rc, out, err = run_stress(port, n)
    print("\n".join("      " + l for l in out.splitlines() if not l.startswith("RESULT")))
    r = parse_result(out)
    check("stress tester exits normally (exit 0)", rc == 0, f"exit={rc} {err.strip()[-200:]}")
    if not r:
        check("prints a RESULT line", False, out[-300:])
        return
    check(f"{TICKETS} OK", r["ok"] == TICKETS, f"ok={r['ok']}")
    check(f"{n - TICKETS} SOLD_OUT", r["sold_out"] == n - TICKETS, f"sold_out={r['sold_out']}")
    check("0 unexpected errors (timeouts, disconnects, already booked...)", r["unexpected"] == 0,
          f"unexpected={r['unexpected']}")
    check(f"latency samples = {n}", r["samples"] == n, f"samples={r['samples']}")
    m = re.search(r"^CHECK remaining=(\d+) total=(\d+)", out, re.M)
    check("query on a new connection: 0 left, OK + remaining = total",
          bool(m) and int(m.group(1)) == 0 and r["ok"] + int(m.group(1)) == int(m.group(2)),
          m.group(0) if m else "no CHECK line")


def test_abort():
    print("[2] round is aborted when the server is unreachable")
    t0 = time.time()
    rc, out, err = run_stress(free_port(), 20, ["-c", "1000"])
    check("exit 2 and prints ABORTED", rc == 2 and "ABORTED" in out, f"exit={rc}")
    check("finishes quickly instead of hanging at the gate", time.time() - t0 < 10,
          f"{time.time() - t0:.1f}s")


def test_cli(port, n):
    print("[3] CLI basic operations")
    user = min(n + 2, 2000)   # not used by the stress or checker accounts
    out = run_client(port, f"login {user}\nquery\nbook\norder\nlogout\nbook\n"
                           f"login user{user:04d} wrongpass\nquit\n")
    check("login succeeds", f"Logged in as user{user:04d}" in out, out[-300:])
    check("query shows 0 tickets left", "remaining 0 / " in out, out[-300:])
    check("book after sold out says \"Sold out\"", "Sold out" in out, out[-300:])
    check("no orders", "No orders yet" in out, out[-300:])
    check("book after logout is rejected (AUTH_REQUIRED)", "AUTH_REQUIRED" in out, out[-300:])
    check("wrong password returns AUTH_FAIL", "AUTH_FAIL" in out, out[-300:])


def test_reconnect(server_path):
    print("[4] CLI auto-reconnect (server idle timeout 2 s, CLI heartbeat off)")
    port = free_port()
    srv = Server(server_path, port, idle_ms=2000)
    try:
        out = run_client(port, "login 1999\nbook\nsleep 4\nquery\n", ["-H", "0"])
        check("detects that the server closed the connection", "Connection lost" in out, out[-400:])
        check("reconnects and logs in again",
              "Reconnected" in out and "Logged in again as user1999" in out, out[-400:])
        check("checks orders first after reconnecting; the order is still active",
              re.search(r"Order \d+\s+event 1\s+active", out) is not None, out[-400:])
        check("can keep querying after reconnecting", "remaining 49 / " in out, out[-400:])

        out = run_client(port, "login 1998\nsleep 4\nquery\n", ["-H", "500"])
        check("with heartbeat on, the idle timeout does not close the connection",
              "Connection lost" not in out and "remaining" in out, out[-400:])
    finally:
        srv.stop()


class DropOrderProxy:
    """TCP proxy that closes the link whenever the client sends ORDER (opcode 0x05)."""

    def __init__(self, target_port):
        self.port = free_port()
        self.target = target_port
        self.lsock = socket.create_server(("127.0.0.1", self.port))
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            try:
                c, _ = self.lsock.accept()
            except OSError:
                return
            s = socket.create_connection(("127.0.0.1", self.target))
            threading.Thread(target=self._up, args=(c, s), daemon=True).start()
            threading.Thread(target=self._down, args=(c, s), daemon=True).start()

    def _up(self, c, s):
        buf = b""
        try:
            while data := c.recv(65536):
                buf += data
                while len(buf) >= 16:
                    size = 16 + int.from_bytes(buf[4:8], "big")
                    if buf[3] == 0x05:
                        raise OSError("drop ORDER")
                    if len(buf) < size:
                        break
                    s.sendall(buf[:size])
                    buf = buf[size:]
        except OSError:
            pass
        for x in (c, s):
            try:
                x.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            x.close()

    def _down(self, c, s):
        try:
            while data := s.recv(65536):
                c.sendall(data)
        except OSError:
            pass

    def close(self):
        self.lsock.close()


def test_robustness(server_path):
    print("[5] CLI input and reconnect edge cases")
    port = free_port()
    srv = Server(server_path, port)
    try:
        # Several lines arrive in one read() while stdin stays open.
        p = subprocess.Popen([CLIENT, "-p", str(port), "-H", "0"], stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        p.stdin.write(b"login 1997\nquery\norder\n")
        p.stdin.flush()
        out, end = b"", time.time() + 3
        while time.time() < end and b"remaining" not in out:
            if select.select([p.stdout], [], [], 0.2)[0]:
                chunk = os.read(p.stdout.fileno(), 65536)
                if not chunk:
                    break
                out += chunk
        early = b"remaining" in out   # seen while stdin was still open
        p.stdin.close()
        out += p.stdout.read()
        p.wait(timeout=10)
        check("piped lines run without waiting for stdin to close", early,
              out.decode(errors="replace")[-300:])

        # The server accepts the login but every ORDER drops the link.
        proxy = DropOrderProxy(port)
        try:
            t0 = time.time()
            out = run_client(proxy.port, "login 1996\norder\n", ["-H", "0", "-r", "2"], timeout=20)
        except subprocess.TimeoutExpired:
            out = "timed out (reconnect loop did not stop)"
        finally:
            proxy.close()
        check("reconnect retries instead of recursing when ORDER keeps failing",
              out.count("Connection lost") == 1 and
              out.count("Connection dropped again while checking orders") == 2, out[-400:])
        check("gives up after the retry limit", "Gave up after 2 reconnect attempts" in out
              and time.time() - t0 < 15, out[-300:])
    finally:
        srv.stop()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, help="use a server that is already running (do not start one)")
    ap.add_argument("--server", default=os.path.join(BUILD, "mock_server"),
                    help="server binary to start (default build/mock_server)")
    ap.add_argument("--clients", type=int, default=100)
    args = ap.parse_args()

    targets = ["build/stress_test", "build/client"]
    if not args.port:
        targets.append(os.path.relpath(args.server, ROOT))
    subprocess.run(["make", "-s", "-C", ROOT, *targets], check=True)

    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft < args.clients + 64:
        resource.setrlimit(resource.RLIMIT_NOFILE, (min(hard, 4096), hard))

    if args.port:
        port, srv = args.port, None
    else:
        port = free_port()
        srv = Server(args.server, port)
    print(f"Server: 127.0.0.1:{port} ({'external' if args.port else os.path.basename(args.server)})")
    try:
        test_stress(port, args.clients)
        test_abort()
        test_cli(port, args.clients)
    finally:
        if srv:
            srv.stop()
    if not args.port:
        test_reconnect(args.server)
        test_robustness(args.server)

    print(f"\n{passed} passed, {failed} failed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
