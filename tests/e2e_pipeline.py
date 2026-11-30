#!/usr/bin/env python3
"""端到端集成：串口采集 → 共享内存 SPSC → HTTP 接口（阶段 7）

跟 tests/integration_pty.py、tools/soak.py 的关系：
  * integration_pty.py 只到「sensor_proc 解析出正确帧数」为止，不碰共享内存与 HTTP。
  * soak.py 只压 HTTP /health 并采样 FD/RSS，不知道数据从哪来。
  * 本脚本把两者串成一条链路：真实 PTY 喂帧 → sensor_proc → 共享内存队列 →
    gateway_proc → /api/latest、/api/stats，再在「采集仍在跑」的情况下用 soak.py
    压一轮并检查 FD 回落；最后让生产者先退出，验证映射内存仍可读、age_ms 继续增长。

断言（任一不过即非零退出）：
  1. 帧计数对齐：sensor ok == 写入帧数；网关 frames_ok == 数据帧数（心跳不进队列）
  2. 队列无损：dropped == 0、payload_err == 0
  3. 快照正确：/api/latest 的 seq 与 5 个字段逐字段等于模拟器该 seq 的载荷
  4. 新鲜度：age_ms < 2000（采集在跑）
  5. 长稳：soak.py 判定 PASS（零错误 + 停压后 FD 回落基线）
  6. 生产者退出后：/api/latest 仍 200，age_ms 继续增长（≥ +800 ms）
  7. 网关 SIGTERM 干净退出

用法：
  python3 tests/e2e_pipeline.py --sensor build/sensor_proc --gateway build/gateway_proc
  python3 tests/e2e_pipeline.py --frames 400 --rate 200 --soak-seconds 8   # 快速冒烟
"""
from __future__ import annotations

import argparse
import json
import os
import pty
import re
import select
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
import tty

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "tools"))
from sensor_sim import Simulator, make_payload  # noqa: E402

failures = 0
rows: list[str] = []


def record(name: str, expect: str, actual: str, passed: bool) -> None:
    global failures
    if not passed:
        failures += 1
    rows.append(f"| {name} | {expect} | {actual} | {'PASS' if passed else 'FAIL'} |")
    print(f"  [{'PASS' if passed else 'FAIL'}] {name:<26} 期望 {expect:<30} 实际 {actual}",
          flush=True)


def free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def http_get(port: int, path: str, timeout: float = 3.0) -> tuple[int, dict]:
    """一条连接一个请求；返回 (状态码, 解析后的 JSON)"""
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as s:
        s.sendall(f"GET {path} HTTP/1.1\r\nHost: e2e\r\nConnection: close\r\n\r\n".encode())
        buf = b""
        while True:
            part = s.recv(65536)
            if not part:
                break
            buf += part
            if b"\r\n\r\n" in buf:
                head, _, body = buf.partition(b"\r\n\r\n")
                m = re.search(rb"Content-Length:\s*(\d+)", head, re.I)
                if m and len(body) >= int(m.group(1)):
                    break
    status = int(buf.split(b" ", 2)[1])
    _, _, body = buf.partition(b"\r\n\r\n")
    try:
        return status, json.loads(body.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError):
        return status, {}


def wait_http(port: int, path: str, timeout: float = 10.0) -> bool:
    end = time.time() + timeout
    while time.time() < end:
        try:
            status, _ = http_get(port, path, timeout=1.0)
            if status > 0:
                return True
        except OSError:
            pass
        time.sleep(0.05)
    return False


def wait_log(proc: subprocess.Popen, needle: str, timeout: float = 10.0) -> bool:
    """网关的启动日志在 stderr（这里是合并后的文本管道），等关键字"""
    end = time.time() + timeout
    while time.time() < end:
        line = proc.stdout.readline() if proc.stdout else ""
        if line:
            print(f"    gw: {line.rstrip()}")
            if needle in line:
                return True
        elif proc.poll() is not None:
            return False
        else:
            time.sleep(0.02)
    return False


def write_all(fd: int, data: bytes, deadline: float) -> None:
    view = memoryview(data)
    pos = 0
    while pos < len(view):
        _, writable, _ = select.select([], [fd], [], 0.5)
        if not writable:
            if time.time() > deadline:
                raise TimeoutError("写 PTY 超时：sensor_proc 可能没在读")
            continue
        try:
            pos += os.write(fd, view[pos:])
        except BlockingIOError:
            continue


