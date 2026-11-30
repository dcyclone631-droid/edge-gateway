#!/usr/bin/env python3
"""串口模拟器：往 PTY / 真实串口写自定义帧，支持正常与故障注入模式

模式：
  normal  每帧一次写入
  badcrc  每 10 帧翻转 1 个 CRC 位（约 10% 坏帧）
  half    每帧拆成两段写，中间 gap_ms 毫秒（造半帧/跨批到达）
  sticky  累积 3~5 帧后一次性写入（造粘包）
  noise   每帧前插入 1~8 字节随机垃圾（含孤立 0xAA 的极端情形）
  badlen  每 3 帧发 1 个 payload 只有 4 B 的 DATA 帧（LEN≠8），用于验证网关 payload_err

用法：
  socat -d -d pty,raw,echo=0 pty,raw,echo=0
  python3 tools/sensor_sim.py --device /dev/pts/5 --rate 50 --count 1000
  python3 tools/sensor_sim.py --device /dev/pts/5 --mode half --rate 20
  python3 tools/sensor_sim.py --dry-run --mode noise
"""
from __future__ import annotations

import argparse
import os
import random
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from frame_codec import TYPE_DATA, TYPE_HEARTBEAT, build_frame  # noqa: E402

MODES = ("normal", "badcrc", "half", "sticky", "noise", "badlen")


def make_payload(seq: int) -> bytes:
    """8 B 假传感器数据：ax/ay/az 毫 g + 心率 + 血氧"""
    ax = ((seq * 7) % 200) - 100
    ay = ((seq * 13) % 200) - 100
    az = 1000 + ((seq * 3) % 50)
    hr = 60 + (seq % 40)
    spo2 = 95 + (seq % 5)
    return struct.pack("<hhhBB", ax, ay, az, hr, spo2)


class Simulator:
    """把「第 seq 帧」翻译成「要写几次、每次写什么」"""

    def __init__(self, mode: str, seed: int = 0, heartbeat_every: int = 100) -> None:
        if mode not in MODES:
            raise ValueError(f"未知模式: {mode}")
        self.mode = mode
        self.rng = random.Random(seed)
        self.heartbeat_every = heartbeat_every  # 0 = 不插心跳
        self._sticky: list[bytes] = []

    def _frame(self, seq: int) -> bytes:
        is_hb = self.heartbeat_every > 0 and seq % self.heartbeat_every == self.heartbeat_every - 1
        frame_type = TYPE_HEARTBEAT if is_hb else TYPE_DATA
        payload = b"" if is_hb else make_payload(seq)
        if self.mode == "badlen" and seq % 3 == 2:
            # 协议层合法（LEN=4 ≤ kMaxPayload），但业务载荷不是 8 B。
            # 网关 drain_shm 会 ++payload_err 且不更新 /api/latest 快照。
            payload = b"\x01\x02\x03\x04"
        frame = build_frame(payload, seq=seq, frame_type=frame_type)
        if self.mode == "badcrc" and seq % 10 == 9:
            frame = frame[:-1] + bytes([frame[-1] ^ 0x01])  # 破坏 CRC 低字节
        return frame

    def emit(self, seq: int) -> list[bytes]:
        frame = self._frame(seq)

        if self.mode in ("normal", "badcrc", "badlen"):
            return [frame]

        if self.mode == "half":
            cut = self.rng.randint(1, len(frame) - 1)
            return [frame[:cut], frame[cut:]]

        if self.mode == "sticky":
            self._sticky.append(frame)
            if len(self._sticky) >= self.rng.randint(3, 5):
                blob = b"".join(self._sticky)
                self._sticky.clear()
                return [blob]
            return []

        if self.mode == "noise":
            n = self.rng.randint(1, 8)
            noise = bytes(self.rng.getrandbits(8) for _ in range(n))
            # 偶尔混入孤立 0xAA，专门考验尾部半 SOF 的保留逻辑
            if self.rng.random() < 0.3:
                noise += b"\xAA"
            return [noise + frame]

        raise AssertionError("unreachable")

    def flush(self) -> list[bytes]:
        if self._sticky:
            blob = b"".join(self._sticky)
            self._sticky.clear()
            return [blob]
        return []


def main() -> int:
    ap = argparse.ArgumentParser(description="自定义帧串口模拟器")
    ap.add_argument("--device", help="目标设备，如 /dev/pts/5")
    ap.add_argument("--rate", type=float, default=50.0, help="帧率 Hz，默认 50（20 ms 一帧）")
    ap.add_argument("--count", type=int, default=0, help="总帧数，0 = 无限")
    ap.add_argument("--mode", default="normal", choices=MODES)
    ap.add_argument("--gap-ms", type=float, default=3.0, help="half 模式两段之间的间隔")
    ap.add_argument("--seed", type=int, default=0, help="随机种子（noise/half/sticky 用）")
    ap.add_argument("--heartbeat-every", type=int, default=100,
                    help="每 N 帧插一个心跳帧（LEN=0），0 = 不插；心跳按协议不进队列")
    ap.add_argument("--dry-run", action="store_true", help="不写设备，打印前几帧写法")
    args = ap.parse_args()

    sim = Simulator(args.mode, args.seed, args.heartbeat_every)

    if args.dry_run:
        for seq in range(3):
            for idx, chunk in enumerate(sim.emit(seq)):
                tag = f"chunk{idx}" if args.mode == "half" else "write"
                print(f"seq={seq:5d} {tag} len={len(chunk):3d}  {chunk.hex(' ')}")
        return 0

    if not args.device:
        ap.error("需要 --device 或 --dry-run")
    if args.rate <= 0:
        ap.error("--rate 必须 > 0")

    fd = os.open(args.device, os.O_WRONLY | os.O_NOCTTY)
    interval = 1.0 / args.rate
    gap = args.gap_ms / 1000.0
    seq = 0
    writes = 0
    next_at = time.monotonic()
    try:
        while args.count == 0 or seq < args.count:
            chunks = sim.emit(seq)
            for idx, chunk in enumerate(chunks):
                os.write(fd, chunk)
                writes += 1
                if args.mode == "half" and idx == 0 and len(chunks) == 2:
                    time.sleep(gap)
            seq += 1
            next_at += interval
            sleep = next_at - time.monotonic()
            if sleep > 0:
                time.sleep(sleep)
            else:
                next_at = time.monotonic()  # 落后就重置，不累积漂移
        for chunk in sim.flush():
            os.write(fd, chunk)
            writes += 1
    except KeyboardInterrupt:
        pass
    finally:
        os.close(fd)
        print(f"sent frames={seq} writes={writes} mode={args.mode} -> {args.device}",
              file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
