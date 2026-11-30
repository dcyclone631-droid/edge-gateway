#!/usr/bin/env python3
"""按字节拆分 HTTP 请求，验证服务端增量解析（阶段 4 用）

用法：
  python3 tools/split_request.py --port 8080 --chunk 1
  python3 tools/split_request.py --port 8080 --pipeline 2   # 两个请求一次发出
"""
from __future__ import annotations

import argparse
import socket
import sys
import time

REQUEST = (
    "GET /api/latest HTTP/1.1\r\n"
    "Host: 127.0.0.1\r\n"
    "Connection: keep-alive\r\n"
    "\r\n"
)


def main() -> int:
    ap = argparse.ArgumentParser(description="HTTP 分段发送器")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--path", default="/api/latest")
    ap.add_argument("--chunk", type=int, default=1, help="每次发送字节数")
    ap.add_argument("--gap", type=float, default=0.01, help="两次发送间隔（秒）")
    ap.add_argument("--pipeline", type=int, default=1, help="一次 TCP 里塞几个请求")
    args = ap.parse_args()

    req = REQUEST.replace("/api/latest", args.path).encode() * args.pipeline
    sock = socket.create_connection((args.host, args.port), timeout=5)
    try:
        for i in range(0, len(req), args.chunk):
            sock.sendall(req[i : i + args.chunk])
            if args.gap > 0:
                time.sleep(args.gap)
        sock.settimeout(3)
        data = b""
        while True:
            try:
                part = sock.recv(65536)
            except socket.timeout:
                break
            if not part:
                break
            data += part
        sys.stdout.write(data.decode("utf-8", "replace"))
        sys.stdout.write(f"\n--- 收到 {len(data)} 字节 ---\n")
    finally:
        sock.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
