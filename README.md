# edge-gateway — Linux 边缘数据采集网关

把串口上 50–500 Hz 的传感器帧，经共享内存交给一个单 Reactor HTTP 网关，对外提供 3 个 JSON 接口。
重点不是「能跑」，而是**在 4 vCPU 的小机器上把每请求 CPU 成本压到 30 µs 级**，并且每个数字都能追到实测日志。

## 这个项目解决什么问题

- **采集不能阻塞**：串口进程只做「读 → 校验 → 入队」，队列满就丢新帧并计数，绝不反压串口（反压会导致上游静默丢数据、且无法计数）。
- **解析不能崩**：坏 CRC / 超长 `LEN` / 垃圾字节 / 粘包 / 半帧一律只丢 1 字节重扫；10 万帧随机分块零丢失（`test_frame_parser` 64 项）。
- **HTTP 行为可预测**：每连接同时只允许一个在途请求，响应天然保序，省掉重排序队列；输出积压到 64 KiB 就暂停解析，内存不涨。
- **性能要有对照**：同一个网关两条执行路径（线程池 / `--inline` 直通），纯 HTTP（`--no-shm`）同条件 5 轮 A/B 差 **4.87×**——
  结论是「纯 HTTP 小响应下线程池不划算」，保留为可配置而不是删掉，因为它提供过载保护；全链路口径另见 `docs/benchmark.md` §8。

技术栈：C++17 + Linux（epoll ET、timerfd、signalfd、eventfd、POSIX 共享内存 + 命名信号量、termios raw）、
CMake + Ninja、9 个单测共 564 项断言；压测与验收脚本用 Python + 自研 `loadgen`。

## 快速开始

```bash
# 依赖（Ubuntu 22.04）：g++ 11、cmake ≥3.16、ninja、socat、python3；可选 clang++/gdb/valgrind/strace
sudo apt install -y build-essential cmake ninja-build gdb socat curl python3 strace

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build          # 9 个可执行测试 / 564 项断言

bash scripts/run_demo.sh        # 一键跑通 PTY → sensor_proc → 共享内存 → HTTP，并用 curl 打三个接口
bash scripts/env_check.sh       # 环境自检，退出码 = FAIL 项数（本机 FAIL 0 / WARN 4）
```

只想看帧解析、不起 HTTP：`python3 tools/sensor_sim.py --dry-run --mode half`。

> 阶段验收的完整命令与数据在 `docs/stage0-verify.md` … `docs/stage7-verify.md`；
> 进度、冻结契约、踩坑与偏差的唯一真相在 [`docs/HANDOFF.md`](docs/HANDOFF.md)。

## 当前状态