def data_frames(n: int, heartbeat_every: int) -> int:
    """n 帧里有几帧是数据帧（心跳 seq % every == every-1，不进队列）"""
    if heartbeat_every <= 0:
        return n
    return n - len([s for s in range(n) if s % heartbeat_every == heartbeat_every - 1])


def last_data_seq(n: int, heartbeat_every: int) -> int:
    for s in range(n - 1, -1, -1):
        if heartbeat_every <= 0 or s % heartbeat_every != heartbeat_every - 1:
            return s
    return -1


def main() -> int:
    ap = argparse.ArgumentParser(description="采集→队列→HTTP 端到端集成测试")
    ap.add_argument("--sensor", default=os.path.join(ROOT, "build", "sensor_proc"))
    ap.add_argument("--gateway", default=os.path.join(ROOT, "build", "gateway_proc"))
    ap.add_argument("--frames", type=int, default=1200, help="总帧数（含心跳）")
    ap.add_argument("--rate", type=float, default=300.0, help="喂帧速率 Hz")
    ap.add_argument("--soak-seconds", type=int, default=15, help="soak 压测时长")
    ap.add_argument("--soak-threads", type=int, default=16)
    ap.add_argument("--inline", action="store_true", help="被测网关用 --inline（Reactor 内路由）")
    args = ap.parse_args()

    for bin_path in (args.sensor, args.gateway):
        if not os.access(bin_path, os.X_OK):
            print(f"不可执行: {bin_path}", file=sys.stderr)
            return 1

    hb_every = 100  # sensor_sim 默认：每 100 帧一个心跳
    n_data = data_frames(args.frames, hb_every)
    last_seq = last_data_seq(args.frames, hb_every)
    shm_name = f"edge-e2e-{os.getpid()}"
    port = free_port()

    master, slave = pty.openpty()
    tty.setraw(slave)
    slave_path = os.ttyname(slave)
    os.set_blocking(master, False)

    sensor = subprocess.Popen([args.sensor, "--device", slave_path, "--shm", shm_name,
                               "--stats-ms", "3600000"],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    gw = None
    feed_stop = threading.Event()
    feed_err: list[str] = []
    fed = {"n": 0}

    try:
        time.sleep(0.3)  # 等 sensor 完成 open + shm create
        if sensor.poll() is not None:
            out = sensor.stdout.read() if sensor.stdout else ""
            record("sensor 启动", "进程存活", f"已退出 rc={sensor.returncode}", False)
            print(out)
            return 1

        gw_cmd = [args.gateway, "--port", str(port), "--shm", shm_name, "--stats-ms", "3600000"]
        if args.inline:
            gw_cmd.append("--inline")
        gw = subprocess.Popen(gw_cmd,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                              bufsize=1)
        if not wait_log(gw, "监听"):
            record("网关启动", "打印监听日志", "启动失败", False)
            return 1
        if not wait_http(port, "/health"):
            record("网关就绪", "/health 有响应", "超时", False)
            return 1
        record("链路起来", "sensor + gateway", f"port={port} shm={shm_name}", True)

        # ---- 阶段 1：按速率喂帧（模拟 50~300 Hz 采集）----
        sim = Simulator("normal", seed=7, heartbeat_every=hb_every)
        deadline = time.time() + max(30.0, args.frames / max(args.rate, 1) * 4 + 10)
        interval = 1.0 / args.rate
        next_at = time.monotonic()
        t0 = time.time()
        for seq in range(args.frames):
            for chunk in sim.emit(seq):
                write_all(master, chunk, deadline)
            fed["n"] = seq + 1
            next_at += interval
            sleep = next_at - time.monotonic()
            if sleep > 0:
                time.sleep(sleep)
            else:
                next_at = time.monotonic()
        for chunk in sim.flush():
            write_all(master, chunk, deadline)
        feed_secs = time.time() - t0
        time.sleep(0.4)  # 等最后一批被解析并入队
        record("喂帧完成", f"{args.frames} 帧", f"{fed['n']} 帧 / {feed_secs:.2f}s", fed["n"] == args.frames)

        # ---- 阶段 2：HTTP 侧与采集侧对齐 ----
        status, body = http_get(port, "/api/latest")
        got = body.get("data") or {}
        for _ in range(20):  # 队列可能还没被排空，最多等 2 s
            if (body.get("data") or {}).get("seq") == last_seq:
                break
            time.sleep(0.1)
            status, body = http_get(port, "/api/latest")
            got = body.get("data") or {}
        ax, ay, az, hr, spo2 = struct.unpack("<hhhBB", make_payload(last_seq))
        fields_ok = (status == 200 and got.get("seq") == last_seq and got.get("ax") == ax and
                     got.get("ay") == ay and got.get("az") == az and
                     got.get("heart_rate") == hr and got.get("spo2") == spo2)
        record("/api/latest 快照", f"seq={last_seq} 五字段匹配",
               f"seq={got.get('seq')} {got.get('ax')},{got.get('ay')},{got.get('az')},"
               f"{got.get('heart_rate')},{got.get('spo2')}", fields_ok)

        age = int(got.get("age_ms", -1))
        record("样本新鲜度", "age_ms < 2000", f"age_ms={age}", 0 <= age < 2000)

        # 网关可能还没把队列排空，给它最多 3 s
        stats_ok = False
        stats_body: dict = {}
        for _ in range(30):
            _, stats_body = http_get(port, "/api/stats")
            st = stats_body.get("data") or {}
            if st.get("frames_ok") == n_data and st.get("dropped") == 0:
                stats_ok = True
                break
            time.sleep(0.1)
        st = stats_body.get("data") or {}
        record("帧计数对齐", f"frames_ok={n_data} dropped=0 payload_err=0",
               f"frames_ok={st.get('frames_ok')} dropped={st.get('dropped')} "
               f"payload_err={st.get('payload_err')}",
               stats_ok and st.get("payload_err") == 0)
        record("队列容量口径", "queue_capacity=1024",
               f"queue_capacity={st.get('queue_capacity')}", st.get("queue_capacity") == 1024)

        # ---- 阶段 2b：坏载荷（LEN≠8）只计数、不更新快照 ----
        # payload_err 的触发路径在网关 drain_shm 里（不是解析器），单测碰不到，只能在这里造。
        # 每 3 帧 1 个 LEN=4 的 DATA 帧：协议层合法（≤ kMaxPayload），业务载荷不是 8 B。
        N_BAD_ROUND = 12
        pe_before = int(st.get("payload_err", -1))
        fok_before = int(st.get("frames_ok", -1))
        sim_bad = Simulator("badlen", seed=3, heartbeat_every=0)
        expect_bad = 0
        last_good = -1
        for seq in range(N_BAD_ROUND):
            for chunk in sim_bad.emit(seq):
                write_all(master, chunk, deadline)
            if seq % 3 == 2:
                expect_bad += 1
            else:
                last_good = seq
        for chunk in sim_bad.flush():
            write_all(master, chunk, deadline)
        fed["n"] += N_BAD_ROUND
        time.sleep(0.5)

        stats_bad: dict = {}
        for _ in range(20):  # 等队列排空
            _, body_bad = http_get(port, "/api/stats")
            stats_bad = body_bad.get("data") or {}
            if int(stats_bad.get("payload_err", 0)) >= pe_before + expect_bad:
                break
            time.sleep(0.1)
        pe_after = int(stats_bad.get("payload_err", -1))
        fok_after = int(stats_bad.get("frames_ok", -1))
        record("坏载荷只计数", f"payload_err +{expect_bad}、frames_ok +{N_BAD_ROUND - expect_bad}",
               f"payload_err {pe_before}→{pe_after}、frames_ok {fok_before}→{fok_after}",
               pe_after - pe_before == expect_bad and
               fok_after - fok_before == N_BAD_ROUND - expect_bad)

        _, body_latest = http_get(port, "/api/latest")
        seq_bad = (body_latest.get("data") or {}).get("seq")
        record("坏载荷不更新快照", f"seq 停在最后一个好帧 {last_good}",
               f"seq={seq_bad}", seq_bad == last_good)

        # ---- 阶段 3：采集仍在跑，用 soak.py 压一轮 ----
        def feeder() -> None:
            """soak 期间继续以 50 Hz 供数，保证链路是「活的」"""
            sim2 = Simulator("normal", seed=11, heartbeat_every=hb_every)
            seq = 0
            nxt = time.monotonic()
            while not feed_stop.is_set():
                try:
                    for chunk in sim2.emit(seq):
                        write_all(master, chunk, time.time() + 5)
                except (OSError, TimeoutError) as e:
                    feed_err.append(str(e))
                    return
                seq += 1
                fed["n"] += 1
                nxt += 0.02
                slp = nxt - time.monotonic()
                if slp > 0:
                    feed_stop.wait(slp)
                else:
                    nxt = time.monotonic()

        th = threading.Thread(target=feeder, daemon=True)
        th.start()
        soak = subprocess.run(
            [sys.executable, os.path.join(ROOT, "tools", "soak.py"), "--port", str(port),
             "--pid", str(gw.pid), "--load", "threads", "--seconds", str(args.soak_seconds),
             "--threads", str(args.soak_threads), "--interval", "5", "--settle", "3"],
            capture_output=True, text=True)
        feed_stop.set()
        th.join(timeout=5)
        tail = [ln for ln in soak.stdout.strip().splitlines() if ln.strip()][-3:]
        for ln in tail:
            print(f"    soak: {ln}")
        record("soak.py 长稳", "PASS（零错误 + FD 回落）",
               "PASS" if soak.returncode == 0 else f"FAIL rc={soak.returncode}",
               soak.returncode == 0 and not feed_err)

        # ---- 阶段 4：生产者先退出，网关仍可读最后样本 ----
        _, before = http_get(port, "/api/latest")
        age_before = int((before.get("data") or {}).get("age_ms", -1))
        sensor.send_signal(signal.SIGTERM)
        try:
            s_out, _ = sensor.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            sensor.kill()
            s_out, _ = sensor.communicate()
        time.sleep(1.2)
        status2, after = http_get(port, "/api/latest")
        age_after = int((after.get("data") or {}).get("age_ms", -1))

        m_ok = re.search(r"ok=(\d+)", s_out)
        m_drop = re.search(r"队列累计 dropped=(\d+)", s_out)
        sensor_ok = int(m_ok.group(1)) if m_ok else -1
        sensor_drop = int(m_drop.group(1)) if m_drop else -1
        record("sensor 最终计数", f"ok={fed['n']} dropped=0",
               f"ok={sensor_ok} dropped={sensor_drop} rc={sensor.returncode}",
               sensor_ok == fed["n"] and sensor_drop == 0 and sensor.returncode == 0)
        record("生产者退出后仍可读", "200 且 age_ms 增长 ≥ 800",
               f"status={status2} age {age_before} → {age_after}",
               status2 == 200 and age_after >= age_before + 800)

        # ---- 阶段 5：网关收尾 ----
        _, st2 = http_get(port, "/api/stats")
        s2 = st2.get("data") or {}
        record("网关零错误", "bad_requests=0 paused_conns=0",
               f"bad_requests={s2.get('bad_requests')} paused={s2.get('paused_conns')}",
               s2.get("bad_requests") == 0 and s2.get("paused_conns") == 0)
    finally:
        feed_stop.set()
        if gw is not None and gw.poll() is None:
            gw.send_signal(signal.SIGTERM)
            try:
                gw_out, _ = gw.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                gw.kill()
                gw_out, _ = gw.communicate()
            gw_rc = gw.returncode
        elif gw is not None:
            gw_out = gw.stdout.read() if gw.stdout else ""
            gw_rc = gw.returncode
        else:
            gw_out, gw_rc = "", -1
        if sensor.poll() is None:
            sensor.kill()
            sensor.communicate()
        os.close(master)
        os.close(slave)
        if gw is not None:
            final = [ln for ln in gw_out.strip().splitlines() if "final" in ln]
            record("网关 SIGTERM 退出", "rc=0 且打印 final 统计",
                   f"rc={gw_rc} {final[-1][:96] if final else '(无 final 行)'}",
                   gw_rc == 0 and bool(final))
        # 兜底清理：sensor 被强杀时共享内存文件会残留
        for path in (f"/dev/shm/{shm_name}", f"/dev/shm/sem.{shm_name}"):
            try:
                os.unlink(path)
            except OSError:
                pass

    print("\n| 项 | 期望 | 实际 | 结果 |")
    print("|---|---|---|---|")
    for r in rows:
        print(r)
    print(f"\n失败项：{failures}")
    return 0 if failures == 0 else failures


if __name__ == "__main__":
    sys.exit(main())
