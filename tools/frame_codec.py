#!/usr/bin/env python3
"""帧编解码工具（唯一 Python 侧实现，与 include/common/protocol.h 对齐）

用途：
  - sensor_sim.py 用它造帧
  - 测试/调试时用 --selftest 交叉校验 C++ 侧 CRC 是否一致

  python3 tools/frame_codec.py --selftest
"""
from __future__ import annotations

import argparse
import struct
import sys

# ---- 与 protocol.h 逐字对应的常量 ----
SOF = b"\xAA\x55"
VER = 0x01
TYPE_DATA = 0x01
TYPE_HEARTBEAT = 0x02
HEADER_LEN = 10
TRAILER_LEN = 2
MAX_PAYLOAD = 512
MAX_FRAME_LEN = HEADER_LEN + MAX_PAYLOAD + TRAILER_LEN  # 524
RX_BUFFER_CAP = 1024
CRC_POLY = 0x1021
CRC_INIT = 0xFFFF


def crc16_ccitt_false(data: bytes, crc: int = CRC_INIT) -> int:
    """CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, refin/refout false, xorout 0."""
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ CRC_POLY) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def build_frame(payload: bytes = b"", seq: int = 0, ver: int = VER, frame_type: int = TYPE_DATA) -> bytes:
    """构造一帧。LEN 字段 = len(payload)。"""
    if len(payload) > MAX_PAYLOAD:
        raise ValueError(f"payload {len(payload)} B 超过上限 {MAX_PAYLOAD} B")
    body = struct.pack("<BBHI", ver, frame_type, len(payload), seq & 0xFFFFFFFF)
    crc = crc16_ccitt_false(body + payload)
    return SOF + body + payload + struct.pack("<H", crc)


def parse_frames(buf: bytes) -> tuple[list[dict], bytes]:
    """从字节流中解析出完整帧，返回 (frames, 剩余字节)。

    宽松版：用于测试脚本与调试，不是网关进程里的实现（那边看 src/serial/frame_parser.cpp）。
    """
    frames: list[dict] = []
    i = 0
    n = len(buf)
    while True:
        start = buf.find(SOF, i)
        if start < 0:
            # 末尾的孤立 0xAA 可能是下一帧 SOF 的首字节，必须留在 rest 里
            i = n - 1 if n > 0 and buf[n - 1] == SOF[0] else n
            break
        if n - start < HEADER_LEN:
            i = start
            break
        ver, ftype, plen, seq = struct.unpack_from("<BBHI", buf, start + 2)
        if plen > MAX_PAYLOAD:
            i = start + 1
            continue
        total = HEADER_LEN + plen + TRAILER_LEN
        if n - start < total:
            i = start
            break
        payload = buf[start + HEADER_LEN : start + HEADER_LEN + plen]
        got = struct.unpack_from("<H", buf, start + HEADER_LEN + plen)[0]
        want = crc16_ccitt_false(buf[start + 2 : start + HEADER_LEN + plen])
        if got != want:
            i = start + 1
            continue
        frames.append(
            {"ver": ver, "type": ftype, "seq": seq, "payload": payload, "crc": got}
        )
        i = start + total
    return frames, buf[i:]


def _selftest() -> int:
    failures = 0

    def check(name: str, cond: bool, extra: str = "") -> None:
        nonlocal failures
        if cond:
            print(f"  [ OK ] {name}")
        else:
            failures += 1
            print(f"  [FAIL] {name} {extra}")

    check("crc('123456789') == 0x29B1", crc16_ccitt_false(b"123456789") == 0x29B1,
          hex(crc16_ccitt_false(b"123456789")))
    check("crc('') == 0xFFFF", crc16_ccitt_false(b"") == 0xFFFF)
    check("crc(0x00) == 0xE1F0", crc16_ccitt_false(b"\x00") == 0xE1F0)

    frame = build_frame(bytes(range(1, 9)), seq=1)
    expect = "aa550101080001000000010203040506070860f2"
    check("示例帧 hex 与文档一致", frame.hex() == expect, frame.hex())

    frames, rest = parse_frames(frame)
    check("自解析往返", len(frames) == 1 and rest == b"" and frames[0]["seq"] == 1
          and frames[0]["payload"] == bytes(range(1, 9)))

    hb = build_frame(b"", seq=0x01020304, frame_type=TYPE_DATA)
    check("LEN=0 帧长度 12", len(hb) == 12)
    check("LEN=0 帧 CRC == 0x2B6E", struct.unpack_from("<H", hb, 10)[0] == 0x2B6E,
          hex(struct.unpack_from("<H", hb, 10)[0]))
    hb2 = build_frame(b"", seq=1, frame_type=TYPE_HEARTBEAT)
    check("心跳帧 type=0x02 可解析", parse_frames(hb2)[0][0]["type"] == TYPE_HEARTBEAT)

    # 逐字节喂入也要能拼出完整帧
    pending = b""
    got = []
    for b in frame:
        pending += bytes([b])
        fs, pending = parse_frames(pending)
        got.extend(fs)
    check("逐字节喂入可重组", len(got) == 1 and got[0]["payload"] == bytes(range(1, 9)))

    print(f"frame_codec selftest: {'PASS' if failures == 0 else 'FAIL'}")
    return 0 if failures == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser(description="帧编解码工具")
    ap.add_argument("--selftest", action="store_true", help="交叉校验 CRC 与示例帧")
    ap.add_argument("--hex", action="store_true", help="打印一帧示例的 hex")
    args = ap.parse_args()

    if args.selftest:
        return _selftest()
    if args.hex:
        print(build_frame(bytes(range(1, 9)), seq=1).hex(" "))
        return 0
    ap.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())
