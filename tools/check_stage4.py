#!/usr/bin/env python3
"""阶段 4 检查：HTTP 子集 + 部分写 + 共享内存接口

用法（先启动 gateway_proc）：
  python3 tools/check_stage4.py --port 18084 --expect-latest ok
  python3 tools/check_stage4.py --port 18085 --expect-latest unavailable   # --no-shm
"""
from __future__ import annotations

import argparse
import socket
import sys
import time

failures = 0
rows: list[str] = []


def record(name: str, expect: str, actual: str, passed: bool) -> None:
    global failures
    if not passed:
        failures += 1
    rows.append(f"| {name} | {expect} | {actual} | {'PASS' if passed else 'FAIL'} |")
    print(f"  [{'PASS' if passed else 'FAIL'}] {name:<24} 期望 {expect:<22} 实际 {actual}")


def read_response(sock: socket.socket, buf: bytes = b"") -> tuple[int, dict, bytes, bytes, bytes]:
    """读一个完整响应，返回 (status, headers, body, 原始字节, 剩余字节)"""
    data = buf
    while b"\r\n\r\n" not in data:
        part = sock.recv(65536)
        if not part:
            return 0, {}, b"", data, b""
        data += part
    head, _, rest = data.partition(b"\r\n\r\n")
    lines = head.split(b"\r\n")
    status = 0
    try:
        status = int(lines[0].split(b" ")[1])
    except (IndexError, ValueError):
        pass
    headers = {}
    for line in lines[1:]:
        k, _, v = line.partition(b":")
        headers[k.strip().lower()] = v.strip()
    need = int(headers.get(b"content-length", b"0"))
    while len(rest) < need:
        part = sock.recv(65536)
        if not part:
            break
        rest += part
    body = rest[:need]
    return status, headers, body, data + (rest[need:] and b""), rest[need:]


def raw(port: int, payload: bytes, read_all: bool = True) -> tuple[int, bytes]:
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    try:
        s.sendall(payload)
        st, _, body, _, _ = read_response(s)
        return st, body
    finally:
        s.close()


GET = b"GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=18084)
    ap.add_argument("--expect-latest", choices=["ok", "unavailable"], default="ok")
    args = ap.parse_args()
    port = args.port
    print(f"阶段 4 检查（port={port}）")

    # 1. 三个接口
    st, body = raw(port, GET % b"/health")
    record("/health", "200 code=0", f"{st} {body[:40].decode('latin1')}", st == 200 and b'"code":0' in body)

    st, body = raw(port, GET % b"/api/latest")
    if args.expect_latest == "ok":
        ok = st == 200 and b'"seq"' in body and b'"ax"' in body and b'"spo2"' in body
        record("/api/latest", "200 含 seq/ax/spo2", f"{st} {body[:80].decode('latin1')}", ok)
    else:
        ok = st == 503 and b"1001" in body
        record("/api/latest(无数据)", "503 code=1001", f"{st} {body[:60].decode('latin1')}", ok)

    st, body = raw(port, GET % b"/api/stats")
    need = [b'"frames_ok"', b'"dropped"', b'"queue_capacity"', b'"requests"']
    ok = st == 200 and all(k in body for k in need)
    record("/api/stats", "200 含统计字段", f"{st} {body[:60].decode('latin1')}", ok)

    # 2. 1 字节分段
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    try:
        req = b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n"
        for i in range(len(req)):
            s.sendall(req[i : i + 1])
            if i % 10 == 0:
                time.sleep(0.001)
        st, _, _, _, _ = read_response(s)
        record("1 字节分段请求", "200", str(st), st == 200)
    finally:
        s.close()

    # 3. 两请求一次到达
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    try:
        s.sendall((GET % b"/health") + (GET % b"/api/stats"))
        st1, _, _, _, rest = read_response(s)
        st2, _, _, _, _ = read_response(s, rest)
        record("两请求一次到达", "200 + 200", f"{st1} + {st2}", st1 == 200 and st2 == 200)
    finally:
        s.close()

    # 4. keep-alive 连续 1000 个请求
    s = socket.create_connection(("127.0.0.1", port), timeout=10)
    okn = 0
    try:
        rest = b""
        for _ in range(1000):
            s.sendall(GET % b"/health")
            st, _, _, _, rest = read_response(s)
            if st == 200:
                okn += 1
        record("keep-alive 1000 连发", "1000 个 200", f"{okn} 个 200", okn == 1000)
    finally:
        s.close()

    # 5. 错误路径
    st, body = raw(port, b"GET / HTTP/1.1\r\n" + b"X-Pad: " + b"a" * 9000 + b"\r\n\r\n")
    record("超长请求头", "431", f"{st}", st == 431)

    st, body = raw(port, b"GET / HTTP/1.1\r\nContent-Length: 70000\r\n\r\n")
    record("超长请求体", "413", f"{st}", st == 413)

    st, body = raw(port, b"BOGUS\r\n\r\n")
    record("非法请求行", "400", f"{st}", st == 400)

    st, body = raw(port, b"POST /health HTTP/1.1\r\nContent-Length: 0\r\n\r\n")
    record("非 GET 方法", "405", f"{st}", st == 405)

    st, body = raw(port, GET % b"/nope")
    record("未知路径", "404", f"{st}", st == 404)

    # 6. 400 之后服务端关闭连接
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    try:
        s.sendall(b"BOGUS\r\n\r\n")
        read_response(s)
        s.settimeout(3)
        tail = s.recv(64)
        record("400 后关闭连接", "recv 返回空", "空" if tail == b"" else f"{len(tail)}B", tail == b"")
    finally:
        s.close()

    # 7. 慢客户端 + 大量流水线请求：制造部分写，响应不能截断
    s = socket.create_connection(("127.0.0.1", port), timeout=15)
    try:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        n = 300
        s.sendall((GET % b"/api/stats") * n)
        got = 0
        rest = b""
        time.sleep(0.5)  # 先不读，让服务端堆输出缓冲
        while got < n:
            st, _, _, _, rest = read_response(s, rest)
            if st != 200:
                break
            got += 1
        record("慢客户端 300 流水线", "300 个完整响应", f"{got} 个", got == n)
    finally:
        s.close()

    print("\n| 项 | 期望 | 实际 | 结果 |")
    print("|---|---|---|---|")
    for r in rows:
        print(r)
    print(f"\n失败项：{failures}")
    return 0 if failures == 0 else failures


if __name__ == "__main__":
    sys.exit(main())