单测 **9 个 / 564 项断言**；仓库已托管在 GitHub（[`dcyclone631-droid/edge-gateway`](https://github.com/dcyclone631-droid/edge-gateway)），
`main` 分支有连续提交历史，GitHub Actions 已执行「常量比对 → 构建 → ctest」并通过（9/9）。
提交前仍建议在本地或 VM 跑一遍 `ctest`，CI 不是本地验证的替代品。

| 阶段 | 内容 | 状态 | 一键验收 | 实测记录 |
|---|---|---|---|---|
| 0 | 环境、协议冻结、工程骨架 | 完成 | `scripts/env_check.sh`（11 项，FAIL 0） | `docs/stage0-verify.md` |
| 1 | 串口采集进程 + 帧解析 + 模拟器 | 完成 | `scripts/verify_stage1.sh` | `docs/stage1-verify.md` |
| 2 | 共享内存 SPSC 环形队列 | 完成 | `scripts/verify_stage2.sh` | `docs/stage2-verify.md` |
| 3 | 单 Reactor + epoll ET | 完成（功能 + 300 s 回归 + **1800 s FD 档**：435 万请求零错、FD 8→8） | `scripts/verify_stage3.sh`、`scripts/run_soak.sh 1800 16 8` | `docs/stage3-verify.md` |
| 4 | HTTP 增量解析 + 部分写 | 完成 | `scripts/verify_stage4.sh` | `docs/stage4-verify.md` |
| 5 | 线程池 + 背压 | 完成 | `scripts/verify_stage5.sh` | `docs/stage5-verify.md` |
| 6 | writev + 系统调用对照 | 完成 | `scripts/verify_stage6.sh` | `docs/stage6-verify.md`、`docs/benchmark.md` |
| 7 | 集成测试 + 并发压测（`--inline` 对照） | 完成 | `scripts/verify_stage7.sh` + `verify_stage7_client.sh` | `docs/stage7-verify.md`、`docs/benchmark.md` |
| 8 | 24 h 长稳 | 完成（86 406 s、2.149 亿请求零错；原批九项判定全过，第 10 项经事后帧计数核对及后续短测验证；FD 8→8、RSS +680 KB） | `scripts/run_soak.sh` + `tools/soak.py` + `build/loadgen` | `docs/soak-24h.md` |
| 9 | 文档与简历证据 | 进行中（随各阶段文档推进） | — | 本文 + `docs/HANDOFF.md` §8 |

可执行程序：`sensor_proc`（串口采集）、`gateway_proc`（HTTP 网关，含线程池/背压，`--inline` 直通）、
`shm_dump`（离线查看队列）、`loadgen`（压测客户端，Linux epoll / Windows select 两套就绪通知，支持 `--latency`）。

## 架构

```text
sensor_sim.py / 真实串口（115200 8N1）
        │  自定义帧  SOF(2) VER(1) TYPE(1) LEN(2) SEQ(4) PAYLOAD(0..512) CRC16(2)
        ▼
  sensor_proc ── termios 原始模式 · 非阻塞读到 EAGAIN · 帧解析 + CRC · 坏帧只丢 1 字节重扫
        │  共享内存 SPSC 环（1024 槽 × 536 B，items/slots 信号量；满则丢新帧 + dropped++）
        ▼
  gateway_proc
   ├─ Reactor 线程：epoll ET · accept/read/write · timerfd（空闲回收）· signalfd · eventfd
   │        │  投递 (Request, Snapshot) 值拷贝 —— 任务里没有 fd
   │        ▼
   │   固定线程池 min(4,nproc)：http::route() 纯函数 → Response
   │        │  完成队列（有界）+ eventfd 回投
   │        ◄┘
   └─ 每连接 inflight=1（响应保序）· 输出积压 64 KiB 高水位暂停解析 · 队列满 → 503/1009
        │  HTTP/1.1 keep-alive（GET + Content-Length）
        ▼
   curl / build/loadgen
```

`--inline` 把中间那层换掉：Reactor 解析出请求后直接 `http::route()` + `send_iovec`，
没有任务队列、完成队列和 eventfd，因此**没有「队列满」这条过载拒绝路径**（`503 + 1009`）；
但 `--no-shm` 下 `/api/latest` 的 `503 + 1001`（无数据）与执行模式无关，inline 照样返回（纯 HTTP 实测快 4.87×，见 `docs/stage7-verify.md`）。

四条硬边界（改代码前先读）：Reactor 独占连接与写操作；工作线程不持有 socket；每连接一个在途请求；
写回只发生在 Reactor。细节见 [`docs/architecture.md`](docs/architecture.md)。

## 接口速查

```bash
curl -s http://127.0.0.1:8080/health
# {"code":0,"data":{"status":"ok","uptime_s":42}}

curl -s http://127.0.0.1:8080/api/latest
# {"code":0,"data":{"seq":1033,"ax":-69,"ay":-71,"az":1049,"heart_rate":93,"spo2":96,"age_ms":37}}
# ax/ay/az 是 int16、单位 milli-g（1 g = 1000），不是 m/s²、也不是浮点；口径见 docs/protocol.md 6.1

curl -s http://127.0.0.1:8080/api/stats
# {"code":0,"data":{"frames_ok":1024,"crc_err":0,"len_err":0,"ver_err":0,"resync_bytes":0,
#  "buf_overflow":0,"payload_err":0,"dropped":0,"queue_pending":0,"queue_capacity":1024,
#  "requests":1310,"bad_requests":4,"active_conns":1,"pool_queue":0,"pool_busy":1,
#  "pool_executed":1310,"pool_rejected":0,"inflight":1,"paused_conns":0,
#  "out_backlog_peak":0,"uptime_s":63}}
```

三个计数字段不是同一个口径（`docs/http-api.md` 3.3 有同样说明）：

- `requests`：**解析成功、进入调度**的请求数（含被 `1009` 拒绝的）；`bad_requests`（400/405/404/413/431 等解析失败）单独累计，**不含在 `requests` 里**；
- `pool_executed`：**已执行完**的任务数（`task()` 返回后才在 worker 里 `++`，正在执行的不算）。
  恒等式是 `requests = pool_executed + pool_rejected + pool_busy + pool_queue`，
  即 `pool_executed = requests − pool_rejected − pool_busy − pool_queue`；
  被 `1009` 拒绝的请求已计入 `requests`，但永远不会进 `pool_executed`（所以不能只减 `inflight`）。
  `--inline` 下没有线程池，该字段恒为 0；
- `frames_ok`/`payload_err`/`buf_overflow` 是采集侧口径（`docs/protocol.md` 6.2）：`payload_err` 指 `TYPE_DATA` 的 `LEN≠8`，`buf_overflow` 指解析缓冲被裁剪的次数。

所以示例里 `requests:1310 / bad_requests:4 / pool_executed:1310` 是自洽的：1310 个进入调度 + 4 个坏请求 = 共收到 1314 个。
`pool_executed` 能等于 `requests`，是因为此刻 `pool_rejected=0`、`pool_queue=0`，且本次 `/api/stats` 的任务虽已在 worker 里（`pool_busy=1`），
但它还没计入 `requests`（快照在自增之前拍）——所以严格写是 `executed + rejected + busy + queue = requests + 1`。

**`1009` 不是 HTTP 状态码**：HTTP 状态是标准的 `503`，`1009` 在 JSON body 的 `code` 字段里
（和 `1001`/`1002` 一样是业务码）。看状态码用 `curl -i`，看业务码看 body。
完整字段口径与错误码表见 [`docs/http-api.md`](docs/http-api.md)。

## 环境与机器口径

| 项 | 值 |
|---|---|
| 建议配置 | 2 vCPU / 4 GB（**未单独验证**，按构建+测试开销估算）；实测机器是 4 vCPU / 3.8 GB，见 `docs/stage0-verify.md` |
| 本文所有实测数字的机器 | **4 vCPU / 3.8 GB KVM**，Ubuntu 22.04.5，kernel 6.8.0-138 |
| 编译器 | gcc ≥ 11（实测 11.4）；clang 只为可选的 Sanitizer 构建准备 |
| C++ 标准 | **C++17**，由 `CMakeLists.txt` 的 `CMAKE_CXX_STANDARD 17` 固定，不跟随编译器默认值 |
| 压测姿态 | **同机**（`127.0.0.1`，客户端与服务端抢同一批核）——引用 QPS 时必须带上这句；独立客户端（Windows→VM）另算，受跨 VM 每包成本限制 |

安装命令见「快速开始」。两个可选项：

- **`bpftrace`**：需要 root / `CAP_BPF`。本 VM 的 `sudo` 要密码（`sudo -n true` 失败），所以阶段 6 的实测用 `strace`；
  `scripts/bpftrace_send.bt` 保留，有 root 时可原样运行。
- **`socat`**：没有时验收脚本自动改用 `tests/integration_pty.py`（`pty.openpty()`），只是少了手工演示用的那对 `/dev/pts`。
- **`wrk`**：本 VM 装不上（不在 apt 源、snap 也不可用）→ 压测统一用自带的 `build/loadgen`。

## 构建选项（Sanitizer，可选）

常规构建命令见「快速开始」。两套 Sanitizer 构建互斥：

```bash
cmake -S . -B build-asan -G Ninja -DEDGE_SANITIZE=ON    # ASan + UBSan，Debug
cmake -S . -B build-tsan -G Ninja -DEDGE_TSAN=ON        # TSan，本 VM 需 setarch -R 关 ASLR
cmake --build build-asan && cmake --build build-tsan
```

TSan 的定位：**只用于涉线程的单元**（`thread_pool`、`router` 的 4 线程 × 500 次并发用例、阶段 5 的回投路径；结论与那个 libtsan 误报的规避方式见 `docs/stage5-verify.md` 的 Sanitizer 节），
常规验收不跑 TSan——它会把 6 s 的压测轮拖成分钟级，不适合放进脚本。

## 测试

```bash
cd build && ctest --output-on-failure -V
```

9 个可执行测试、564 项断言（括号内为项数，按阶段归档）：

| 阶段 | 测试 | 内容 |
|---|---|---|
| 0 | `crc16`(22) | CRC 向量、示例帧、端序读写、常量自洽 |
| 1 | `frame_parser`(64) | 任意切分 / 逐字节 / 粘包 / 坏 CRC / 超长 LEN / 垃圾字节 / 版本不符 / LEN=0 / 512 B payload / **缓冲下限保护（cap 被抬到 524，`buf_overflow` 不误报）** / 10 万帧随机分块 |
| 2 | `shm_ring`(48) | 基本往返 / 队列满丢帧计数 / pop 超时 / 跨进程 100 万帧 / 残留清理 / 二次挂载 |
| 3 | `event_loop`(34) | ET 分发 / 同 fd 重注册（gen 防护）/ 读循环 / 部分写偏移 / 空闲判定 |
| 4 | `http_parser`(62) | 任意分段 / 粘包 / 头体上限 / TE 拒绝 / keep-alive 语义 / 错误码 |
| 4 | `partial_write`(27) | 小 SNDBUF 强制部分写、iovec 偏移、积压追加顺序 |
| 5 | `router`(33) | 三个接口 + 全部错误码 + 同一快照逐字节一致 + 4 线程 × 500 次并发无差异 |
| 5 | `thread_pool`(258) | 默认线程数 / 有界队列满则拒绝 / 限时停止与 detach / eventfd 唤醒 / 有界阻塞 push / close 唤醒 |
| 6 | `send_modes`(16) | `writev` 与 `two-send` 逐字节一致 / 部分写仍完整有序 / 中途切换模式不重不漏 |

另外几个「非单测」的检查：

```bash
python3 tools/check_protocol_consts.py     # protocol.md ↔ protocol.h 数值比对（5 个长度常量 + CRC poly/init）
python3 tools/frame_codec.py --selftest    # Python 侧 CRC / 组帧与 C++ 一致
python3 tests/e2e_pipeline.py --sensor build/sensor_proc --gateway build/gateway_proc
                                           # 端到端：PTY → sensor_proc → 共享内存 → HTTP + soak.py（13 项断言，含坏载荷 LEN≠8）
python3 tools/check_docs_consistency.py    # README 声称的产物/数字是否还能在仓库里对上（路径 + 表格列数 + 跨文档数字）
```

`check_protocol_consts.py` 已接入 CI（退出码 = 不一致项数），负向用例（把文档里的 512 改成 511）验证过能抓到。
`check_docs_consistency.py` 是同一思路的文档版：改完文档、删了脚本或改了数字就顺手跑一次，
它只抓机械漂移（引用了不存在的文件、表格列数不齐、单测总数对不上），不判断结论对不对。

CI 现状（`.github/workflows/ci.yml`）：已接入 GitHub Actions，push 到 `main` 会跑「常量比对 → 构建 → ctest」，首次运行已通过（9/9）。
端到端脚本需要 socat/PTY/固定端口，不进 CI 以免 flaky；它们仍以本地/VM 的 `logs/stage*` 为准。

## 分阶段验收

每个阶段一个脚本：`构建 → 单测 → 端到端 → 断言 → 生成报告`，**退出码 = 失败项数**，
产物落在 `logs/stageN-<时间戳>/report.md`。命令与逐项数据见对应的 `docs/stage*-verify.md`，这里只给入口。
每轮跑完的原始日志留在 VM 的 `logs/stageN-<时间戳>/`（**不入库**），批次清单与「哪批是基线」见 [`docs/logs-index.md`](docs/logs-index.md)。

| 阶段 | 脚本 | 一句话看什么 |
|---|---|---|
| 0 | `bash scripts/env_check.sh` | 环境 11 项，本机 `FAIL 0 / WARN 4` |
| 1 | `bash scripts/verify_stage1.sh` | PTY 5 种模式 + 10 万帧 + ASan/UBSan，13 项，约 1 min |
| 2 | `bash scripts/verify_stage2.sh` | 10 万帧零丢弃零乱序；满队列丢帧计数；`kill -9` 残留自愈 |
| 3 | `bash scripts/verify_stage3.sh`；1800 s 档用 `bash scripts/run_soak.sh 1800 16 8` | 单次/1B 分段/64×25/空闲回收/FD 稳定/SIGTERM + 1800 s 全链路（失败项 0） |
| 4 | `bash scripts/verify_stage4.sh` | 13 项 HTTP 语义 + 采集暂停 5 s + `--no-shm` 降级 |
| 5 | `bash scripts/verify_stage5.sh` | 并发 8/32/128 零错配 + 慢客户端 + 背压触发/解除 + 限时退出 |
| 6 | `bash scripts/verify_stage6.sh` | `writev` vs 两次 `send` 的 A/B（3 轮中位）与系统调用计数 |
| 7 | `ROUNDS=5 bash scripts/verify_stage7.sh` | `--inline` A/B → 16/64/128 扫描 → 多 Reactor 实验 → 端到端 |
| 7 | `ROUNDS=5 bash scripts/verify_stage7_client.sh` | 独立客户端（另一台机器）同条件扫描 |

阶段 0 之外都可以单独重跑；`verify_stage7.sh` 需要 ssh 到 VM 的配置（见脚本头部），
`verify_stage7_client.sh` 在客户端机器上跑、通过 ssh 驱动 VM 上的网关。

### 代表性结果（完整表在 [`docs/benchmark.md`](docs/benchmark.md)）

**发送路径 A/B**（阶段 6，16 连接 × 8 在途，每模式 3 轮中位数）

| 指标 | `writev` | `two-send` | 差值 |
|---|---:|---:|---:|
| 吞吐 | 5795 QPS（5703–5921） | 5066 QPS（4923–5117） | **−12.6%** |
| 网关 CPU/请求 | 197.3 µs（193.1–204.9） | 223.0 µs（218.9–231.9） | **+13.0%** |
| 系统调用/响应 | 1.000（1178/1178） | 2.000（1732/866） | **2.00×** |

> 系统调用行来自单独的 strace 轮（只有 294 QPS，因为逐次记录开销极大），**不能和 QPS 横着读**。

**执行模式 A/B**（阶段 7，同机纯 HTTP `--no-shm`，16 连接 × 8 在途，5 轮中位数）

| 指标 | pool（默认） | `--inline` | 差值 |
|---|---:|---:|---:|
| QPS | 5 808.8 | **28 299.4** | **4.87×** |
| CPU/请求 | 198.5 µs | 34.0 µs | **−82.9%** |
| P50 / P95 / P99 | 22.3 / 25.2 / 26.4 ms | 4.6 / 7.1 / 8.4 ms | P99 −68% |

同机扫描（inline）：16/64/128 × p8 → 30.4k / 27.6k / 32.1k QPS，`CPU/请求 × QPS ≈ 1 核`，
即**单 Reactor 打满一个核**；两进程实验 59.7k（2.16×）说明加 Reactor 能近线性扩展，
但那不是单端口 `SO_REUSEPORT` 的验证（见 `docs/stage7-verify.md` §3 的实验条件）。

**结论的方向**：纯 HTTP（`--no-shm`）的 ≈330 B 小响应下，线程池是负收益，`--inline` 快 4.87×；
默认仍走 pool，因为它提供队列满时的 `503/1009` 过载保护，而 inline 没有这条路径。
全链路 pool 修复每请求信号量争用后，两轮均值为 5 746.8 QPS；修复后尚未复测全链路 inline，不能外推 4.87×。

### 阶段 8 / 9 当前状态

| 阶段 | 状态 | 入口 |
|---|---|---|
| 8 | **已完成 24 h 长稳**：86 406 s、2.149 亿请求零错、FD 8→8、RSS +680 KB。原批执行九项判定；现行脚本已增至十项，第 10 项由原批帧计数事后核对并在后续短测中验证 | `scripts/run_soak.sh` + `tools/soak.py` + `build/loadgen`，报告见 `docs/soak-24h.md` |
| 9 | **进行中**：数字只来自实测日志，文档随新增证据继续收尾 | 本文 + `docs/HANDOFF.md` §8 + `docs/stage*-verify.md` |

## 联调（阶段 1~7 已可用）

不想开五个终端就一键跑：

```bash
bash scripts/run_demo.sh            # 默认 300 帧、端口 8080
bash scripts/run_demo.sh 2000 9090  # 帧数、端口可改
```

它自己做完「构建 → socat 建 PTY → 起 sensor_proc → 等队列 → 起 gateway_proc → 喂帧 → curl 三个接口」，
逐项打 `[ OK ]/[FAIL]`，**退出码 = 失败项数**（2026-11-30 实测：`seq=298`、`frames_ok=297`、三个接口全 200）。
手动分终端跑法如下：

```bash
# 终端 1：造两个虚拟串口，记下打印出的两个 /dev/pts/N
socat -d -d pty,raw,echo=0 pty,raw,echo=0
# 例：/dev/pts/3 <-> /dev/pts/4

# 终端 2：采集端（先起，创建共享内存队列）
./build/sensor_proc --device /dev/pts/3 --shm edge-gateway --stats-ms 2000

# 终端 3：HTTP 网关（--threads/--queue 控线程池，--sndbuf 做背压实验，--send-mode 做发送对照，
#        --inline 走「Reactor 内直接路由」的直通模式，纯 HTTP 实测比线程池快 4.87×）
./build/gateway_proc --port 8080 --threads 2 --queue 512

# 终端 4：模拟器，500 帧/s 灌 10000 帧 ≈ 20 s（默认 50 帧/s 要 200 s，别以为卡死）
python3 tools/sensor_sim.py --device /dev/pts/4 --rate 500 --count 10000

# 终端 5：压测（16 连接 × 8 在途，6 s）
./build/loadgen --port 8080 --conns 16 --pipeline 8 --seconds 6
```

期望（normal 模式）：`ok=10000`，`crc_err=0 len_err=0 ver_err=0 resync=0`。

带宽核算（决定 `--rate` 能不能开到 500）：`sensor_sim.py` 的 `TYPE_DATA` payload 固定 **8 B**，
整帧 = 10 头 + 8 payload + 2 CRC = **20 B**；每 100 帧插 1 个 12 B 心跳，平均 ≈ 19.9 B/帧。
500 帧/s × 20 B = **10 KB/s < 115200 8N1 的 11.5 KB/s**，仍在链路容量内。
（默认 50 帧/s 只有 1 KB/s，但要跑 200 s 才到 10000 帧——所以演示时提到 500。）

故障注入（每项只应影响对应计数）：

```bash
python3 tools/sensor_sim.py --device /dev/pts/4 --mode badcrc --count 1000   # ~10% 坏帧
python3 tools/sensor_sim.py --device /dev/pts/4 --mode half   --count 1000   # 半帧跨批
python3 tools/sensor_sim.py --device /dev/pts/4 --mode sticky --rate 200     # 粘包，持续发送，Ctrl-C 结束
python3 tools/sensor_sim.py --device /dev/pts/4 --mode noise  --count 1000   # 垃圾字节重同步
```

不接串口也能看帧：`python3 tools/sensor_sim.py --dry-run --mode half`。

## 排障（现场演示兜底）

| 现象 | 先做这一步 |
|---|---|
| 采集端启动报「队列已存在」/ 打开失败 | **先停掉所有用这个 shm 的进程**（`pgrep -x sensor_proc` / `pgrep -x gateway_proc`），再 `rm -f /dev/shm/edge-gateway /dev/shm/sem.edge-gateway-*`。不停就删，旧进程还map着同一块内存、新进程又建了一个同名对象，两边会各写各的（`frames_ok` 恒 0） |
| 端口被上一次的进程占着 | `pkill -x gateway_proc`（用 `-x` 精确匹配进程名；`pkill -f` 会匹配到 ssh 命令行把自己杀掉） |
| `/api/latest` 恒 1001 | 先看网关启动日志有没有「已挂载队列」；再 `./build/shm_dump --shm edge-gateway` 看队列里有没有数据 |
| 压测数字明显偏低 | 确认客户端和服务端是否同机、有没有别的进程在抢 CPU（本文数字都是同机 4 vCPU 口径） |

## 文档导航

- 交接与进度：[`docs/HANDOFF.md`](docs/HANDOFF.md)（进度表、冻结契约、踩过的坑、**与原方案的偏差 §9**）
- 协议规范：[`docs/protocol.md`](docs/protocol.md)（帧协议 v1，已冻结）
- HTTP 接口：[`docs/http-api.md`](docs/http-api.md)（v1.1：阶段 4 冻结 v1，阶段 5 增补 `1009` 与 7 个统计字段）
- 架构说明：[`docs/architecture.md`](docs/architecture.md)
- 压测报告：[`docs/benchmark.md`](docs/benchmark.md)（执行模式 × 并发 × 链路三维：pool/inline A/B、16/64/128 扫描、全链路 vs 纯 HTTP、P50/P95/P99、独立客户端；曾误判「帧处理占 58% 吞吐」，后定位为每请求信号量锁争用并修复）
- 阶段验收：[`docs/stage0-verify.md`](docs/stage0-verify.md) … [`stage7-verify.md`](docs/stage7-verify.md)（每阶段一份，含命令、断言与实测数字）
- 验收日志索引：[`docs/logs-index.md`](docs/logs-index.md)（VM 上 23 个 `logs/stage*` 目录 → 阶段/结论/哪批是基线；`logs/` 不入库，重建机器后靠它说清来龙去脉）
- 长稳报告：[`docs/soak-24h.md`](docs/soak-24h.md)（24 h 实测：2.149 亿请求零错、FD 8→8、RSS +680 KB、帧链路零丢帧；§4 记录一次宿主侧吞吐阶跃）
- 讲解提纲：[`docs/interview-notes.md`](docs/interview-notes.md)（现场演示/面试的话术与必答问题）
- **第三方验收指南**：[`docs/acceptance.md`](docs/acceptance.md)（给外部评审或 AI 的证伪清单：10 条静态审计、全量复现步骤、提修改意见的四层框架与四件套）

## 目录

```text
include/common/   protocol.h（协议常量唯一来源）、crc16.h
include/serial/   frame_parser.h、serial_port.h
include/ipc/      shm_layout.h（布局已冻结）、shm_ring.h（SPSC 队列）
include/net/      event_loop.h（epoll ET）、connection.h（含 SendMode 对照）
include/http/     http_parser.h、http_response.h、router.h（纯函数 + Snapshot）
include/thread/   thread_pool.h（有界队列）、completion_queue.h（eventfd 回投）
src/serial/       frame_parser.cpp、serial_port.cpp、sensor_main.cpp（采集进程）
src/ipc/          shm_ring.cpp、shm_dump_main.cpp
src/net/          event_loop.cpp、connection.cpp、gateway_main.cpp（Reactor + 池 + 背压 + 定时器）
src/http/         http_parser.cpp、http_response.cpp、router.cpp
src/thread/       thread_pool.cpp
tests/            9 个单测 + test_check.h + integration_pty.py + e2e_pipeline.py
tools/            sensor_sim.py、frame_codec.py、split_request.py、soak.py、sample_stats.sh、
                  check_stage3/4/5.py、check_protocol_consts.py、loadgen.cpp（压测客户端）
scripts/          env_check.sh、run_demo/bench/soak.sh、verify_stage1~7.sh、
                  verify_stage7_client.sh、bpftrace_send.bt
.github/          workflows/ci.yml（常量比对 + 构建 + ctest）
LICENSE           MIT
docs/             HANDOFF / protocol / http-api / architecture / benchmark /
                  stage1~7-verify / soak-24h / interview-notes
```

没有独立的 `timer_queue.cpp`：单 Reactor 只有一个 timerfd，「每秒扫空闲连接」就是 `gateway_main.cpp` 的 `on_tick()`。

## 已知限制

- 仅 Linux（termios / epoll / 共享内存 / eventfd）。
- HTTP 仅 GET + Content-Length + keep-alive，无 TLS/HTTP2/chunked 与鉴权。
- 共享内存容量固定，不支持动态扩容；SPSC 只允许**一个消费者**，别同时起两个网关挂同一个 `--shm`。
- 单 Reactor：压测期 Reactor 线程占**网关进程自身 CPU** 的 74%（= `/proc/<pid>/task/*/stat` 里主线程 tick ÷ 全线程 tick，
  6 s 窗口；进程合计约 1.14 核，即 4 vCPU 整机的 28%）。纯 HTTP inline 实验中两个网关进程合计 59.7k QPS = 单进程 **2.16×**，
  证明有扩展空间；但修复后全链路 pool 离纯 HTTP inline 单核上限仍有约 5 倍余量，当前没有实施多 Reactor 的收益前提，暂缓（`docs/benchmark.md` §8.5）。
- 压测为同机口径，QPS 不代表独立服务器性能；`benchmark.md` 里的绝对数字只对这台 4 vCPU VM 成立。
- 压测客户端与延迟分位：wrk 在本机不可用（不在 apt 源、snap 不可用），统一用自带 `loadgen`；
  自阶段 7 起它出 P50/P95/P99（`--latency`，按连接内 FIFO 配对算 RTT 到响应头首字节），
  但 RTT 含客户端侧排队，pipeline=8 时不是「服务端处理时间」。
- `--sndbuf` 是压测用的实验开关（把 SO_SNDBUF 压小以逼出应用层积压），不是线上配置项。

## 与原方案的偏差

原方案指 `项目二实施方案.md`（需求侧文档，不随代码更新）。**唯一登记处是 [`docs/HANDOFF.md` §9](docs/HANDOFF.md)**
（每条含「原条款 / 实际做法 / 原因 / DoD 折算」）；方案 §11 与本文都只做导航，不重复维护条目。

| 偏差类别 | 涉及条目 | 去哪看 |
|---|---|---|
| 工具替代 | `wrk` → 自带 `loadgen`；`bpftrace` → `strace` 逐次计数 | HANDOFF §9 #2、#3 |
| 流程与形式 | 每阶段一次提交 → 时间线证据；TSan 范围收窄；30 min FD 档并入阶段 8 | #1、#4、#6 |
| 覆盖与口径 | `protocol.md` 常量改脚本比对；阶段 6 延迟分位推迟到阶段 7 补齐；阶段 4/6 的 writev 职责重叠；独立客户端只作方向性证据 | #5、#7、#11、#10 |

规矩：原计划被现实替换时，先改 HANDOFF §9，再改方案 §11 与 README 的指针；三处只允许一个条目表。
