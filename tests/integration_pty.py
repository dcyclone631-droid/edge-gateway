#!/usr/bin/env python3
"""端到端测试：真实 sensor_proc + 真实 PTY（不依赖 socat）

用途：
  - VM/容器里没装 socat 时也能验证阶段 1
  - CI 里做冒烟

与 scripts/verify_stage1.sh 的关系：
  - 后者用 socat 造串口对，流程更贴近手工演示
  - 本脚本用 pty.openpty()，断言更严格（逐用例独立 PTY、超时保护、RSS 采样）

用法：
  python3 tests/integration_pty.py --bin build/sensor_proc
  python3 tests/integration_pty.py --bin build-asan/sensor_proc --skip-stress
"""
from __future__ import annotations

import argparse
import os
import pty
import re
import select
import signal
import subprocess
import sys
import time
import tty

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
from sensor_sim import Simulator  # noqa: E402

STATS_RE = re.compile(r"^\[stats\].*", re.M)


def parse_stats(text: str) -> dict[str, int]:
    m = STATS_RE.findall(text)
    if not m:
        return {}
    line = m[-1]
    out: dict[str, int] = {}
    for key in ("ok", "crc_err", "len_err", "ver_err", "resync", "buf_ovf", "last_seq"):
        mm = re.search(rf"\b{key}=(\d+)", line)
        if mm:
            out[key] = int(mm.group(1))
    return out


def rss_kb(pid: int) -> int:
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return 0


def write_all(fd: int, data: bytes, deadline: float) -> None:
    view = memoryview(data)
    pos = 0
    while pos < len(view):
        _, writable, _ = select.select([], [fd], [], 0.5)
        if not writable:
            if time.time() > deadline:
                raise TimeoutError("写 PTY 超时：sensor_proc 可能没有在读")
            continue
        try:
            pos += os.write(fd, view[pos:])
        except BlockingIOError:
            continue
        except OSError as e:
            raise TimeoutError(f"写 PTY 失败：{e}") from e


def run_case(binary: str, mode: str, count: int, verbose: bool = False) -> dict:
    """启动 sensor_proc，按 mode 喂 count 帧，返回解析出的 stats"""
    master, slave = pty.openpty()
    tty.setraw(slave)  # 关回显；PTY 不做真实波特率
    slave_path = os.ttyname(slave)

    proc = subprocess.Popen(
        [binary, "--device", slave_path, "--stats-ms", "3600000"],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )

    os.set_blocking(master, False)
    sim = Simulator(mode, seed=7)
    deadline = time.time() + max(60.0, count / 500.0)
    rss_before = 0
    elapsed = 0.0
    rss_after = 0
    t0 = time.time()

    try:
        time.sleep(0.2)  # 等 sensor 完成 open/tcsetattr
        rss_before = rss_kb(proc.pid)
        for seq in range(count):
            chunks = sim.emit(seq)
            for idx, chunk in enumerate(chunks):
                write_all(master, chunk, deadline)
                if mode == "half" and idx == 0 and len(chunks) == 2:
                    time.sleep(0.001)
        for chunk in sim.flush():
            write_all(master, chunk, deadline)
        elapsed = time.time() - t0
        time.sleep(0.3)  # 等最后一批被读走
        rss_after = rss_kb(proc.pid)
    finally:
        os.close(master)  # sensor 读到 EIO/EOF，自行打印最终 stats 后退出

    try:
        out, _ = proc.communicate(timeout=15)
    except subprocess.TimeoutExpired:
        proc.kill()
        out, _ = proc.communicate()

    stats = parse_stats(out)
    stats["_elapsed"] = int(elapsed * 1000)
    stats["_rss_before"] = rss_before
    stats["_rss_after"] = rss_after
    stats["_exit"] = proc.returncode
    if verbose or not stats:
        print("---- sensor 输出 ----")
        print(out)
    return stats


CASES = [
    # mode,     count,  期望 ok, crc_err, resync 条件, 说明
    ("normal",   5000,  5000,   0,  "eq0"),
    ("badcrc",   1000,   900, 100,  "any"),
    ("half",     2000,  2000,   0,  "eq0"),
    ("sticky",   2000,  2000,   0,  "eq0"),
    ("noise",    2000,  2000,   0,  "gt0"),
]


def main() -> int:
    ap = argparse.ArgumentParser(description="PTY 端到端测试（无需 socat）")
    ap.add_argument("--bin", required=True, help="sensor_proc 路径")
    ap.add_argument("--skip-stress", action="store_true", help="跳过 10 万帧长跑")
    args = ap.parse_args()

    if not os.access(args.bin, os.X_OK):
        print(f"不可执行: {args.bin}", file=sys.stderr)
        return 1

    failures = 0
    rows: list[str] = []

    def record(name: str, expect: str, actual: str, passed: bool) -> None:
        nonlocal failures
        if not passed:
            failures += 1
        tag = "PASS" if passed else "FAIL"
        rows.append(f"| {name} | {expect} | {actual} | {tag} |")
        print(f"  [{tag}] {name:<22} 期望 {expect:<26} 实际 {actual}")

    for mode, count, exp_ok, exp_crc, resync_rule in CASES:
        st = run_case(args.bin, mode, count)
        if not st:
            record(f"PTY {mode} {count} 帧", f"ok={exp_ok} crc_err={exp_crc}", "无 stats 输出", False)
            continue
        ok_v = st.get("ok", -1)
        crc_v = st.get("crc_err", -1)
        len_v = st.get("len_err", -1)
        ver_v = st.get("ver_err", -1)
        resync_v = st.get("resync", -1)
        passed = ok_v == exp_ok and crc_v == exp_crc and len_v == 0 and ver_v == 0
        if resync_rule == "eq0":
            passed = passed and resync_v == 0
        elif resync_rule == "gt0":
            passed = passed and resync_v > 0
        actual = (f"ok={ok_v} crc={crc_v} len={len_v} ver={ver_v} "
                  f"resync={resync_v} {st.get('_elapsed', 0)}ms")
        record(f"PTY {mode} {count} 帧", f"ok={exp_ok} crc_err={exp_crc} 其余 0/{resync_rule}",
               actual, passed)

    if not args.skip_stress:
        st = run_case(args.bin, "normal", 100000)
        ok_v = st.get("ok", -1)
        crc_v = st.get("crc_err", -1)
        growth = st.get("_rss_after", 0) - st.get("_rss_before", 0)
        record("PTY 10 万帧", "ok=100000 crc=0", f"ok={ok_v} crc={crc_v} {st.get('_elapsed', 0)}ms",
               ok_v == 100000 and crc_v == 0)
        record("RSS 增长", "< 2048 KB",
               f"{growth} KB ({st.get('_rss_before', 0)} -> {st.get('_rss_after', 0)})",
               0 <= growth < 2048)

    print("\n| 项 | 期望 | 实际 | 结果 |")
    print("|---|---|---|---|")
    for r in rows:
        print(r)
    print(f"\n失败项：{failures}")
    return 0 if failures == 0 else failures


if __name__ == "__main__":
    sys.exit(main())
