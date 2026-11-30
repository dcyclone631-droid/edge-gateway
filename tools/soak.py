#!/usr/bin/env python3
"""长稳采样器（也可自带负载做短时回归）。

两种用法，别混：

1) **只采样**（24 h 长稳的旁路观察者，负载交给 `build/loadgen`）——`--load none`：

       python3 tools/soak.py --pid $(pgrep -x gateway_proc) --load none \\
           --seconds 86400 --interval 10 --csv logs/soak/samples.csv

   为什么不自己压：Python 客户端受 GIL 限制只有 ~2 千 QPS，压不出上限；而且它**每个请求新建
   一条连接**，24 h 会把 TIME_WAIT 堆到十几万（ephemeral 端口只有 28232 个），靠
   `tcp_tw_reuse=2`（仅 loopback 复用）侥幸兜住，不是可依赖的前提。长跑一律用 loadgen
   （固定连接 + keep-alive），本脚本只负责隔一段时间读一次 `/proc`。

2) **自带负载**（阶段 3 的 300 s 快速回归，没有 loadgen 时也能用）——`--load threads`：

       python3 tools/soak.py --port 18080 --pid <pid> --seconds 300 --threads 32

判据（`--load threads` 时才判，`none` 只记录并交给调用方判定）：

* FD：停压静置后回到空载基线（差 ≤ 2）。不看「压测期极差」——连接在抖动，那个值必然大。
* RSS：终点相对基线的涨幅 < `--rss-max-growth`（默认 8 MB），**且**后 1/3 样本的均值
  不比前 1/3 高 8 MB 以上。只看终点差会把 glibc arena 的正常增长判成泄漏；
  只看趋势又会让「一次性涨完就平」的早期膨胀漏网，所以两条都要。

退出码：0 = 通过（或 `--load none` 下全程进程存活），1 = 判据失败或进程中途消失。
"""
from __future__ import annotations

import argparse
import os
import socket
import sys
import threading
import time

REQ = b"GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
stop_flag = threading.Event()
lock = threading.Lock()
stats = {"ok": 0, "err": 0}


def sample(pid: int) -> tuple[int, int]:
    """返回 (打开的 FD 数, VmRSS KB)；进程不在了返回 (-1, -1)。"""
    fd = rss = -1
    try:
        fd = len(os.listdir(f"/proc/{pid}/fd"))
    except OSError:
        pass
    try:
        with open(f"/proc/{pid}/status", encoding="utf-8") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    rss = int(line.split()[1])
                    break
    except OSError:
        pass
    return fd, rss


def _one_request(host: str, port: int) -> None:
    """发一个请求、读到响应头就关（短跑用；长跑请用 loadgen）。"""
    s = socket.create_connection((host, port), timeout=3)
    try:
        s.sendall(REQ)
        data = b""
        while b"\r\n\r\n" not in data:
            part = s.recv(4096)
            if not part:
                break
            data += part
        ok = data.startswith(b"HTTP/1.1 200")
    finally:
        s.close()
    with lock:
        stats["ok" if ok else "err"] += 1


def worker(host: str, port: int) -> None:
    while not stop_flag.is_set():
        try:
            _one_request(host, port)
        except OSError:
            with lock:
                stats["err"] += 1
            time.sleep(0.01)


def judge(fd_base: int, fd_end: int, rss_base: int, rss_end: int,
          samples: list[tuple[int, int, int, int, int]],
          rss_max_growth: int) -> tuple[bool, list[str]]:
    """返回 (是否通过, 每条判据的说明)。只在 --load threads 下调用。"""
    notes: list[str] = []
    fd_ok = fd_base > 0 and fd_end <= fd_base + 2
    notes.append(f"FD {'PASS' if fd_ok else 'FAIL'}：静置后 {fd_end}（空载基线 {fd_base}，允许 +2）")

    growth = rss_end - rss_base
    rsss = [s[2] for s in samples if s[2] >= 0]
    trend_delta = 0
    trend_ok = True
    if len(rsss) >= 6:
        third = len(rsss) // 3
        early = sum(rsss[:third]) / third
        late = sum(rsss[-third:]) / third
        trend_delta = int(late - early)
        trend_ok = trend_delta < rss_max_growth
    growth_ok = growth < rss_max_growth
    rss_ok = growth_ok and trend_ok
    notes.append(
        f"RSS {'PASS' if rss_ok else 'FAIL'}：终点涨幅 {growth:+d} KB（阈值 {rss_max_growth}），"
        f"前 1/3→后 1/3 均值变化 {trend_delta:+d} KB"
        + ("" if len(rsss) >= 6 else "（样本 < 6，跳过趋势项）"))
    return fd_ok and rss_ok, notes


