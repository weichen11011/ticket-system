# ticket-system — High-Concurrency High-Speed Rail Booking

A multi-process booking server written in C on Linux. It simulates the high-speed rail from Taipei to
Kaohsiung: 7 stations, 17 trains in each direction (34 in total), and 50 seats per train. One seat can be
sold to several passengers whose routes do not overlap. When thousands of accounts connect at once and
race for the same train, no seat is oversold and no seat is assigned twice.

- **Server**: a master process with prefork workers. Each worker uses epoll to handle up to 256
  non-blocking connections, with up to 64 workers.
- **IPC**: POSIX shared memory and a robust process-shared mutex hold the seats and orders. A POSIX message queue tells the
  order writer to append to the order log.
- **Protocol**: our own CTP v2 (16-byte header, body up to 4 KiB, CRC32). See
  [docs/protocol.md](docs/protocol.md).
- **Clients**: an interactive CLI, a GTK 3 desktop client and a pthread stress tester. All of them send
  heartbeats and reconnect automatically.

Results: when 1,000 connections book the same 50 seats at once, exactly 50 succeed and 950 get sold out.
One server can keep up to **16,384** logged-in connections open at the same time
(see [Test results and performance](#test-results-and-performance)).

## Architecture

```
+--------------------------+                  +------------------------------------+
| Client (A)               |   CTP v2 / TCP   | Server (B)                         |
| CLI / GUI / stress_test  | ---------------> | Master: signalfd, fork, respawn    |
+--------------------------+                  | Worker x N: epoll, 256 conns each  |
                                              | libnetutil (D): packets, CRC, login|
                                              +-----------------+------------------+
                                                                | ticket_*()
                                              +-----------------v------------------+
                                              | Shared memory (C)                  |
                                              | seat masks, order table, journal   |
                                              | Semaphore: wait 20 ms -> BUSY      |
                                              +-----------------+------------------+
                                                                | message queue
                                              +-----------------v------------------+
                                              | Order writer (C) -> orders.log     |
                                              +------------------------------------+
```

1. Before forking, the master creates the listen socket (127.0.0.1:9000) and the shared memory, then starts
   the order writer and N workers.
2. Each worker accepts connections with epoll (`EPOLLEXCLUSIVE`, so a new connection wakes only one worker)
   and uses D's connbuf to cut complete packets out of the byte stream.
3. dispatch checks the body format (`BAD_REQUEST`), then the login state (`AUTH_REQUIRED`), and then calls
   C's ticket functions.
4. Under the ticket lock, a ticket function finds a seat, creates the order and marks the legs in one step.
   After releasing the lock it notifies the message queue.
5. The order writer reads the journal in shared memory and appends each BOOK / CANCEL to `orders.log` in
   order, so file I/O never slows down a worker.

## Requirements

WSL2 Ubuntu (WSL1 has no POSIX message queues), gcc, make and python3.

The GTK client also needs GTK 3 (`sudo apt install libgtk-3-dev`). Without it, `make` still succeeds and
only skips the GUI.

## Build and test

```bash
make          # build build/libnetutil.so, server, client, stress_test; also gui when GTK 3 is found
make lib      # build only libnetutil.so
make gui      # build only the GTK client; fails with an install hint when GTK 3 is missing
make test     # run every acceptance test (see the table below)
make clean
```

All binaries and `libnetutil.so` go into `build/` and find each other through rpath, so
`LD_LIBRARY_PATH` is not needed.

`make test` runs, in order:

| Test | What it checks |
|---|---|
| `build/test_protocol` | C unit tests: encoding and decoding, CRC, partial packets, back-to-back packets, the send buffer, login (219 checks) |
| `tests/test_protocol.py` | Black-box protocol tests from an independent Python implementation, against `mock_server` (27 checks) |
| `tests/test_race_condition.py` | Runs `build/demo`: C's ticket rules, segment seats, order slot reuse, multi-process races and the order log |
| `tests/test_concurrency.py` | Stress tester and CLI acceptance: booking races, segment sales, reconnects, travel date (32 checks) |
| `tests/test_reliability.py` | Real-server acceptance: 1,000 logged-in connections, partial-packet timeout, worker respawn, clean shutdown and IPC cleanup |

To look for memory errors with sanitizers, first build everything with ASan / UBSan, then hand that
server to the integration tests:

```bash
make BUILD=build-asan CFLAGS='-O1 -g -fsanitize=address,undefined' LDLIBS='-fsanitize=address,undefined'
make BUILD=build-asan CFLAGS='-O1 -g -fsanitize=address,undefined' LDLIBS='-fsanitize=address,undefined' test
python3 tests/test_concurrency.py --server build-asan/server --clients 100
python3 tests/test_reliability.py --server build-asan/server --clients 100
```

The `test` on the second line only runs the C unit tests, `mock_server` and `demo` from the ASan build. The
Python integration tests start `build/server` by default, so pass `--server` to check the ASan server.

## Running

Start the server first, then connect a client from another terminal. The default port is 9000 everywhere.
Test accounts are `user0001`–`user2000` with passwords `pass0001`–`pass2000`.

```bash
./build/server -p 9000 -w 8 -v          # 8 workers; Ctrl+C shuts down cleanly and removes the IPC objects
./build/client -p 9000                  # interactive CLI; type help for the commands
./build/gui -p 9000                     # GTK client (needs make gui)
./build/stress_test -p 9000 -n 100      # 100 connections book a full-route seat on train 101 at once
```


```bash
python3 tests/test_concurrency.py --server build/server --clients 1000
python3 tests/test_reliability.py --server build/server --clients 1000   # needs ulimit -n 4096
```

## Test results and performance

Measured on WSL2 Ubuntu (16 cores, 16 GB), with client and server on the same machine over loopback.

| Item | Result |
|---|---|
| `make test` and the ASan / UBSan integration tests | All pass, no memory errors or leaks |
| Protocol tests against the real server | 26 / 26 |
| 1,000 connections BOOK the full route on one train at once | 50 OK, 950 SOLD_OUT, 0 seats left; p50 0.07 ms, p99 0.66 ms |
| 2,000 connections (every account) BOOK at once | 50 OK, 1,950 SOLD_OUT; p50 0.07 ms, p99 0.42 ms, about 32,000 responses / s |
| 2,000 connections send 10 QUERY each | All 20,000 succeed, about 230,000 responses / s, p99 2.1 ms |
| One account runs BOOK + CANCEL 20,000 times | All succeed; `orders.log` has all 40,000 lines |

### Maximum connections

Each worker takes up to 256 connections (`B_MAX_CONN`) and there are at most 64 workers (`B_MAX_WORKERS`),
so one server handles up to **64 × 256 = 16,384** connections; the default `-w 8` gives 2,048. We measured
this with a separate script in which every connection logs in and sends a HEARTBEAT every 4 seconds:

| Workers | Connections opened | Logged in and kept for 12 s | Server memory |
|---|---|---|---|
| 8 | 2,048 | 2,048 | 33 MB |
| 8 | 2,100 | 2,048 (the other 52 wait in the backlog) | 32 MB |
| 64 | 16,384 | 16,384 | 243 MB |
| 64 | 16,500 | 16,384 (the other 116 wait in the backlog) | 242 MB |

- 16,384 connections booking the same train at once: every one answered within 0.15 s, 50 OK, no overselling.
- Connections beyond the limit are not refused and do not get BUSY. They wait in the listen backlog (2,048)
  and are accepted when a slot frees up; connections already open are not affected.
- There are only 2,000 test accounts, but one account can log in on several connections at once, so all
  16,384 can log in. `stress_test` uses one account per connection, so it goes up to 2,000.

## Team

| Member | Responsibility | Directories |
|---|---|---|
| A | CLI client, GTK client, stress tester, latency and throughput, heartbeat and auto-reconnect | `client/` |
| B | Master / worker, epoll event loop, timeout sweep, respawn and shutdown, admin snapshots | `server/`, `tools/` |
| C | Shared memory, ticket lock, ticket rules, message queue and order writer | `service/` |
| D | CTP protocol, CRC32, receive/send buffer state machine, login and sessions, socket helpers, logging, Makefile | `lib/`, `include/` |

## Clients and stress testing (A)

| File | Contents |
|---|---|
| `client/client.c` | Interactive CLI |
| `client/gui.c` | GTK 3 desktop client; all socket I/O runs on a network thread, so the window never freezes |
| `client/rail.h` | Station parsing and time, date and seat formatting shared by the CLI, GUI and stress tester |
| `client/stress_test.c` | pthread stress tester, one thread per connection |
| `client/benchmark.c`, `benchmark.h` | Result classes, p50 / p95 / p99 latency (monotonic clock), throughput, CSV export |
| `tests/test_concurrency.py` | Acceptance tests for the stress tester and the CLI, run by `make test` |

### CLI

```bash
./build/client [-h host] [-p port] [-u user -w pass] [-t io_ms] [-H heartbeat_ms] [-r max_retry] [-v]
```

Stations can be given by English name or by number 1–7. Odd-numbered trains run south (Taipei → Kaohsiung),
even-numbered trains run north.

| Command | Description |
|---|---|
| `login <user> <password>`, `login <number>` | Log in; `login 1` means `user0001` / `pass0001`. After logging in it sends `TRAINS date=0` to learn the travel date |
| `trains <from> <to>` | List every train on the route with departure, arrival and seats left; next-day arrivals show as `01:00+1` |
| `query <train> <from> <to>` | Seats left on one train for one route |
| `book <train> <from> <to> [1-9] [window\|aisle]` | Book seats, all or none, e.g. `book 101 Taipei Taichung 2 window`; prints each order, car and seat |
| `order` | List your orders on every date (route, seat, state) |
| `cancel <order ID>` | Cancel an order |
| `logout`, `hb`, `reconnect` | Log out, send a heartbeat now, reconnect by hand |
| `sleep <seconds>`, `quit` | Wait (heartbeats continue; for tests), exit |

### GUI

```bash
./build/gui [-h host] [-p port] [-u user] [-w password]
```

The account fields are prefilled with `user0001` / `pass0001`; press Log in. Pick the departure and arrival
stations (⇄ swaps between south and north) to list the trains with departure, arrival and seats left.
Select a train and press "Book selected train", or double-click it. The booked car and seat appear under
"Your ticket", and orders can be cancelled from "My orders". "Live update" refreshes the seats left every
second without disturbing scrolling or selection.

### Travel date

Clients do not hard-code a date. After logging in they send `TRAINS date=0` to get the date the server is
selling, and use it for every QUERY and BOOK. When the server is restarted with another date (`-d`), clients
fetch it again after reconnecting, and they also recheck it when they get `NOT_FOUND`. A BOOK is never
resent on the new date by itself; the user confirms and books again.

### Reliability

The CLI and the GUI follow the same rules:

- When idle, send a HEARTBEAT every 5 seconds (the server closes connections idle for 15 seconds).
- After a disconnect, reconnect after 1, 2 and 4 seconds, log in again and **check ORDER first**. A BOOK is
  never resent automatically, so a ticket is never bought twice.
- A request that fails while reconnecting only closes the connection and leaves it to the reconnect loop;
  reconnects never recurse.
- When commands are piped in or several lines are pasted at once, every line runs immediately.

### Stress tester

```bash
./build/stress_test [-h host] [-p port] [-n N] [-u first_user] [-T train] [-R routes] [-d date]
                   [-m book|query] [-k K] [-o latency.csv] [-v]
```

- Every connection books the same train (`-T`, default 101). `-R` sets the routes, default `1-7` (the full
  line). With several routes such as `-R 1-4,4-7`, connection i uses route i % (number of routes). This
  checks segment sales: the 50 seats can be sold to 50 passengers for 1→4 and 50 for 4→7 at the same time.
- Before starting it gets the travel date with `TRAINS date=0` (or takes `-d`). Afterwards it opens a new
  connection and QUERYs the full route and each route to check the seats left.
- All threads log in and wait at a gate, then send BOOK together. If any login fails the round is aborted,
  so the gate never hangs.
- Each thread has a 256 KB stack and the file descriptor limit is raised automatically, so it can open well
  over 1,000 connections.
- `-m query` only queries without booking, to measure throughput; `-o` writes each request's latency to CSV.

## Server and process management (B)

| File | Contents |
|---|---|
| `server/server.c` | Command-line options, creating the listen socket |
| `server/process_manager.c` | Master: set up IPC, start the order writer and workers, signalfd, respawn and shutdown |
| `server/worker.c` | Worker: epoll event loop, accepting connections, non-blocking I/O, finishing replies before closing on shutdown |
| `server/timer.c` | The three timeouts: partial packet, idle and stalled write |
| `server/dispatch.c` | Parse requests, check login, call C's ticket functions, map status codes and encode replies |
| `server/admin.c`, `tools/ticket-admin.py` | Publish read-only snapshots every second; view stock, connections and orders from another terminal |
| `tests/test_reliability.py` | Reliability acceptance against the real server, run by `make test` |

```bash
./build/server [-p port] [-w workers] [-t partial_ms] [-i idle_ms] [-s write_ms] [-b ip]
               [-a accounts] [-o orders.log] [-c] [-m admin_dir] [-d YYYYMMDD] [-v]
```

| Option | Default | Description |
|---|---|---|
| `-p` | 9000 | Listen port |
| `-w` | 8 | Number of workers, 1–64; each worker takes up to 256 connections |
| `-t` / `-i` / `-s` | 3000 / 15000 / 5000 | Partial-packet, idle and stalled-write timeouts (ms) |
| `-b` | 127.0.0.1 | Listen address; CTP is plain text, so use `0.0.0.0` for a demo across machines only on a trusted network |
| `-d` | 20261224 | Sale date |
| `-o` | `orders.log` | Order log; replayed at startup, so orders survive a restart |
| `-c` | off | Clear the order log and start with no orders (tests and demos) |
| `-a` | built-in | Account file: one `name password` per line; the password may be a salted hash from `build/hashpw` |
| `-L` | 30000 | After 5 failed logins in a row, lock that account for this many ms; `0` turns the limit off |
| `-m` | off | Admin snapshot directory (must not exist yet), read with `tools/ticket-admin.py` |

- **Spreading connections**: the listen socket is registered with `EPOLLEXCLUSIVE`, and each wake-up accepts
  at most 16 connections. A worker with 256 connections removes the listen socket from its epoll so other
  workers take new ones, and adds it back when a slot frees up.
- **Timeouts**: `epoll_wait` wakes every 250 ms; once a second the worker checks the three timeouts and logs
  `active=N`.
- **Respawn**: when a worker exits, the master first probes the shared lock for 100 ms to make sure the
  dead worker was not holding it, and only then forks a new one.
- **Shutdown**: on SIGINT or SIGTERM, workers finish sending their replies before closing connections; the
  master stops the order writer and removes the shared memory and message queue.

See [README-B.md](README-B.md) for how to use the admin snapshots and what each field means.

## Ticket and IPC module (C)

This module keeps the ticket state shared across workers: segment seat stock, transaction locking, stock
consistency and the order log. It lives in `service/` and gives the server workers an interface to call.

| **Module** | **Contents** | **Main users** |
| --- | --- | --- |
| IPC | Creating, managing and cleaning up POSIX shared memory, the ticket lock and the message queue | B, C |
| Ticket | Train schedule, segment seat stock, automatic seat assignment and per-account order state | B, C |
| Transaction | TRAINS / QUERY / BOOK / CANCEL / ORDER transactions and consistency | B |
| Order Writer | Receives notifications, reads the journal and writes order events to a file | C |

### IPC design

- **POSIX shared memory**: every worker shares the seat stock, order state and transaction records.
- **Robust mutex**: one process-shared `pthread_mutex_t` with `PTHREAD_MUTEX_ROBUST` guards the critical
  section of every ticket transaction, so there are no race conditions. If a process dies holding it, the
  next one to lock it gets `EOWNERDEAD` and repairs the state (see "When a process dies holding the lock").
- **POSIX message queue**: carries non-blocking notifications; the order writer writes the file
  asynchronously.
- **Shared memory journal**: stores transaction events, so none are lost when the message queue is full.
- **Lock timeout**: `pthread_mutex_timedlock()` waits at most 20 ms for the lock and returns `BUSY` on timeout.

### Trains and seats

| **Item** | **Specification** |
| --- | --- |
| Stations | Taipei, Taoyuan, Hsinchu, Taichung, Chiayi, Tainan, Kaohsiung |
| Legs | 6 |
| Southbound trains | 101–133 (odd numbers) |
| Northbound trains | 102–134 (even numbers) |
| Trains | 17 per direction, 34 in total |
| Departures | 06:00–22:00, one per hour |
| Time per leg | 30 minutes |
| Seats per train | 50 |
| Seat layout | Rows 1–12 A, B, C, D; row 13 A, B |
| Default sale date | 20261224 |
| Car and class | Car 1, standard class |

The timetable is computed from the train number, direction and station number. Arrivals after midnight are
written as more than 1440 minutes.

Only one sale date is supported at a time; the server master sets it at startup (`-d`).

### Segment seat stock (bitmask)

Each seat stores a 6-bit leg occupancy mask in one `uint8_t`. With 34 trains of 50 seats, the masks take
1,700 bytes.

| **Bit** | **Leg** |
| --- | --- |
| Bit 0 | Taipei–Taoyuan |
| Bit 1 | Taoyuan–Hsinchu |
| Bit 2 | Hsinchu–Taichung |
| Bit 3 | Taichung–Chiayi |
| Bit 4 | Chiayi–Tainan |
| Bit 5 | Tainan–Kaohsiung |

Southbound and northbound trains compute the leg mask the same way.

- **Check a seat**: `(seat_mask & legs) == 0`
- **Book**: `seat_mask |= legs`
- **Cancel**: `seat_mask &= ~legs`

The server assigns the first seat that fits, and one seat can be sold for different routes that do not
overlap. For example, Taipei–Taichung and Taichung–Kaohsiung can share a seat, but Taipei–Taichung and
Hsinchu–Chiayi cannot.

### Transactions and consistency

| **Operation** | **Description** |
| --- | --- |
| TRAINS | Trains, times and seats left on a route for a given date and direction |
| QUERY | Bookable seats for a given date, train and route |
| BOOK | Checks the date, train, route, the account's orders and the seat stock, then assigns 1–9 seats (preferred ones first), all or none |
| CANCEL | Checks the order's owner and state, then frees its legs |
| ORDER | The account's order history, including cancelled orders, newest 204 at most |

Ticket transactions guard the shared state with the ticket lock and keep these rules:

- Each leg of each train carries at most 50 passengers.
- No seat has two active orders whose legs overlap.
- One seat can be used by passengers on different routes.
- An account holds at most one active order per train per day.
- Users cannot cancel another account's orders.
- An order cannot be cancelled twice or free its seat twice.
- Finding a seat, creating the order and marking the legs happen in the same critical section.
- Cancelling an order frees only that order's legs and does not affect other passengers.
- A date or train that does not exist returns `NOT_FOUND`.
- An invalid route or wrong direction returns `INVALID_ROUTE`.
- Business class returns `NOT_SUPPORTED`. One BOOK takes 1–9 seats, all or none, and `seat_pref` picks window
  (A, D) or aisle (B, C) seats first.
- A lock wait that times out returns `BUSY`.

### Order table and journal capacity

| **Item** | **Capacity** | **Notes** |
| --- | --- | --- |
| Order table | 16,384 slots (`ORDER_SLOTS`) | After one full pass, slots of cancelled orders are reused, oldest records first |
| Journal | 32,768 events (`EVENT_RING`) | Ring buffer; an event can be overwritten only after the order writer has written it |

Every active order holds at least one seat × leg of its own, so at most 34 × 50 × 6 = 10,200 orders are
active at once. The order table is larger than that (checked with `_Static_assert`), so a cancelled slot can
always be found for reuse. Active orders are never overwritten, and there is no limit on how many times
tickets can be booked and cancelled.

- Order IDs come from a separate counter, not from the slot index. Until slots are reused, order N sits in
  slot N - 1, so CANCEL finds it directly.
- ORDER and the admin snapshots pick orders newest first by order ID (`orders_newest()`), unaffected by slot
  reuse.
- BOOK does not scan the order table: `shared->booked[account][train]` counts each account's active orders
  per train (4,097 × 34 bytes, about 136 KB). BOOK and CANCEL keep it in step, replay rebuilds it, and lock
  recovery recomputes it from the orders. `make bench` measures one BOOK (GitHub Actions runner, same
  machine for both columns):

  | Order table | Scanning (before) | Index |
  |---|---|---|
  | Near empty | 0.99 µs | 0.95 µs |
  | 16,383 of 16,384 slots used | 6.46 µs | 0.83 µs |

  Both columns include the message-queue notification (`mq_send()`), which is most of the remaining time.
- When the order writer falls a full journal behind, BOOK and CANCEL return `BUSY` instead of overwriting
  events not yet written to the file.

### Order log

Each successful BOOK and CANCEL records its event in the shared memory journal inside the critical section
and notifies the order writer through the POSIX message queue.

The order writer runs as a separate process. It reads the journal itself and writes the records to
`orders.log` outside the critical section, so file I/O has little effect on the workers.

Each record contains:

- Type (BOOK / CANCEL)
- Order ID
- Account ID
- Travel date
- Train
- Departure and arrival stations
- Car, row and seat
- For a BOOK of several seats, `k/n` (seat k of n). Replay applies the n lines only together, so a crash can
  never restore half of one; the writer never splits them across two writes

Even when the message queue is full, the order writer still finds the unwritten records in the journal.

Shared memory holds the live ticket state while the server runs; the order writer records the order events.
The writer appends to `orders.log` and calls `fdatasync()` after each batch of up to 256 records. Workers
answer OK without waiting for the disk: if the server processes die, the records already in shared memory
are written by the writer. If the whole machine loses power, the last batch can be lost.

#### Replay at startup

After creating shared memory and before starting any worker, the master takes an exclusive `flock` on
`orders.log` (a second server on the same file refuses to start) and replays it, restoring seats, orders
and the next order ID. `-c` empties the file instead.

| Situation | What replay does |
|---|---|
| The last line is half written (no newline) | Cuts the file back to the last complete line and starts |
| A broken line in the middle | Refuses to start and prints `orders.log:<line>: <reason>`; the file is not changed |
| The same event appears twice (a writer wrote a batch again) | Applied once, by order ID and type |
| Lines for another sale date | Seats are not restored, but their order IDs count, so new IDs never repeat |
| A multi-seat BOOK with some of its `k/n` lines missing | Dropped; at the end of the file it is also cut off |
| A BOOK that overlaps an active order or gives an account a second active order on one train, a CANCEL without its BOOK, or one that does not match it | Refuses to start |

After replay the master rebuilds the seat map from the active orders and refuses to start if two active
orders overlap. Account IDs are the line numbers of the `-a` account file, so only append accounts to it:
reordering it would hand existing orders to other accounts. `tests/test_journal.py` tests each case.

#### When the master dies

Workers ask the kernel for `SIGTERM` when the master dies (`PR_SET_PDEATHSIG`) and go through the normal
drain: they close the listen socket at once, stop reading requests and send the replies already queued.
The writer notices it has been orphaned, writes every event left in shared memory, and exits once no new
event has arrived for 300 ms, which releases the journal lock. A new master removes the shared memory and
queue names of masters that no longer run, and waits up to 3 s for the journal lock, so after `kill -9`
of the master a new server can start on the same port straight away with every order
(`tests/test_recovery.py`).

#### When the writer dies

The master starts a new writer. Unwritten events are still in shared memory, and the new writer continues
from `event_done`, the last batch the old one finished. A batch the old writer wrote but did not mark done
is written again, and replay applies it once. Before the restart the master cuts a half-written last line.
More than 5 writer deaths within 10 s stop the service.

#### When a process dies holding the lock

BOOK and CANCEL fill an undo record in shared memory before they change anything: the order counters, the
event count and a copy of every order slot they are about to write. If the lock owner dies with the record
active, the next process to lock gets `EOWNERDEAD`, restores what was saved, rebuilds the seat map from the
active orders and marks the mutex consistent, then carries on. A transaction that had already finished is
kept. Either way the client never got OK for a rolled-back one, and after reconnecting it checks ORDER
first, so both outcomes are correct. The master no longer stops the service when a worker dies; it only
stops if the lock cannot be recovered. `tests/demo.c` kills the lock owner after every step of BOOK and
CANCEL and checks seats, orders and order IDs each time.

### Acceptance checks

- 50 accounts book the full route on one train; all succeed and the 51st gets `SOLD_OUT`.
- 50 people book Taipei–Taichung and 50 book Taichung–Kaohsiung; all 100 orders succeed.
- Once every segment seat is sold, a full-route booking gets `SOLD_OUT`.
- Partly overlapping routes are never given the same seat.
- Both southbound and northbound trains can be booked; the wrong direction gets `INVALID_ROUTE`.
- Seats are assigned in order: the first is 1A, the 49th and 50th are 13A and 13B.
- The same account booking the same train on the same day again gets `ALREADY_BOOKED`.
- The same account can book different trains.
- Cancelling an order frees its legs, which can then be booked again.
- Cancelling an order twice does not free the seat twice.
- Only the owner can cancel an order.
- After one account books and cancels 205 times, its order history can still be queried.
- After more bookings and cancellations than the order table holds, booking still works, active orders are
  not overwritten, and ORDER lists newest first.
- When the journal is full, BOOK and CANCEL return `BUSY` and change no state.
- A date that is not on sale returns `NOT_FOUND`.
- Business class returns `NOT_SUPPORTED`. One BOOK takes 1–9 seats, all or none, and `seat_pref` picks window
  (A, D) or aisle (B, C) seats first.
- Train 101 departs at 06:00 and arrives at 09:00.
- Train 133 reaches its last station at minute 1500 (01:00 the next day).
- Several processes booking segments at once never oversell any leg.
- A lock wait that times out returns `BUSY`.
- The message queue and the journal work with the order writer to write every order to the log.
- A clean shutdown removes the IPC objects.

Test programs:

| **File** | **Purpose** |
| --- | --- |
| `tests/demo.c` | Ticket functions, segment seats, order slot reuse and multi-process races |
| `tests/test_race_condition.py` | Automated run and order log integrity check |

## libnetutil module (D)

| Header | Contents | Main users |
|---|---|---|
| `protocol.h` | Header and body encoding and decoding, CRC32, opcodes and status codes | All |
| `connbuf.h` | Non-blocking receive state machine (partial and back-to-back packets), send buffer, partial-packet timer | B |
| `security.h` | Credential checks, `session_t`, authorization, client login flow | A, B |
| `netutil.h` | listen / connect (with timeout), full send and receive, `ctp_call()`, monotonic clock | A, B |
| `logger.h` | One line per entry, with role, PID and request ID | All |

The protocol specification (packet format, each opcode's body, status codes and the order of error checks)
is in [docs/protocol.md](docs/protocol.md). `docs/ctp.lua` is a Wireshark dissector; its usage is in the
last section of the specification.

`tests/mock_server.c` is a single-process epoll reference server built from the same specification. It shows
how connbuf fits into an event loop, and lets `make test` check the protocol without starting the real
server. `tests/test_protocol.py` is a separate CTP implementation in Python that can test the mock or the
real server:

```bash
./build/mock_server -p 9000 -v                # in another terminal
python3 tests/test_protocol.py --port 9000    # the real server's port works too
```

### Login protection

- **Failed logins**: five in a row lock the account for `-L` ms (30 s by default), not forever. The counts
  live in shared memory created before the workers fork, so trying another connection or worker does not
  help. A successful login resets the count. While locked, LOGIN answers `AUTH_FAIL` even for the right
  password, so the protocol is unchanged.
- **Password hashes**: `build/hashpw < accounts.txt > accounts.hashed` replaces each password with a
  SHA-512 crypt hash with a 16-character random salt (`$6$rounds=5000$...`), keeping the line order, because
  account IDs are line numbers. Plain lines still load, with a warning in the log. A login with an unknown
  name still checks one hash, so the reply time does not reveal which names exist.
- **Cost**: the hash check runs on the worker's event loop. Measured on a GitHub Actions runner
  (`build/hashpw -b -r N`, `tests/test_login.py`):

  | Rounds | One check | 1,000 logins at once, 8 workers |
  |---|---|---|
  | plain password | — | 20 ms |
  | 1,000 | 0.26 ms | — |
  | 5,000 (default) | 1.29 ms | 593 ms |
  | 20,000 | 5.15 ms | — |

  The built-in test accounts are not hashed, so the 1,000- and 2,000-connection tests are unchanged.
  Use `build/hashpw -r N` for a different strength.

## Git workflow

Everyone works on a branch. `main` only takes changes through pull requests, and each needs approval from
one teammate.
