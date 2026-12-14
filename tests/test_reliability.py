#!/usr/bin/env python3
"""B integration checks; Linux /proc and D's protocol test helper required."""
import argparse, os, re, resource, signal, socket, subprocess, tempfile, time
from pathlib import Path
from test_protocol import Conn, OP, ST, packet, login_body, u32

def children(pid):
    return set(map(int, Path(f'/proc/{pid}/task/{pid}/children').read_text().split()))

def eventually(fn, seconds=5):
    until=time.monotonic()+seconds
    while time.monotonic()<until:
        value=fn()
        if value: return value
        time.sleep(.05)
    raise AssertionError('condition timeout')

def main():
    ap=argparse.ArgumentParser(); ap.add_argument('--server',default='build/server'); ap.add_argument('--clients',type=int,default=1000, help='正式驗收預設 1000；可用 100 除錯'); a=ap.parse_args()
    if not 1 <= a.clients <= 1000: ap.error("--clients must be 1..1000")
    soft, _ = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft != resource.RLIM_INFINITY and soft < a.clients + 32:
        ap.error(f"file descriptor limit {soft} too low; run ulimit -n 4096 first")
    exe=str(Path(a.server).resolve()); h='127.0.0.1'; port=0
    with socket.socket() as s: s.bind((h,0)); port=s.getsockname()[1]
    with tempfile.TemporaryDirectory() as d:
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
                for c in conns: c.send(packet(OP['BOOK'],2,u32(1)))
                counts={}
                for c in conns:
                    _,req,st,_=c.recv_packet(); assert req==2; counts[st]=counts.get(st,0)+1
                expected={ST['OK']:min(a.clients,50)}
                if a.clients>50: expected[ST['SOLD_OUT']]=a.clients-50
                assert counts==expected,counts
                print('PASS BOOK counts',counts)
                print(f'  expected remaining={50-min(a.clients,50)}')
                _, st, payload = conns[0].call(OP['QUERY'], 9, u32(1))
                import struct
                assert st == ST['OK'] and struct.unpack('!III', payload) == (1, 50-min(a.clients,50), 50), (st, payload)
                print('PASS final inventory')
                half=Conn(h,port); half.send(packet(OP['HEARTBEAT'],3)[:7]); assert half.is_closed(wait=4); half.close()
                _,st,_=conns[0].call(OP['HEARTBEAT'],4); assert st==ST['OK']; print('PASS partial timeout / healthy peer')
                # All clients closed before kill: demonstrate idle-worker respawn, not lock-owner crash.
                for c in conns:c.close()
                conns.clear(); time.sleep(.25)
                match=re.search(r'worker slot=1 pid=(\d+)',log.read_text()); assert match
                old=int(match.group(1)); os.kill(old,signal.SIGKILL)
                eventually(lambda: len(children(p.pid))==9 and old not in children(p.pid)); print('PASS worker respawn')
                c=Conn(h,port); _,st,_=c.call(OP['HEARTBEAT'],7); assert st==ST['OK']; c.close()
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
