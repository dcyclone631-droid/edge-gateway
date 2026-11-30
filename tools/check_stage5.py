#!/usr/bin/env python3
"""阶段 5 检查：固定线程池 + eventfd 回投 + 每连接单在途 + 背压

用法（先启动 gateway_proc）：
  python3 tools/check_stage5.py --port 18095 --bp-port 18096

  --port     主网关（接共享内存），跑基础接口 / 并发 / 流水线
  --bp-port  背压网关（--no-shm --sndbuf 小），跑慢客户端与背压
"""
from __future__ import annotations

import argparse
import re
import socket
import sys
import threading
import time

failures = 0
rows: list[str] = []

PATHS = {
    "health": b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n",
    "latest": b"GET /api/latest HTTP/1.1\r\nHost: x\r\n\r\n",
    "stats": b"GET /api/stats HTTP/1.1\r\nHost: x\r\n\r\n",
}

HIGH_WATER = 64 * 1024


def record(name: str, expect: str, actual: str, passed: bool) -> None:
    global failures
    if not passed:
        failures += 1
    rows.append(f"| {name} | {expect} | {actual} | {'PASS' if passed else 'FAIL'} |")
    print(f"  [{'PASS' if passed else 'FAIL'}] {name:<28} 期望 {expect:<26} 实际 {actual}")


def read_response(sock: socket.socket, buf: bytes = b"") -> tuple[int, dict, bytes, bytes]:
    """读一个完整响应：返回 (status, headers, body, 剩余字节)。帧不完整就抛异常。"""
    data = buf
    while b"\r\n\r\n" not in data:
        part = sock.recv(65536)
        if not part:
            raise ConnectionError("响应头之前 EOF")
        data += part
    head, _, rest = data.partition(b"\r\n\r\n")
    lines = head.split(b"\r\n")
    status = int(lines[0].split(b" ")[1])
    headers: dict[bytes, bytes] = {}
    for line in lines[1:]:
        k, _, v = line.partition(b":")
        headers[k.strip().lower()] = v.strip()
    need = int(headers.get(b"content-length", b"0"))
    while len(rest) < need:
        part = sock.recv(65536)
        if not part:
            raise ConnectionError(f"响应体不足：需要 {need} 实得 {len(rest)}")
        rest += part
    return status, headers, rest[:need], rest[need:]


def kind(body: bytes) -> str:
    """按响应体内容判断这是哪个接口的结果——用来发现响应错配"""
    if b'"frames_ok"' in body:
        return "stats"
    if b'"seq"' in body or b'"code":1001' in body:
        return "latest"
    if b'"status"' in body:
        return "health"
    return "unknown"


def one(port: int, path: str) -> tuple[int, dict, bytes]:
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    try:
        s.sendall(PATHS[path])
        st, hd, body, _ = read_response(s)
        return st, hd, body
    finally:
        s.close()


def grab(body: bytes, key: str) -> int:
    m = re.search(key.encode() + rb'":(-?\d+)', body)
    return int(m.group(1)) if m else -1


def pct(xs: list[float], p: float) -> float:
    if not xs:
        return 0.0
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(len(xs) * p / 100.0))]


