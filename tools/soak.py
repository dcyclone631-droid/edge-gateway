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
import json
import os
import signal
import socket
import sys
import threading
import time

REQ = b"GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
stop_flag = threading.Event()
term_flag = threading.Event()
lock = threading.Lock()
stats = {"ok": 0, "err": 0}


def _on_sigterm(signum, frame) -> None:
    """收到 SIGTERM 后只置标志，让主循环自己收尾（打印汇总、关 CSV），再正常返回。

    run_soak.sh 在 `--load none` 下是 `kill` 掉本进程而不是等它跑满 SECS+60，
    若不接这个信号，结尾那段汇总（含网关请求数）永远不会执行，等于死代码。
    """
    term_flag.set()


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


def fetch_stats(host: str, port: int) -> tuple[int, int] | None:
    """读一次网关 `/api/stats`，返回 (requests, bad_requests)；失败返回 None。

    只在 `--load none` 的开头/结尾各调一次，**不进采样循环**——每 10 s 一次会在
    24 h 里多打 8 640 个请求，让「网关 requests 与 loadgen done 的对账」多出一个
    说不清的固定偏移（健康检查那 288 次已经够解释成本了）。
    """
    try:
        s = socket.create_connection((host, port), timeout=3)
        try:
            s.sendall(b"GET /api/stats HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n")
            data = b""
            while len(data) < 65536:
                part = s.recv(4096)
                if not part:
                    break
                data += part
        finally:
            s.close()
    except OSError:
        return None
    body = data.split(b"\r\n\r\n", 1)[-1]
    try:
        obj = json.loads(body.decode("utf-8", "replace"))
        d = obj.get("data", obj)
        return int(d["requests"]), int(d["bad_requests"])
    except (ValueError, KeyError, TypeError):
        return None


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
    ap.add_argument("--csv", default="",
                    help="把每次采样写成 t,fd,rss_kb,ok,err 追加到该文件；"
                         "--load none 时 ok/err 恒写 -1（本模式不统计，勿读作 0）")
    ap.add_argument("--quiet", action="store_true", help="不打每次采样，只打首尾（24 h 用）")
    args = ap.parse_args()

    do_load = args.load == "threads"

    # 1) 基线快照。注意：`--load none` 时调用方（run_soak.sh）通常已把负载接进来了，
    #    此刻的 fd 是「16 条连接在位」的值，**不是空载基线**——空载基线由 run_soak.sh
    #    在起负载之前单独采、写进 baseline.txt。两个口径不要混（同指标两名会让人误判 FD 涨了）。
    time.sleep(1.0)
    fd_base, rss_base = sample(args.pid)
    if fd_base < 0:
        print(f"  PID {args.pid} 不存在，无法采样", file=sys.stderr)
        return 1
    base_tag = "空载基线" if do_load else "启动快照（非空载，判据以 baseline.txt 为准）"
    print(f"  模式={args.load} {base_tag}：fd={fd_base} rss={rss_base}KB "
          f"（间隔 {args.interval}s，时长 {args.seconds}s）", flush=True)
    req_begin = None if do_load else fetch_stats(args.host, args.port)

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
    signal.signal(signal.SIGTERM, _on_sigterm)
    while time.time() - t0 < args.seconds and not term_flag.is_set():
        # 分片睡：一次 sleep(interval) 会让 SIGTERM 最多晚 10 s 才响应，
        # 而 run_soak.sh 的收尾在 `wait "$SOAK_PID"` 上等着，白等 10 s。
        slice_end = time.time() + min(args.interval, max(0.1, args.seconds - (time.time() - t0)))
        while time.time() < slice_end and not term_flag.is_set():
            time.sleep(0.1)
        if term_flag.is_set():
            break
        fd, rss = sample(args.pid)
        el = int(time.time() - t0)
        if fd < 0 and died_at < 0:
            died_at = el
        if do_load:
            with lock:
                ok, err = stats["ok"], stats["err"]
        else:
            # -1 = 本模式不统计请求数（不是「零请求」，也不是「全失败」）。
            # 真实请求数在 run_soak.sh 那边由 loadgen 汇总；这里硬写 0 会让人
            # 把「没统计」读成「没请求」，本批 8 631 行全 0 就踩过这个坑。
            ok = err = -1
        samples.append((el, fd, rss, ok, err))
        if csv_fh:
            csv_fh.write(f"{el},{fd},{rss},{ok},{err}\n")
            csv_fh.flush()
        if not args.quiet:
            shown = f"ok={ok:8d} err={err}" if do_load else "ok=  n/a err=  n/a"
            print(f"  t={el:5d}s fd={fd:4d} rss={rss:6d}KB {shown}", flush=True)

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

    if do_load:
        # 只有自带负载时才需要静置：`--load none` 下负载是 loadgen 的，
        # 停压后的静置由 run_soak.sh 自己 sleep 5 并直读 /proc，这里不必重复等。
        time.sleep(args.settle)
    fd_end, rss_end = sample(args.pid)
    if do_load:
        with lock:
            ok, err = stats["ok"], stats["err"]
    else:
        ok = err = -1

    fds = [s[1] for s in samples if s[1] >= 0]
    rsss = [s[2] for s in samples if s[2] >= 0]
    print(f"\n总计：采样 {len(samples)} 次，用时 {int(time.time() - t0)}s"
          + (f"，请求 ok={ok} err={err}" if do_load else "（无负载，只采样）"))
    if not do_load:
        # 采样模式不逐点记请求数，但开头/结尾各读一次网关，给出这段时间的真实请求量，
        # 免得只有 FD/RSS 而无从判断负载是否一直在跑。
        req_end = fetch_stats(args.host, args.port)
        if req_begin and req_end:
            print(f"网关请求数：{req_begin[0]} → {req_end[0]}（本段 +{req_end[0] - req_begin[0]}），"
                  f"bad_requests {req_begin[1]} → {req_end[1]}")
        else:
            print(f"网关请求数：取不到（--port {args.port} 是否与网关监听端口一致？）")
    if fds:
        print(f"压测期 FD：min={min(fds)} max={max(fds)}（并发决定，波动属正常）")
    if rsss:
        print(f"压测期 RSS：min={min(rsss)}KB max={max(rsss)}KB")
    if do_load:
        print(f"静置 {args.settle}s 后：fd={fd_end}（基线 {fd_base}）  rss={rss_end}KB（基线 {rss_base}KB）")
    else:
        # 两个数口径不同：fd_end 是连接全关之后的值，fd_base 是负载已接入时的快照，
        # 并列写「差 16」会被当成 FD 泄漏，所以这里明确标出来。
        print(f"结束时：fd={fd_end}（启动时为 {fd_base}，含负载连接，非空载基线）  "
              f"rss={rss_end}KB（启动时 {rss_base}KB）")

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
