# 阶段 1 验收记录（VM 实测）

> 这份是实测快照，不是模板。原始日志在 VM：`~/work/project-2/logs/stage1-20261129-184925/`（基线）。
> 重跑：`bash scripts/verify_stage1.sh`（无 socat 时自动降级为 Python pty）

## 环境

| 项 | 值 |
|---|---|
| 主机 | Ubuntu 22.04.5 LTS，kernel 6.8.0-138-generic，x86_64 |
| CPU / 内存 | 4 vCPU / 3.8 GB（VM） |
| 编译器 | g++ 11（GCC 11.4.0） |
| 构建 | CMake 3.22.1 + Ninja 1.10.1，`RelWithDebInfo` |
| 传输方式 | 本机 SSH → VM（`~/.ssh/config` 中 `ubuntu-vm`） |

## 结果（2026-11-29 15:38，失败项 0）

| 项 | 期望 | 实际 | 结果 |
|---|---|---|---|
| 构建（Release） | 成功 | 成功 | PASS |
| `ctest crc16` | PASS | PASS（22 项） | PASS |
| `ctest frame_parser` | PASS | PASS（59 项；阶段 7 补 5 项缓冲下限用例后为 64） | PASS |
| PTY normal 5000 帧 | `ok=5000`，错误全 0 | `ok=5000 crc=0 len=0 ver=0 resync=0`，678 ms | PASS |
| PTY badcrc 1000 帧 | `ok=900 crc_err=100` | `ok=900 crc=100 len=0 ver=0 resync=1919`，290 ms | PASS |
| PTY half 2000 帧（每帧拆两段） | `ok=2000`，零错误 | `ok=2000 crc=0`，7 122 ms | PASS |
| PTY sticky 2000 帧（3–5 帧一次写） | `ok=2000`，零错误 | `ok=2000 crc=0`，363 ms | PASS |
| PTY noise 2000 帧（帧前随机垃圾） | `ok=2000` 且 `resync>0` | `ok=2000 resync=9466 B`，426 ms | PASS |
| PTY 10 万帧 | `ok=100000`，零错误 | `ok=100000 crc=0`，12 124 ms（≈8.2k 帧/s） | PASS |
| RSS 增长（10 万帧前后） | < 2048 KB | 0 KB（3 024 → 3 024） | PASS |
| ASan+UBSan 构建 | 成功 | 成功 | PASS |
| ASan 单测 | PASS | PASS | PASS |
| ASan 实跑 5 种模式 | 无 sanitizer 报告 | 5 模式全 PASS，无报告 | PASS |

## 实测发现并修复的两个缺陷

1. **`SerialPort::read` 把 `POLLHUP` 当超时**
   PTY 主端关闭（等价于真实串口拔线）后，slave `read` 返回 0 且 `poll` 报 `POLLHUP`。原实现返回 0，被 `sensor_proc` 当成"本轮无数据"，形成 100% CPU 空转且进程永不退出（实测 `sys 1m1s`）。
   修复：`r == 0` 且 `revents & (POLLHUP|POLLERR)` 时置 `errno=EIO` 返回 -1，上层按"链路断开"退出。

2. **`FrameParser::feed` 单批数据超过缓冲上限时丢未解析数据**
   `sensor_proc` 一次 `read` 最多 4096 B，而解析缓冲上限 1024 B。原实现先 `append(n)` 再解析，4096 > 1024 时把尚未解析的完整帧当"溢出"裁掉：normal 5000 帧只解出 4822 帧（丢 3.6%），sticky 丢 65 帧，10 万帧丢 653 帧。
   修复：`feed()` 按 `cap_ - buffered()` 分片喂入、每片喂完立即解析，只有"缓冲满且仍无法成帧"才丢字节。
   回归用例：`test_frame_parser.cpp` 第 15 条——一次性喂 5000 帧（100 KB），要求 `ok=5000` 且 `resync=0 buf_overflow=0`。

## 两条执行路径均已实测

| 时间 | 分支 | 结果 |
|---|---|---|
| 2026-11-29 15:38 | 无 socat → `tests/integration_pty.py`（python pty） | 7/7 PASS |
| 2026-11-29 15:56 | 已装 socat → 脚本原生 PTY 分支 | 7/7 PASS，失败项 0，RSS 3064→3064 KB |
| 2026-11-29 18:50 | 全脚本复跑（增量构建，未改代码） | 13 项断言全 PASS，失败项 0，`real 1m3.9s`，RSS 3196→3736 KB（+540 KB，阈值 2048） |

## 环境上的两个坑（已在脚本里规避）

- **VM 无 socat**：`scripts/verify_stage1.sh` 自动改用 `tests/integration_pty.py`（`pty.openpty()` + 真实 `sensor_proc`），断言更严格。
- **TSan 在本内核默认不可用**：报 `FATAL: ThreadSanitizer: unexpected memory mapping`。
  绕法：`setarch $(uname -m) -R ./binary`（关 ASLR），已验证可运行。阶段 7 做 TSan 时用这个。
- **CMake/Ninja 无 sudo 安装**：`apt-get download cmake cmake-data ninja-build librhash0 libuv1 libarchive13 libcurl4 libjsoncpp25` + `dpkg -x` 到 `~/opt/deb`，`PATH`/`LD_LIBRARY_PATH` 指过去即可。
