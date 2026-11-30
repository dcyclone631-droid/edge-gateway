#!/usr/bin/env python3
"""阶段 3 网关检查：并发 / 分段请求 / 空闲回收 / FD 稳定性

用法（先启动 gateway_proc）：
  python3 tools/check_stage3.py --port 18080 --pid <gateway_pid> --idle-ms 2000
  python3 tools/check_stage3.py --port 18080 --skip-fd      # 不查 FD
"""
from __future__ import annotations

import argparse
import os
import socket
import statistics
import sys
import threading
import time

REQ = b"GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"

failures = 0
rows: list[str] = []


def record(name: str, expect: str, actual: str, passed: bool) -> None:
    global failures
    if not passed:
        failures += 1
    rows.append(f"| {name} | {expect} | {actual} | {'PASS' if passed else 'FAIL'} |")
    print(f"  [{'PASS' if passed else 'FAIL'}] {name:<20} 期望 {expect:<24} 实际 {actual}")


def one_request(host: str, port: int, timeout: float = 5.0) -> tuple[int, bytes, float]:
    t0 = time.perf_counter()
    s = socket.create_connection((host, port), timeout=timeout)
    try:
        s.sendall(REQ)
        data = b""
        while True:
            part = s.recv(65536)
            if not part:
                break
            data += part
            if b"\r\n\r\n" in data:
                head, _, body = data.partition(b"\r\n\r\n")
                for line in head.split(b"\r\n"):
                    if line.lower().startswith(b"content-length:"):
                        need = int(line.split(b":")[1])
                        if len(body) >= need:
                            return 200, data, (time.perf_counter() - t0) * 1000
                        break
    finally:
        s.close()
    status = 0
    first = data.split(b" ", 2)
    if len(first) >= 2 and first[1].isdigit():
        status = int(first[1])
    return status, data, (time.perf_counter() - t0) * 1000


def test_concurrent(host: str, port: int, threads: int, per_thread: int) -> None:
    lat: list[float] = []
    errors = 0
    lock = threading.Lock()

    def worker() -> None:
        nonlocal errors
        local = []
        bad = 0
        for _ in range(per_thread):
            try:
                st, _, ms = one_request(host, port)
                if st != 200:
                    bad += 1
                local.append(ms)
            except OSError:
                bad += 1
        with lock:
            lat.extend(local)
            errors += bad

    t0 = time.perf_counter()
    ts = [threading.Thread(target=worker) for _ in range(threads)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    dt = time.perf_counter() - t0

    total = threads * per_thread
    qps = total / dt if dt > 0 else 0
    lat.sort()
    p50 = lat[len(lat) // 2] if lat else 0
    p95 = lat[int(len(lat) * 0.95)] if lat else 0
    p99 = lat[int(len(lat) * 0.99)] if lat else 0
    print(f"    {total} 请求 / {dt:.2f}s → {qps:.0f} QPS，P50 {p50:.1f}ms P95 {p95:.1f}ms "
          f"P99 {p99:.1f}ms，错误 {errors}")
    record(f"并发 {threads}x{per_thread}", "错误 0", f"错误 {errors}，{qps:.0f} QPS", errors == 0)


def test_fragmented(host: str, port: int) -> None:
    """把请求拆成 1 字节一次发送，验证 ET 读循环没漏读"""
    s = socket.create_connection((host, port), timeout=5)
    try:
        for i in range(len(REQ)):
            s.sendall(REQ[i : i + 1])
            if i % 8 == 0:
                time.sleep(0.002)
        data = b""
        deadline = time.time() + 5
        while b"\r\n\r\n" not in data and time.time() < deadline:
            part = s.recv(65536)
            if not part:
                break
            data += part
        ok = data.startswith(b"HTTP/1.1 200")
        record("分段请求(1B/次)", "200 OK", "200 OK" if ok else (data[:32].decode("latin1") or "空"),
               ok)
    finally:
        s.close()


def test_idle(host: str, port: int, idle_ms: int) -> None:
    s = socket.create_connection((host, port), timeout=idle_ms / 1000 + 5)
    try:
        time.sleep(idle_ms / 1000 + 1.2)
        s.settimeout(3)
        try:
            data = s.recv(64)
        except (ConnectionResetError, socket.timeout):
            data = b"<reset/timeout>"
        closed = data == b""
        record("空闲连接回收", "被服务端关闭", "已关闭" if closed else f"仍打开({data!r})", closed)
    finally:
        s.close()


def fd_count(pid: int) -> int:
    try:
        return len(os.listdir(f"/proc/{pid}/fd"))
    except OSError:
        return -1


def test_fd_stability(host: str, port: int, pid: int) -> None:
    before = fd_count(pid)
    test_concurrent(host, port, threads=32, per_thread=40)
    time.sleep(1.0)
    after = fd_count(pid)
    ok = before > 0 and after > 0 and abs(after - before) <= 2
    record("FD 稳定性", "前后差 ≤ 2", f"{before} → {after}", ok)


def main() -> int:
    ap = argparse.ArgumentParser(description="阶段 3 网关检查")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=18080)
    ap.add_argument("--pid", type=int, default=0, help="gateway 进程 pid，用于查 FD")
    ap.add_argument("--idle-ms", type=int, default=2000)
    ap.add_argument("--skip-fd", action="store_true")
    args = ap.parse_args()

    print("阶段 3 网关检查")
    try:
        st, body, ms = one_request(args.host, args.port)
        ok = st == 200
        record("单次请求", "200", f"{st}（{ms:.1f}ms）", ok)
        body_only = body.split(b"\r\n\r\n")[-1]
        print(f"    body: {body_only[:120]!r}")
    except OSError as e:
        record("单次请求", "200", f"连接失败 {e}", False)
        print("\n".join(rows))
        return 1

    test_fragmented(args.host, args.port)
    test_concurrent(args.host, args.port, threads=64, per_thread=25)
    test_idle(args.host, args.port, args.idle_ms)
    if not args.skip_fd and args.pid > 0:
        test_fd_stability(args.host, args.port, args.pid)

    print("\n| 项 | 期望 | 实际 | 结果 |")
    print("|---|---|---|---|")
    for r in rows:
        print(r)
    print(f"\n失败项：{failures}")
    return 0 if failures == 0 else failures


if __name__ == "__main__":
    sys.exit(main())
