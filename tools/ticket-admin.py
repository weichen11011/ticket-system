#!/usr/bin/env python3
"""Inspect read-only snapshots from the local ticket server."""

import argparse
import os
from pathlib import Path
import time


def snapshot(path):
    with path.open(encoding="utf-8", errors="replace") as file:
        if time.time() - os.fstat(file.fileno()).st_mtime > 5:
            raise ValueError("快照已過期")
        return file.read().split("\n")


def read_workers(directory, workers):
    clients = {}
    pending = []
    for slot, pid in workers:
        try:
            lines = snapshot(directory / f"worker-{slot}.tsv")
            if pid == "0" or lines[0] != pid:
                raise ValueError("worker 已更換")
            clients[slot] = [line.split("\t", 2) for line in lines[1:] if line]
        except (OSError, ValueError):
            pending.append(slot)
    return clients, pending


def print_status(stock, clients, workers, sale_date):
    if sale_date:
        print(f"高鐵販售日 {sale_date}  車次與區段庫存尚未接通")
    elif stock:
        total, remaining = map(int, stock)
        print(
            f"活動 #1  總票數 {total}  剩餘 {remaining}  有效訂單 {total - remaining}"
        )
    else:
        print("庫存快照暫時無法讀取")
    active = sum(len(rows) for rows in clients.values())
    authenticated = sum(row[0] != "0" for rows in clients.values() for row in rows)
    partial = "（部分統計）" if len(clients) != len(workers) else ""
    print(
        f"TCP 連線 {active}  已登入連線 {authenticated}  Worker 快照 {len(clients)}/{len(workers)}{partial}"
    )
    for slot, rows in clients.items():
        logged_in = sum(row[0] != "0" for row in rows)
        print(f"Worker {slot}  連線 {len(rows)}  已登入 {logged_in}")


def print_clients(clients):
    print("Worker\t帳號 ID\t帳號\t登入狀態\t閒置秒數")
    for slot, rows in clients.items():
        for user_id, idle, username in rows:
            if user_id == "0":
                print(f"{slot}\t—\t—\t未登入\t{idle}")
            else:
                safe_name = "".join(c if c.isprintable() else "?" for c in username)
                print(f"{slot}\t{user_id}\t{safe_name}\t已登入\t{idle}")
    if not any(clients.values()):
        print("已讀取的 worker 快照中沒有連線")


def print_orders(stock, orders):
    if not stock:
        print("訂單快照暫時無法讀取")
        return 1
    if not orders:
        print("目前沒有訂單")
        return 0
    print("訂單 ID\t帳號 ID\t最近動作\t目前狀態")
    for order_id, account, active in orders:
        action, state = ("BOOK", "有效") if active == "1" else ("CANCEL", "已取消")
        print(f"{order_id}\t{account}\t{action}\t{state}")
    return 0


def main():
    parser = argparse.ArgumentParser(description="本機票務 server 唯讀管理")
    parser.add_argument(
        "--directory", required=True, type=Path, help="server -m 指定的目錄"
    )
    parser.add_argument("command", choices=("status", "clients", "orders"))
    args = parser.parse_args()

    try:
        lines = snapshot(args.directory / "server.tsv")
    except (OSError, ValueError) as error:
        parser.exit(1, f"無法讀取 server 快照：{error}\n")

    workers, orders, stock = [], [], None
    sale_date = None
    for line in lines:
        kind, *fields = line.split("\t")
        if kind == "worker":
            workers.append(fields)
        elif kind == "rail":
            sale_date, = fields
        elif kind == "order":
            orders.append(fields)
        elif kind == "stock":
            stock = fields
    if args.command == "orders":
        if sale_date:
            print(f"高鐵販售日 {sale_date}  座位訂單尚未接通")
            return 1
        return print_orders(stock, orders)
    clients, pending = read_workers(args.directory, workers)
    if args.command == "status":
        print_status(stock, clients, workers, sale_date)
    else:
        print_clients(clients)
    if pending:
        print(f"等待 worker {', '.join(pending)} 的有效快照")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