def concurrent_round(port: int, nconn: int, nreq: int) -> dict:
    """每个连接一条独立 TCP，流水线发 nreq 个混合请求，逐个校验响应类型顺序"""
    errors: list[str] = []
    lat: list[float] = []

    def worker(idx: int) -> None:
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=20)
            order = [["stats", "latest", "health"][(idx + i) % 3] for i in range(nreq)]
            payload = b"".join(PATHS[k] for k in order)
            t0 = time.perf_counter()
            s.sendall(payload)
            rest = b""
            got: list[str] = []
            for i in range(nreq):
                st, _, body, rest = read_response(s, rest)
                if st != 200:
                    errors.append(f"conn{idx}#{i} status={st}")
                    break
                got.append(kind(body))
                lat.append((time.perf_counter() - t0) * 1000.0)
            if got != order[: len(got)]:
                errors.append(f"conn{idx} 响应错配 got={got[:6]} want={order[:6]}")
            s.close()
        except Exception as exc:  # noqa: BLE001
            errors.append(f"conn{idx} {type(exc).__name__}: {exc}")

    t0 = time.perf_counter()
    ths = [threading.Thread(target=worker, args=(i,)) for i in range(nconn)]
    for t in ths:
        t.start()
    for t in ths:
        t.join()
    wall = time.perf_counter() - t0

    return {
        "conns": nconn,
        "reqs": nconn * nreq,
        "errors": errors,
        "p50": pct(lat, 50),
        "p99": pct(lat, 99),
        "wall": wall,
        "qps": (nconn * nreq) / wall if wall > 0 else 0.0,
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=18095)
    ap.add_argument("--bp-port", type=int, default=18096)
    ap.add_argument("--slow-conns", type=int, default=600)
    ap.add_argument("--inline", action="store_true",
                    help="被测网关用 --inline（Reactor 内路由）：池计数恒为 0，其余断言不变")
    args = ap.parse_args()
    port, bp_port = args.port, args.bp_port
    print(f"阶段 5 检查（port={port} bp_port={bp_port} mode={'inline' if args.inline else 'pool'}）")

    # ---------- 1. 三个接口在「任务投递 + 回投」链路上仍然正确 ----------
    st, _, body = one(port, "health")
    record("/health", "200 含 uptime_s", f"{st} {kind(body)}", st == 200 and b'"uptime_s"' in body)

    st, _, body = one(port, "latest")
    record("/api/latest", "200 含 seq/age_ms", f"{st} {body[:40].decode('latin1')}",
           st == 200 and b'"seq"' in body and b'"age_ms"' in body)

    st, _, body = one(port, "stats")
    need = [b'"pool_executed"', b'"pool_rejected"', b'"inflight"', b'"paused_conns"']
    record("/api/stats(阶段5字段)", "200 含池与背压字段", f"{st}",
           st == 200 and all(k in body for k in need))

    # ---------- 2. 单连接流水线：请求与响应必须一一对应 ----------
    n = 200
    order = [["stats", "latest", "health"][i % 3] for i in range(n)]
    s = socket.create_connection(("127.0.0.1", port), timeout=20)
    try:
        s.sendall(b"".join(PATHS[k] for k in order))
        rest = b""
        got = []
        bad = 0
        for _ in range(n):
            st, hd, body, rest = read_response(s, rest)
            if st != 200 or len(body) != int(hd.get(b"content-length", b"-1")):
                bad += 1
            got.append(kind(body))
        record("单连接 200 流水线", "200 个响应且顺序一致",
               f"{len(got)} 个，坏帧 {bad}",
               len(got) == n and bad == 0 and got == order)
    except Exception as exc:  # noqa: BLE001
        record("单连接 200 流水线", "200 个响应且顺序一致", f"{type(exc).__name__}: {exc}", False)
    finally:
        s.close()

    # ---------- 3. 并发 8 / 32 / 128 ----------
    for nconn, nreq in ((8, 10), (32, 10), (128, 5)):
        r = concurrent_round(port, nconn, nreq)
        detail = f"{r['reqs']} 请求 {r['qps']:.0f} QPS P50 {r['p50']:.1f}ms P99 {r['p99']:.1f}ms"
        record(f"并发 {nconn}x{nreq}", "全部 200 且无错配",
               detail if not r["errors"] else f"{detail} 错误 {r['errors'][:2]}",
               not r["errors"])

    # ---------- 4. 慢客户端不拖垮全局 + 背压生效 ----------
    slow = None
    try:
        slow = socket.create_connection(("127.0.0.1", bp_port), timeout=30)
        slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        slow.sendall(PATHS["stats"] * args.slow_conns)
        time.sleep(2.0)  # 故意不读：让服务端输出积压

        _, _, body = one(bp_port, "stats")
        paused = grab(body, "paused_conns")
        peak = grab(body, "out_backlog_peak")
        record("背压触发", f"paused>=1 或积压>={HIGH_WATER}B",
               f"paused_conns={paused} out_backlog_peak={peak}",
               paused >= 1 or peak >= HIGH_WATER)

        # 探针连接：慢客户端卡住期间，别的连接必须照常快
        probe = socket.create_connection(("127.0.0.1", bp_port), timeout=10)
        lat = []
        okn = 0
        rest = b""
        for _ in range(20):
            t0 = time.perf_counter()
            probe.sendall(PATHS["health"])
            st, _, _, rest = read_response(probe, rest)
            lat.append((time.perf_counter() - t0) * 1000.0)
            if st == 200:
                okn += 1
        probe.close()
        record("慢客户端时期探针延迟", "20/20 且 P99 < 500ms",
               f"{okn}/20 P50 {pct(lat, 50):.1f}ms P99 {pct(lat, 99):.1f}ms",
               okn == 20 and pct(lat, 99) < 500.0)

        # 慢客户端恢复读取：必须一个不少地拿到全部响应
        got = 0
        rest = b""
        try:
            while got < args.slow_conns:
                st, hd, body, rest = read_response(slow, rest)
                if st != 200 or len(body) != int(hd.get(b"content-length", b"-1")):
                    break
                got += 1
        finally:
            slow.close()
            slow = None
        record("慢客户端流水线", f"{args.slow_conns} 个完整响应", f"{got} 个", got == args.slow_conns)

        time.sleep(0.5)
        _, _, body2 = one(bp_port, "stats")
        paused_after = grab(body2, "paused_conns")
        record("背压解除", "paused_conns 回 0", f"{paused_after}", paused_after == 0)
    except Exception as exc:  # noqa: BLE001
        record("慢客户端/背压", "全部通过", f"{type(exc).__name__}: {exc}", False)
    finally:
        if slow is not None:
            slow.close()

    # ---------- 5. 收尾一致性：无拒绝、无在途残留、连接回收 ----------
    time.sleep(0.5)
    st, _, body = one(port, "stats")
    rej = grab(body, "pool_rejected")
    inflight = grab(body, "inflight")
    active = grab(body, "active_conns")
    executed = grab(body, "pool_executed")
    requests = grab(body, "requests")
    record("任务队列未拒绝", "pool_rejected=0", f"{rej}", rej == 0)
    record("无在途残留", "inflight=0", f"{inflight}", inflight == 0)
    record("连接回收", "active_conns<=1", f"{active}", 0 <= active <= 1)
    if args.inline:
        record("inline 无池计数", "pool_executed=0 且 requests>0",
               f"executed={executed} requests={requests}", executed == 0 and requests > 0)
    else:
        record("池执行数对齐", "pool_executed>0 且 <=requests",
               f"executed={executed} requests={requests}", 0 < executed <= requests)

    print("\n| 项 | 期望 | 实际 | 结果 |")
    print("|---|---|---|---|")
    for r in rows:
        print(r)
    print(f"\n失败项：{failures}")
    return 0 if failures == 0 else failures


if __name__ == "__main__":
    sys.exit(main())
