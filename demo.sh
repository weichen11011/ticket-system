#!/usr/bin/env bash
# demo.sh — 一行指令啟動 Server 與 GTK 版 Client，用來展示系統
#
#   ./demo.sh start   啟動 Server（127.0.0.1:9000）與 GUI；關掉 GUI 視窗時自動關閉 Server
#   ./demo.sh stop    關閉 GUI 與 Server
#
# 需要先 make（含 GTK 3，見 README）。訂單日誌寫到 build/demo-orders.log，
# 不會動到專案根目錄的 orders.log。埠可以用環境變數換：PORT=9100 ./demo.sh start
set -u
cd "$(dirname "$0")"

PORT=${PORT:-9000}
RUN=build/demo-run
SERVER_PID=$RUN/server.pid
GUI_PID=$RUN/gui.pid

die() { echo "demo.sh: $*" >&2; exit 1; }

alive() { [ -f "$1" ] && kill -0 "$(cat "$1")" 2>/dev/null; }

port_open() { (exec 3<>"/dev/tcp/127.0.0.1/$PORT") 2>/dev/null; }

start_server() {
    alive "$SERVER_PID" && return 0
    port_open && die "port $PORT is already in use; stop the other server first"
    rm -f build/demo-orders.log
    # setsid：Server 脫離呼叫它的終端機
    setsid ./build/server -p "$PORT" -w 8 -o build/demo-orders.log >"$RUN/server.out" 2>&1 </dev/null &
    echo $! >"$SERVER_PID"
    for _ in $(seq 50); do
        port_open && { echo "server: listening on $PORT (pid $(cat "$SERVER_PID"))"; return 0; }
        alive "$SERVER_PID" || break
        sleep 0.1
    done
    cat "$RUN/server.out" >&2
    die "server did not start"
}

stop_server() {
    alive "$SERVER_PID" || { rm -f "$SERVER_PID"; return 0; }
    local pid; pid=$(cat "$SERVER_PID")
    kill -INT "$pid"                       # SIGINT：正常關機並清理共享記憶體與 Message Queue
    for _ in $(seq 50); do kill -0 "$pid" 2>/dev/null || break; sleep 0.1; done
    rm -f "$SERVER_PID"
    echo "server: stopped"
}

stop_gui() {
    alive "$GUI_PID" && kill "$(cat "$GUI_PID")"
    rm -f "$GUI_PID"
}

case "${1:-}" in
start)
    [ -x build/server ] || die "build/server not found; run make first"
    [ -x build/gui ] || die "build/gui not found; install GTK 3 (sudo apt install libgtk-3-dev) and run make"
    mkdir -p "$RUN"
    alive "$GUI_PID" && die "GUI is already running; use ./demo.sh stop first"
    start_server
    ./build/gui -p "$PORT" >"$RUN/gui.out" 2>&1 &
    echo $! >"$GUI_PID"
    echo "gui: started (pid $!); close the window or run ./demo.sh stop to finish"
    wait "$(cat "$GUI_PID")"               # 等 GUI 視窗關閉
    rm -f "$GUI_PID"
    stop_server
    ;;
stop)
    stop_gui
    stop_server
    ;;
*)
    sed -n '2,8p' "$0" | sed 's/^# \{0,1\}//'
    exit 1
    ;;
esac
