#!/usr/bin/env python3
"""轻量长稳：持续请求 + 定期采样服务端 FD/RSS

用法：
  python3 tools/soak.py --port 18080 --pid <pid> --seconds 300 --threads 32 --interval 10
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


def worker(host: str, port: int) -> None:
    while not stop_flag.is_set():
        try:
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
        except OSError:
            with lock:
                stats["err"] += 1
            time.sleep(0.01)


def main() -> int:
    ap = argparse.ArgumentParser(description="网关轻量长稳采样")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=18080)
    ap.add_argument("--pid", type=int, required=True)
    ap.add_argument("--seconds", type=int, default=300)
    ap.add_argument("--threads", type=int, default=32)
    ap.add_argument("--interval", type=int, default=10)
    ap.add_argument("--settle", type=int, default=4, help="停压后静置秒数，再采样基线对比")
    args = ap.parse_args()

    # 1) 空载基线
    time.sleep(1.0)
    fd_base, rss_base = sample(args.pid)
    print(f"  空载基线：fd={fd_base} rss={rss_base}KB")

    t0 = time.time()
    threads = [threading.Thread(target=worker, args=(args.host, args.port), daemon=True)
               for _ in range(args.threads)]
    for t in threads:
        t.start()

    samples = []
    while time.time() - t0 < args.seconds:
        time.sleep(min(args.interval, max(0.1, args.seconds - (time.time() - t0))))
        fd, rss = sample(args.pid)
        el = int(time.time() - t0)
        with lock:
            snapshot = dict(stats)
        samples.append((el, fd, rss, snapshot["ok"], snapshot["err"]))
        print(f"  t={el:4d}s fd={fd:4d} rss={rss:6d}KB ok={snapshot['ok']:7d} "
              f"err={snapshot['err']}", flush=True)

    stop_flag.set()
    for t in threads:
        t.join(timeout=3)

    # 3) 停压静置后与空载基线对比：这才是泄漏判据
    time.sleep(args.settle)
    fd_end, rss_end = sample(args.pid)
    fds = [s[1] for s in samples if s[1] >= 0]
    rsss = [s[2] for s in samples if s[2] >= 0]
    last = samples[-1] if samples else (0, 0, 0, 0, 0)
    print(f"\n总计：ok={last[3]} err={last[4]} 用时 {int(time.time() - t0)}s")
    if fds:
        print(f"压测期 FD：min={min(fds)} max={max(fds)}（并发决定，波动属正常）")
    print(f"静置后：fd={fd_end}（基线 {fd_base}）  rss={rss_end}KB（基线 {rss_base}KB）")
    if rsss:
        print(f"压测期 RSS：min={min(rsss)}KB max={max(rsss)}KB")

    fd_ok = fd_base > 0 and fd_end <= fd_base + 2
    rss_ok = rss_end - rss_base < 4096
    err_ok = last[4] == 0
    ok = fd_ok and rss_ok and err_ok
    print("判定：" + ("PASS（FD 回落基线、RSS 无显著增长、零错误）"
                     if ok else
                     f"FAIL（fd_ok={fd_ok} rss_ok={rss_ok} err_ok={err_ok}）"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
