#!/usr/bin/env python3
"""B integration checks; Linux /proc and D's protocol test helper required."""
import struct
import argparse, os, re, resource, signal, socket, subprocess, tempfile, time
from pathlib import Path
from test_protocol import Conn, OP, ST, packet, login_body, u32, book_body, query_body, trains_body, parse_trains, parse_book, parse_orders

def children(pid):
    return set(map(int, Path(f'/proc/{pid}/task/{pid}/children').read_text().split()))

def eventually(fn, seconds=5):
    until=time.monotonic()+seconds
    while time.monotonic()<until:
        value=fn()
        if value: return value
        time.sleep(.05)
    raise AssertionError('condition timeout')

def check_rail(exe, port, directory, options, date):
    admin = Path(directory) / 'rail-admin'
    with tempfile.TemporaryFile(mode='w+') as log:
        proc = subprocess.Popen([exe, '-p', str(port), '-w', '2', '-m', str(admin),
                                 '-o', str(Path(directory) / 'rail.log'), *options],
                                stdout=log, stderr=log)
        try:
            eventually(lambda: (admin / 'server.tsv').exists())
            peer = Conn('127.0.0.1', port)
            try:
                def check(op, body, status, reply):
                    got, st, payload = peer.call(OP[op], 42, body)
                    assert (got, st) == (OP[reply], ST[status]), (op, got, st)
                    return payload
                check('HEARTBEAT', bytes(4096), 'BAD_REQUEST', 'ERROR')
                check('HEARTBEAT', b'', 'OK', 'RESPONSE')
                check('QUERY', u32(1), 'BAD_REQUEST', 'ERROR')
                check('BOOK', book_body(0, 101, 1, 7), 'BAD_REQUEST', 'ERROR')
                check('TRAINS', trains_body(0, 1, 7), 'AUTH_REQUIRED', 'ERROR')
                check('LOGIN', login_body('user0001', 'pass0001'), 'OK', 'RESPONSE')
                check('QUERY', query_body(0, 101, 1, 7), 'BAD_REQUEST', 'ERROR')
                check('BOOK', book_body(date, 101, 1, 7, qty=0), 'BAD_REQUEST', 'ERROR')
                check('TRAINS', trains_body(date - 1, 0, 0), 'NOT_FOUND', 'RESPONSE')
                check('TRAINS', trains_body(0, 0, 7), 'INVALID_ROUTE', 'RESPONSE')
                check('QUERY', query_body(date, 0, 1, 7), 'NOT_FOUND', 'RESPONSE')
                check('BOOK', book_body(date, 101, 7, 1, cls=2), 'INVALID_ROUTE', 'RESPONSE')
                check('BOOK', book_body(date, 101, 1, 7, cls=2), 'NOT_SUPPORTED', 'RESPONSE')
                check('QUERY', query_body(date, 101, 1, 7, cls=2), 'NOT_SUPPORTED', 'RESPONSE')
                cli = ['python3', 'tools/ticket-admin.py', '--directory', str(admin)]
                def display(command):
                    return subprocess.check_output([*cli, command], text=True)
                for train, frm, to in [(101, 1, 4), (102, 7, 4)]:
                    dates, trains = parse_trains(check('TRAINS', trains_body(0, frm, to), 'OK', 'RESPONSE'))
                    assert dates == (date, date, date)
                    assert [r[0] for r in trains] == list(range(train, train + 34, 2))
                    assert all(r[3:] == (50, 0) for r in trains)
                    body = book_body(date, train, frm, to)
                    left, seats = parse_book(check('BOOK', body, 'OK', 'RESPONSE'))
                    assert left == 49 and len(seats) == 1
                    oid, seat = seats[0]
                    assert seat == (1, 1, 'A', 1)
                    check('BOOK', body, 'ALREADY_BOOKED', 'RESPONSE')
                    query = query_body(date, train, frm, to)
                    assert struct.unpack('!III', check('QUERY', query, 'OK', 'RESPONSE')) == (train, 49, 50)
                    for order_date in (0, date):
                        items = parse_orders(check('ORDER', u32(order_date), 'OK', 'RESPONSE'))
                        item = next(item for item in items if item['id'] == oid)
                        assert (item['date'], item['train'], item['frm'], item['to'], item['seat'], item['state']) == (date, train, frm, to, seat, 1)
                    assert parse_orders(check('ORDER', u32(date - 1), 'OK', 'RESPONSE')) == []
                    legs = [49 if min(frm,to) <= i < max(frm,to) else 50 for i in range(1,7)]
                    def inventory_line(values):
                        return '\t'.join(map(str, [train, *values]))
                    eventually(lambda: inventory_line(legs) in display('status').splitlines())
                    assert struct.unpack('!II', check('CANCEL', u32(oid), 'OK', 'RESPONSE')) == (oid, 50)
                    eventually(lambda: inventory_line([50]*6) in display('status').splitlines())
                    items = parse_orders(check('ORDER', u32(0), 'OK', 'RESPONSE'))
                    assert next(item for item in items if item['id'] == oid)['state'] == 2
                    assert '已取消' in display('orders')
                    _, again = parse_book(check('BOOK', body, 'OK', 'RESPONSE'))
                    assert again[0][1] == seat
                    check('CANCEL', u32(again[0][0]), 'OK', 'RESPONSE')
                peer.send(packet(OP['HEARTBEAT'], 43, version=1))
                assert peer.recv_packet()[:3] == (OP['ERROR'], 43, ST['BAD_VERSION'])
                assert peer.is_closed()
            finally:
                peer.close()
        finally:
            proc.send_signal(signal.SIGTERM)
            proc.wait(timeout=12)
        assert proc.returncode == 0
    print('PASS rail validation, date, segment inventory, bookings, order history and v1 close', date)