def main() -> int:
    ap = argparse.ArgumentParser(description="长稳采样器 / 轻量压测器")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=18080)
    ap.add_argument("--pid", type=int, required=True)
    ap.add_argument("--seconds", type=int, default=300)
    ap.add_argument("--interval", type=int, default=10, help="采样间隔（秒）；24 h 用 10")
    ap.add_argument("--load", choices=("none", "threads"), default="none",
                    help="none=只采样（长跑用，负载交给 loadgen）；threads=自带 Python 负载（短跑）")
    ap.add_argument("--threads", type=int, default=32, help="--load threads 时的并发数")
    ap.add_argument("--settle", type=int, default=4, help="停压后静置秒数，再采一次与基线对比")
    ap.add_argument("--rss-max-growth", type=int, default=8192,
                    help="RSS 涨幅阈值（KB）。24 h 尺度建议放宽并在报告里写明取值")
    ap.add_argument("--csv", default="", help="把每次采样写成 t,fd,rss_kb,ok,err 追加到该文件")
    ap.add_argument("--quiet", action="store_true", help="不打每次采样，只打首尾（24 h 用）")
    args = ap.parse_args()

    do_load = args.load == "threads"

    # 1) 空载基线
    time.sleep(1.0)
    fd_base, rss_base = sample(args.pid)
    if fd_base < 0:
        print(f"  PID {args.pid} 不存在，无法采样", file=sys.stderr)
        return 1
    print(f"  模式={args.load} 空载基线：fd={fd_base} rss={rss_base}KB "
          f"（间隔 {args.interval}s，时长 {args.seconds}s）", flush=True)

    csv_fh = open(args.csv, "a", encoding="utf-8") if args.csv else None
    if csv_fh:
        if csv_fh.tell() == 0:
            csv_fh.write("t,fd,rss_kb,ok,err\n")
        csv_fh.flush()

    if do_load:
        for _ in range(args.threads):
            threading.Thread(target=worker, args=(args.host, args.port), daemon=True).start()

    t0 = time.time()
    samples: list[tuple[int, int, int, int, int]] = []
    died_at = -1
    while time.time() - t0 < args.seconds:
        time.sleep(min(args.interval, max(0.1, args.seconds - (time.time() - t0))))
        fd, rss = sample(args.pid)
        el = int(time.time() - t0)
        if fd < 0 and died_at < 0:
            died_at = el
        with lock:
            ok, err = stats["ok"], stats["err"]
        samples.append((el, fd, rss, ok, err))
        if csv_fh:
            csv_fh.write(f"{el},{fd},{rss},{ok},{err}\n")
            csv_fh.flush()
        if not args.quiet:
            print(f"  t={el:5d}s fd={fd:4d} rss={rss:6d}KB ok={ok:8d} err={err}", flush=True)

    stop_flag.set()
    if do_load:
        for t in threading.enumerate():
            if t is not threading.current_thread():
                t.join(timeout=3)

    if died_at >= 0:
        print(f"\n判定：FAIL（进程在 t={died_at}s 消失）")
        if csv_fh:
            csv_fh.close()
        return 1

    time.sleep(args.settle)
    fd_end, rss_end = sample(args.pid)
    with lock:
        ok, err = stats["ok"], stats["err"]

    fds = [s[1] for s in samples if s[1] >= 0]
    rsss = [s[2] for s in samples if s[2] >= 0]
    print(f"\n总计：采样 {len(samples)} 次，用时 {int(time.time() - t0)}s"
          + (f"，请求 ok={ok} err={err}" if do_load else "（无负载，只采样）"))
    if fds:
        print(f"压测期 FD：min={min(fds)} max={max(fds)}（并发决定，波动属正常）")
    if rsss:
        print(f"压测期 RSS：min={min(rsss)}KB max={max(rsss)}KB")
    print(f"静置 {args.settle}s 后：fd={fd_end}（基线 {fd_base}）  rss={rss_end}KB（基线 {rss_base}KB）")

    if not do_load:
        # 只采样模式：不判泄漏，只保证「进程活着 + 采样完整」；FD/RSS 判定交给 run_soak.sh
        alive = fd_end >= 0
        print("判定：" + ("PASS（采样完整，进程全程存活）" if alive else "FAIL（进程已消失）"))
        if csv_fh:
            csv_fh.close()
        return 0 if alive else 1

    verdict, notes = judge(fd_base, fd_end, rss_base, rss_end, samples, args.rss_max_growth)
    err_ok = err == 0
    notes.append(f"错误数 {'PASS' if err_ok else 'FAIL'}：{err}")
    for n in notes:
        print("  " + n)
    ok_all = verdict and err_ok
    print("判定：" + ("PASS" if ok_all else "FAIL"))
    if csv_fh:
        csv_fh.close()
    return 0 if ok_all else 1


if __name__ == "__main__":
    sys.exit(main())
