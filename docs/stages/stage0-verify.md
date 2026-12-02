# 阶段 0 验收记录（协议冻结 + 骨架 + 环境自检）

> 命令：`bash scripts/env_check.sh`（11 项，退出码 = FAIL 项数）
> **结论：FAIL 0 / WARN 4（2026-11-30 16:30，补装工具后）**。此前 16:16 首跑为 FAIL 4，过程见下。
> 原始日志：VM `~/work/project-2/logs/stage0-20261130-161639/env_check.log`（FAIL 4）、
> `logs/stage0-20261130-163010/env_check.log`（FAIL 0）

## 环境

| 项 | 值 |
|---|---|
| 主机 | Ubuntu 22.04.5 LTS，kernel 6.8，x86_64，VMware 虚拟机 |
| CPU / 内存 | 4 vCPU / 3 868 MB（方案原稿写 2 vCPU / 4 GB，按实测改） |
| 磁盘 | 根分区 29 G，可用 12 G |
| 编译器 | g++ 11.4.0（工程统一用 g++）；clang++ 14.0.0（方案要求，已装） |
| Git | 2.34.1，身份 `edge-gateway <ci@edge-gateway.local>` |

## 两次结果

### 16:16 首次（FAIL 4）

| 缺失项 | 状态 |
|---|---|
| `clang++` | 未安装（`dpkg -l clang` = un） |
| `git` | 未安装（`dpkg -l git` = un） |
| `curl` | 未安装（`dpkg -l curl` = un） |
| git 身份 | 未配置（git 未装导致的派生项） |

这不是代码问题，是这台 VM 的包一直是零散手装的。影响面：

- `curl` 缺失 → README 的三条联调命令（`/health`、`/api/latest`、`/api/stats`）跑不了
- `git` 缺失 → README「首次提交」段跑不了，DoD 13「Git 历史可读」无法兑现
- `clang++` 缺失 → 无实际影响（工程用 g++，ASan/UBSan 已用 g++ 实证）

### 16:30 补装后（FAIL 0）

```bash
sudo apt install -y clang git curl          # clang 14.0.0 / git 2.34.1 / curl 7.81.0
git config --global user.name  "edge-gateway"
git config --global user.email "ci@edge-gateway.local"
git config --global init.defaultBranch main
```

> 提交身份是**项目占位身份**，不是个人身份：这个仓库的 git 操作都由 AI 执行，
> 用 `edge-gateway <ci@edge-gateway.local>` 比编一个真人姓名更诚实。要改成真实身份，重设这两项即可。

| # | 检查项 | 结果 |
|---:|---|---|
| 1 | 发行版 / 虚拟化 | PASS（Ubuntu 22.04.5 / vmware） |
| 2 | CPU / 内存 | PASS（4 核 / 3 868 MB） |
| 3 | 10 个必需工具 | PASS（g++ 11.4 / clang++ 14.0 / cmake 3.22 / ninja 1.10 / gdb 12.1 / git 2.34 / python3.10 / socat / curl 7.81 / tmux） |
| 4 | strace / valgrind / xxd / pidstat / bpftrace | PASS（wrk 为 WARN，预期：装不上，用 `loadgen`） |
| 5 | git 身份 | PASS（`edge-gateway / ci@edge-gateway.local`） |
| 6 | /dev/shm / paranoid / fd 上限 | PASS（shm 可用 1.9 G；fd 上限 1024） |
| 7 | ASan / UBSan | PASS（编译 + 运行冒烟） |
| 7.1 | TSan | WARN（编译通过、运行失败，本机 libtsan 已知问题，见 `stage5-verify.md`） |

**FAIL 4 → FAIL 0，WARN 4 保持。** 4 个 WARN 都不阻塞：

| WARN | 为什么可接受 |
|---|---|
| 缺 `wrk` | 按方案允许替代：自带 `loadgen`，口径已在所有压测报告写明 |
| 不在 `dialout` 组 | 只用 PTY（`socat` / `python pty`），不接真实串口；接真实设备时 `sudo usermod -aG dialout $USER` |
| `/dev/pts` 偶发告警 | 首次自检出现、补装后消失，属瞬时状态；PTY 双端连通性本身是 PASS |
| TSan 运行失败 | 本机 g++11/libtsan 已知问题（两个 condvar 共用 mutex 必误报）；已用 `setarch -R` + 单 condvar 规避，结论见 `stage5-verify.md` |

## 已完成的部分

| 交付 | 证据 |
|---|---|
| 帧协议冻结（字段、字节序、CRC 范围、异常表） | `docs/protocol.md`；`tools/check_protocol_consts.py` 比对 5 个长度常量 + CRC poly/init，退出码 0 |
| C++ / Python 两侧 CRC 一致（`"123456789" → 0x29B1`、示例帧 `→ 0xF260`） | `tests/test_crc16.cpp`(22 项)、`tools/frame_codec.py --selftest` |
| 工程骨架可构建、9 个测试可跑 | `cmake -S . -B build -G Ninja` + `ctest`（9/9；当时 559 项，现 612 项） |
| CI 定义（常量比对 → 构建 → ctest） | `.github/workflows/ci.yml`（已推送 GitHub，首次 CI 通过） |

## 自检脚本的一处误报（已知，不影响结论）

第 6 项打印「`perf_event_paranoid=4`，bpftrace 可直接运行」，与阶段 6 的实测矛盾：
本机 `sudo` 要密码、`CapEff=0`，bpftrace **实际跑不了**（`sudo -n true` 失败），发送系统调用统计改用 `strace`。
脚本只判了 `perf_event_paranoid` 的数值，没有真正试跑 bpftrace —— 看到这行 PASS 不要以为 bpftrace 可用。