def main():
    ap=argparse.ArgumentParser(); ap.add_argument('--server',default='build/server'); ap.add_argument('--clients',type=int,default=1000, help='正式驗收預設 1000；可用 100 除錯'); a=ap.parse_args()
    if not 1 <= a.clients <= 1000: ap.error("--clients must be 1..1000")
    soft, _ = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft != resource.RLIM_INFINITY and soft < a.clients + 32:
        ap.error(f"file descriptor limit {soft} too low; run ulimit -n 4096 first")
    exe=str(Path(a.server).resolve()); h='127.0.0.1'; port=0
    with socket.socket() as s: s.bind((h,0)); port=s.getsockname()[1]
    with tempfile.TemporaryDirectory() as d:
        for invalid in ('20261332', '20260229', '+0261224', '2026122'):
            result = subprocess.run([exe, '-d', invalid], capture_output=True, timeout=3)
            assert result.returncode == 2 and b'usage:' in result.stderr
        check_rail(exe, port, d, [], 20261224)
        check_rail(exe, port, d, ['-d', '20261231'], 20261231)
        log=Path(d)/'server.log'
        with log.open('w') as out:
            p=subprocess.Popen([exe,'-p',str(port),'-w','8','-t','1000','-i','60000','-o',str(Path(d)/'orders.log')],stdout=out,stderr=out,start_new_session=True)
            conns=[]
            try:
                eventually(lambda: 'READY ' in log.read_text() or (p.poll() is not None and (_ for _ in ()).throw(RuntimeError(log.read_text()))))
                eventually(lambda: children(p.pid) if len(children(p.pid))==9 else None)
                for i in range(1,a.clients+1):
                    c=Conn(h,port,timeout=10); conns.append(c)
                    _,st,_=c.call(OP['LOGIN'],1,login_body(f'user{i:04}',f'pass{i:04}')); assert st==ST['OK'],st
                # While all sockets remain open, gather the latest active count from each worker.
                def active_snapshot():
                    active = {}
                    for slot, pid, count in re.findall(r'\[worker-(\d+) pid=(\d+)\].*?\bactive=(\d+)\b', log.read_text()):
                        active[int(pid)] = (int(slot), int(count))
                    if len(active) == 8 and sum(count for _, count in active.values()) == a.clients:
                        return active
                    return None
                active = eventually(active_snapshot, seconds=8)
                assert all(count <= 256 for _, count in active.values()), active
                print(f'PASS {len(conns)} logged-in connections across 8 workers')
                for pid, (slot, count) in sorted(active.items(), key=lambda item: item[1][0]):
                    print(f'  worker-{slot} PID={pid} active={count}')
                print(f'  total active={sum(count for _, count in active.values())}')
                for c in conns: c.send(packet(OP['BOOK'],2,book_body(20261224,101,1,7)))
                counts={}
                for c in conns:
                    _,req,st,_=c.recv_packet(); assert req==2; counts[st]=counts.get(st,0)+1
                expected={ST['OK']:min(a.clients,50)}
                if a.clients>50: expected[ST['SOLD_OUT']]=a.clients-50
                assert counts==expected,counts
                print('PASS BOOK counts',counts)
                print(f'  expected remaining={50-min(a.clients,50)}')
                _, st, payload = conns[0].call(OP['QUERY'], 9, query_body(20261224,101,1,7))
                assert st == ST['OK'] and struct.unpack('!III', payload) == (101, 50-min(a.clients,50), 50), (st, payload)
                print('PASS final inventory')
                # A fresh train: the two disjoint groups can use the same 50 seats.
                if a.clients >= 100:
                    for i, peer in enumerate(conns[:100]):
                        frm, to = (1, 4) if i < 50 else (4, 7)
                        peer.send(packet(OP['BOOK'], 10, book_body(20261224, 103, frm, to)))
                    for peer in conns[:100]:
                        assert peer.recv_packet()[:3] == (OP['RESPONSE'], 10, ST['OK'])
                    # This account has no active order on train 103.
                    extra = Conn(h, port)
                    try:
                        assert extra.call(OP['LOGIN'], 11, login_body('user1500','pass1500'))[1] == ST['OK']
                        assert extra.call(OP['BOOK'], 12, book_body(20261224,103,1,7))[1:] == (ST['SOLD_OUT'], u32(0))
                    finally:
                        extra.close()
                    print('PASS 100 disjoint bookings, full route sold out')
                half=Conn(h,port); half.send(packet(OP['HEARTBEAT'],3)[:7]); assert half.is_closed(wait=4); half.close()
                _,st,_=conns[0].call(OP['HEARTBEAT'],4); assert st==ST['OK']; print('PASS partial timeout / healthy peer')
                # All clients closed before kill: demonstrate idle-worker respawn, not lock-owner crash.
                for c in conns:c.close()
                conns.clear(); time.sleep(.25)
                match=re.search(r'worker slot=1 pid=(\d+)',log.read_text()); assert match
                old=int(match.group(1)); os.kill(old,signal.SIGKILL)
                eventually(lambda: len(children(p.pid))==9 and old not in children(p.pid)); print('PASS worker respawn')
                c=Conn(h,port)
                assert c.call(OP['LOGIN'], 7, login_body('user1500','pass1500'))[1] == ST['OK']
                assert c.call(OP['BOOK'], 8, book_body(20261224,105,1,7))[1] == ST['OK']
                c.close()
                p.send_signal(signal.SIGINT); assert p.wait(timeout=12)==0
                assert not Path(f'/dev/shm/ticket_shm_{p.pid}').exists(); assert not Path(f'/dev/mqueue/ticket_mq_{p.pid}').exists(); print('PASS graceful shutdown and IPC cleanup')
                p=subprocess.Popen([exe,'-p',str(port),'-w','2','-o',str(Path(d)/'orders.log')],stdout=out,stderr=out,start_new_session=True)
                def probe():
                    try:
                        c=Conn(h,port); _,st,_=c.call(OP['HEARTBEAT'],8); c.close(); return st==ST['OK']
                    except (OSError,ConnectionError):return False
                eventually(probe); p.send_signal(signal.SIGINT); assert p.wait(timeout=12)==0; print('PASS restart')
            finally:
                for c in conns:c.close()
                if p.poll() is None:
                    p.send_signal(signal.SIGTERM)
                    try:p.wait(timeout=12)
                    except subprocess.TimeoutExpired:os.killpg(p.pid,signal.SIGKILL);p.wait()
                print(log.read_text()[-3500:])
if __name__=='__main__':main()
