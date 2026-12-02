# 交接文档（HANDOFF）

> 新会话第一件事：读本文件 + `docs/protocol.md`，然后从「下一步」继续。
> 本文件在每个阶段结束时更新；它是唯一的状态真相，聊天记录不算。

## 0. 一句话

从零实现 C++/Linux「边缘数据采集网关」：串口采集 → 共享内存 SPSC 队列 → 单 Reactor epoll ET HTTP 网关（`inflight=1` + 固定线程池 + 有界背压），配套压测/长稳/证据，用于简历与现场讲解。

## 1. 环境与路径

| 项 | 值 |
|---|---|
| 本机工程 | Windows 宿主机上的工程副本（Git Bash 里操作；路径因机器而异） |
| VM 工程 | `~/work/project-2`（同步方式：`tar -czf - . \| ssh ubuntu-vm 'tar -xzf - -C ~/work/project-2'`） |
| VM 访问 | `ssh ubuntu-vm`：在 `~/.ssh/config` 里配别名 + 免密公钥。**具体地址、用户名、私钥文件名不入库**（换机器就变），脚本只依赖别名 |
| VM 规格 | Ubuntu 22.04.5，4 vCPU / 3.8 GB，kernel 6.8 |
| VM 工具 | g++ 11.4、clang++ 14、cmake 3.22.1、ninja 1.10.1、git 2.34、curl 7.81、socat 已装齐（`env_check.sh` = FAIL 0）；sudo 需密码，装包前先确认 |
| 构建 | `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build` |
| 网关参数 | `--threads 0`（0=min(4,nproc)）、`--queue 1024`（任务队列上限）、`--shutdown-ms 2000`、`--sndbuf 0`（>0 时压小 SO_SNDBUF，仅压测/背压实验用）、`--send-mode writev\|two-send`（阶段 6 对照实验）、`--inline`（阶段 7 对照：Reactor 内直接路由，不建线程池）、`--shm/--no-shm` |
| 压测工具 | `build/loadgen`（单线程 epoll，`--conns --pipeline --seconds`）；VM 上 **没有 wrk**，Python 客户端只有 ~2k QPS |

## 2. 进度

> **当前开发指令（改代码或改文档前先读这五条）**
>
> 1. 不改已冻结的协议（`docs/protocol.md`）与共享内存 ABI（`include/ipc/shm_layout.h`）；改了常量先跑 `tools/check_protocol_consts.py`。
> 2. 阶段 3 的 1800 s FD 档与阶段 8 的 24 h 长稳均已完成（`logs/soak-20261130-193606`、`logs/soak-20261201-110346`）；后续再跑长稳时，仍不在同一台 VM 上并行压测。
> 3. 性能结论必须能落到 `logs/` 的原始日志 + ≥3 轮数据，单轮不算；引用时必须写明同机/独立客户端。
> 4. 没实际验收过的任务，不许在 README 或本文件里写「完成」——写「完成（X 待补）」。
> 5. 改完文档跑 `python3 tools/check_docs_consistency.py`，退出码必须为 0。

| 阶段 | 内容 | 状态 | 证据 |
|---|---|---|---|
| 0 | 环境、协议冻结、骨架 | 完成 | `docs/protocol.md`、`tests/test_crc16.cpp`(22 项)、`docs/stage0-verify.md`（FAIL 0 / WARN 4） |
| 1 | 串口采集 + 帧解析 + 模拟器 | 完成 | `tests/test_frame_parser.cpp`(64 项)、`docs/stage1-verify.md` |
| 2 | 共享内存 SPSC 队列 | 完成 | `tests/test_shm_ring.cpp`(48 项)、`docs/stage2-verify.md` |
| 3 | 单 Reactor + epoll ET | 完成（功能 + 300 s 回归 + **1800 s FD 档**：435 万请求零错、FD 8→8） | `tests/test_event_loop.cpp`(34 项)、`docs/stage3-verify.md` |
| 4 | HTTP 增量解析 + 部分写 | 完成 | `tests/test_http_parser.cpp`(62)、`test_partial_write.cpp`(27)、`docs/stage4-verify.md` |
| 5 | 线程池 + 背压 | 完成 | `tests/test_thread_pool.cpp`(258)、`test_router.cpp`(33)、`docs/stage5-verify.md` |
| 6 | writev + 系统调用对照 | 完成 | `tests/test_send_modes.cpp`(16)、`docs/stage6-verify.md`、`docs/benchmark.md` |
| 7 | 集成测试 + 并发压测（`--inline` 对照） | 完成 | `docs/stage7-verify.md`、`tests/e2e_pipeline.py`、`scripts/verify_stage7*.sh`、`docs/benchmark.md` |
| 8 | 24 h 长稳 | **完成**（2026-12-02 11:03，失败项 0） | `docs/soak-24h.md`、`logs/soak-20261201-110346` |
| 9 | 文档与简历证据 | 进行中 | README / docs/ |

### 2.1 时间线（可核对，不靠回忆）

Git 历史没有回填（见 §9 第 1 条），所以**每阶段的完成凭据是 `logs/stageN-<时间戳>/` 里的报告**，
目录名即时间。最近一次验收（VM `~/work/project-2/logs/`）：

| 阶段 | 最近一次验收目录 | 结论 |
|---|---|---|
| 1 | `stage1-20261129-184925` | 失败项 0（整脚本 64 s，13 项断言） |
| 2 | `stage2-20261129-174339` | 失败项 0（`got=100000 gaps=0`） |
| 3 | `stage3-20261129-165726` | 失败项 0 |
| 3（1800 s） | `soak-20261130-193606` | 失败项 0（435 万请求零错、FD 8→8、RSS +616 KB） |
| 4 | `stage4-20261129-185206` | 失败项 0（15 项汇总 / 13 项 HTTP 明细，含采集暂停） |
| 5 | `stage5-20261129-171223` | 失败项 0 |
| 6 | `stage6-20261129-172445` | 失败项 0（3 轮中位数） |
| 7 | `stage7-20261129-182837` | 失败项 0（A/B 与扫描各 5 轮；独立客户端 `logs/stage7-client-20261129-182011`） |
| 8（24 h） | `soak-20261201-110346` | 失败项 0（86 406 s / 24 h，2.149 亿请求零错，健康 288/288，FD 8→8，RSS +680 KB） |

> 上表只列**基线**批次。全部 23 个目录（含 3 个先失败后修的批次）见 [`docs/logs-index.md`](../logs-index.md)；
> `logs/` 在 `.gitignore` 里，原始日志不入库，重建 VM 后靠那份索引说清来龙去脉。

### 2.2 仓库初始化（已完成，历史不回填）

仓库已在验收机 `~/work/project-2` 初始化：2026-11-30 一次性 bootstrap（`8e8a194`），
之后每次实质性改动单独提交，并已推送到 GitHub（`dcyclone631-droid/edge-gateway`）；当前 HEAD 以 `git log` 为准，CI 已生效并跑通首次构建 + 9/9 单测。

历史**不回填**：阶段 0~7 的验收日志在 bootstrap 之前就已完成，不要把历史改写成 8 个提交——那是假证据。
时间线证据以本文件 §2.1 + `docs/logs-index.md` 为准。CI 已生效，后续 push 会继续触发构建与单测。

> 2026-11-30 只动了测试与文档（新增 `frame_parser` 缓冲下限 5 项、`e2e` 坏载荷 2 项、`sensor_sim --mode badlen`），
> **产品代码零改动**，所以性能数字仍取 11-29 那批，没有第三套口径。单测从 559 → 564、e2e 从 11 → 13 项。

阶段 0 的 `logs/` 产物是两个 `env_check.log`（`stage0-20261130-161639` / `stage0-20261130-163010`，无 `report.md`），以 `docs/protocol.md` 冻结与 `tests/test_crc16.cpp` 为准。

一键验收脚本：`scripts/env_check.sh`、`verify_stage1.sh` ~ `verify_stage7.sh`
（阶段 7 的独立客户端另跑 `verify_stage7_client.sh`，必须在**客户端那台机器**上执行）。

## 3. 已冻结的契约（改之前先想清楚）

1. **帧协议**（`docs/protocol.md` + `include/common/protocol.h` 数值必须一致）
   - SOF `AA 55` / VER `01` / TYPE / LEN(LE，payload 字节数，≤512) / SEQ(LE) / PAYLOAD / CRC16(LE)
   - CRC-16/CCITT-FALSE，覆盖 `VER..PAYLOAD`（8+LEN 字节），**不含 SOF**
   - 向量：`"123456789"→0x29B1`、`{0x00}→0xE1F0`、示例帧 `AA550101080001000000010203040506070860F2`→`0xF260`
   - 长度：`kHeaderLen=10`、`kMaxFrameLen=524`、`kRxBufferCap=1024`（后两者不是一回事）
   - 解析错误**只丢 1 字节**重扫
2. **共享内存**（`include/ipc/shm_layout.h`）：1024 槽 × 536 B；`push` 满则丢新帧 + `dropped++`，永不阻塞；数据可见性靠 `write_idx` release / `read_idx` acquire；`destroy()` 只由生产者调；`create()` 入口先清残留。
3. **Reactor**（`include/net/*.h`）：ET 读循环到 EAGAIN；`epoll_event.data = gen<<32 | fd` 防 fd 复用；关闭走 `pending_close_` 延迟销毁；`send(MSG_NOSIGNAL)`。
4. **HTTP 接口**（`docs/http-api.md` **v1.1**）：三个 GET 接口 + 统一 `{"code","data","msg"}`；错误码 1001 无数据(503) / 1002 非法(400) / 1003 方法(405) / 1004 路径(404) / 1005 体超限(413) / 1006 头超限(431) / 1008 TE 不支持 / **1009 过载(503，阶段 5 增补)**；头 8 KiB、体 64 KiB；错误响应一律关闭连接。v1.1 只增不改（加 1009 与 7 个统计字段），v1 客户端不用改。
5. **PAYLOAD 编码**（`docs/protocol.md` 6.1）：`TYPE_DATA` 的 LEN 必须为 8，`ax/ay/az` int16 LE（milli-g）+ `heart_rate` u8 + `spo2` u8；`TYPE_HEARTBEAT` 的 LEN=0 且**不进队列**（Slot 无 TYPE 字段，混入会被判畸形）。
6. **并发模型**（阶段 5 冻结，`include/thread/*`、`include/http/router.h`）
   - Reactor 线程**独占**：连接表、解析器、共享内存消费者、全部统计计数。
   - 工作线程只拿到 `(Request, Snapshot)` 值拷贝，调 `http::route()` 纯函数；**不碰 fd / conns_ / ring_ / latest_**。
   - 完成结果经 `CompletionQueue<Completion>` + `eventfd` 回投，由 Reactor 统一 `send_iovec`。
   - 每连接 `inflight_id != 0` 时不再喂解析器 → 响应天然保序，不要加「重排序队列」。
   - 任务队列满 → 立刻 `503 + code 1009` 并关连接（拒绝，不排队）。
   - 输出积压 ≥ 64 KiB 停解析、≤ 16 KiB 恢复（滞回）；恢复由迭代钩子驱动，**不能只靠 EPOLLIN**。
7. **发送路径**（阶段 6，`include/net/connection.h`）
   - `SendMode{Writev, TwoSend}` 只允许改变系统调用/拷贝次数，**字节流必须逐字节一致**（`test_send_modes` 守着这条）。
   - `Writev` 在「已有积压 / 部分写」时会退化成缓冲追加 + `send`，这是正常路径，别当成 bug 去"优化"掉。
   - 默认 `Writev`；`--send-mode two-send` 只是对照实验的开关，不是线上配置。
8. **执行模式**（阶段 7，`src/net/gateway_main.cpp`）
   - `--inline`：Reactor 内直接 `http::route` + `send_iovec`，不建线程池/完成队列/eventfd。
   - 对外语义必须与 pool 版一致：保序（每连接单在途）、keep-alive、背压滞回、错误码。
   - 唯一差别是**没有「线程池任务队列满」这条过载拒绝路径**（`503 + code 1009`），因为没有队列可满；
     `--no-shm` 下 `/api/latest` 的 `503 + code 1001` 是独立的「无数据」路径，**与执行模式无关，inline 照样返回**。
   - `--inline` 下 `/api/stats` 的 `pool_queue/pool_busy/pool_executed/pool_rejected` 恒为 0，字段集合不变。
   - **默认仍是 pool**：纯 HTTP（`--no-shm`）下 inline 快 4.87×，但它把慢处理直接压在 Reactor 上，没有过载保护。别因为快就改默认。
9. **不做**：TLS/HTTP2/chunked/鉴权/前端。多 Reactor：纯 HTTP 双进程实验显示 2.16× 扩展性，但当前全链路 pool 场景无实施收益前提，**暂缓**（见 `docs/benchmark.md` §8.5）。

## 4. 阶段 7 已闭合 / 阶段 8 待办

### 4.1 阶段 7 交了什么（细节见 `docs/stage7-verify.md`）

| 原待办 | 结果 |
|---|---|
| `--inline` 对照，量化线程池是否负收益 | **负收益（纯 HTTP `--no-shm` 口径）**：同机 16×8、5 轮中位数 pool 5 808.8 QPS / inline 28 299.4 QPS（4.87×），CPU/请求 198.5→34.0 µs，P99 26.4→8.4 ms。默认仍是 pool（保留过载保护），`--inline` 作为可配置项 |
| 独立客户端 16/64/128 扫描 + 延迟分位 | 同机扫描（128×8 = 32.1k QPS）已补进 `benchmark.md`；独立客户端（Windows→VM）只到 22k，原因可测（每包 ≈80 µs 跨 VM 成本），只作方向性证据 |
| `loadgen --latency` | 已实现（每请求 RTT + P50/P95/P99），并补 `--rcvbuf`、`--host` 与 Windows 编译分支 |
| `soak.py` + `integration_pty.py` 串成端到端 | `tests/e2e_pipeline.py`，pool/inline 各一遍全 PASS，13 项断言（含坏载荷 `payload_err` 正向路径） |
| 多 Reactor 决策 | 2 进程实验 59 663 QPS = **2.16×** 单进程（纯 HTTP 口径）→ 扩展性成立；修复后全链路场景暂无收益前提，**暂缓** |
| `docs/stage7-verify.md` + `scripts/verify_stage7.sh` | 已产出（另有 `verify_stage7_client.sh`） |

### 4.2 下一步（带完成定义）

| 优先级 | 任务 | 完成定义（DoD） | 状态 | 证据落点 |
|---|---|---|---|---|
| ~~P0~~ | 阶段 3 的 1800 s FD 档 | 435 万请求零错、FD 8→8、RSS +616 KB、九项判定全 PASS | ✅ **完成**（2026-11-30 20:06，`logs/soak-20261130-193606`） | `docs/stage3-verify.md` |
| ~~**P0**~~ | 24 h 长稳 | 同上（1800 s 那行的判据 + 跑满 86400 s） | ✅ **完成**（2026-12-02 11:03，86 406 s，2.149 亿请求零错；原批执行九项判定全过，第 10 项帧链路由事后帧计数核对并在后续短测中验证；期间一次 −12.7% 吞吐阶跃归因宿主 CPU 频率，不影响稳定性判定） | `docs/soak-24h.md`、`logs/soak-20261201-110346` |
| **P1** | 多 Reactor / `SO_REUSEPORT` | 单进程多 Reactor 跑通，同条件吞吐 ≥ 1.8× 单 Reactor，且 `/api/stats` 聚合正确、SPSC 消费者归属明确 | **暂缓**：纯 HTTP 双进程 2.16× 证明扩展性，但当前全链路 pool 离单核上限约 5 倍，无实施收益前提 | `docs/stage7-verify.md` §3、`docs/benchmark.md` §8.5 |
| **P2** | TSan 小规模复跑 | 加多 Reactor 前，`setarch -R` 下跑 thread_pool + router 并发用例，无报告 | 可选 | `docs/stage5-verify.md` Sanitizer 节 |

顺序理由：**1800 s 是 24 h 的前置门槛**——30 min 内 FD 就开始漂移的话，跑 24 h 只是把问题放大 48 倍。

2026-11-30 为这两项把工具补齐了（之前直接跑 24 h 会失败，原因见 §5 前五条）：

| 改动 | 为什么 |
|---|---|
| `loadgen --rtt-cap`（蓄水池采样，默认 100 万） | 原来 RTT 全量入 vector，24 h 要 6.9 GB → OOM |
| `loadgen --progress 60`（每窗口一行） | 原来只在结束时打印一行，24 h 中途零可见性 |
| `soak.py --load none` + `--csv` | 它的自带负载每请求新建连接，24 h 堆 12 万 TIME_WAIT；长跑改成只采样 |
| `soak.py` RSS 判据改「终点差 + 前1/3→后1/3 趋势」 | 只看终点差会把 glibc arena 正常增长判成泄漏 |
| `run_soak.sh` 重写 | 原来是 stub（还在引用 wrk 与不存在的编排），现在含 PTY→sensor→shm→网关全链路 + 采样 + 健康检查 + 十项判定（2026-12-02 补第 10 项「帧链路零丢帧」） |

多 Reactor 的实现要点（决定动手前先读）：

- 每个 Reactor 独立 `epoll` + 独立 listen fd，多个 listen fd 用 `SO_REUSEPORT` 绑同一地址，
  **连接由内核在 listen socket 之间分配**——普通 `SO_REUSEPORT` 不是「按源地址 hash」，那是应用层策略；
  需要自定义时才评估 `SO_ATTACH_REUSEPORT_EBPF`。
- **共享内存 SPSC 只允许一个消费者**：要么每 Reactor 一个队列，要么保留单消费者 + 内部转发，这是主要设计成本。
- 统计要聚合（每 Reactor 一份，`/api/stats` 求和），`inflight`/`paused_conns` 这类瞬时量直接相加。
- 已做的「两进程 × 64×8 = 2.16×」是**吞吐扩展性证据**，不是单端口多 Reactor 的验证：
  那两个进程各用 18097/18098、各接一个客户端、各挂独立 `--no-shm`，**没有用 `SO_REUSEPORT`**。

## 5. 已知坑（踩过的，别重复踩）

| 坑 | 结论 |
|---|---|
| PTY/USB 拔线后 `read` 返回 0 且 `poll` 报 `POLLHUP` | 必须当 `EIO` 断链处理，否则采集进程 100% CPU 空转 |
| `feed()` 单批数据 > 缓冲上限 | 必须按剩余空间分片喂入并即时解析，否则丢未解析帧（曾丢 3.6%） |
| TSan 在本 VM 默认报 `unexpected memory mapping` | 用 `setarch $(uname -m) -R ./binary` 关 ASLR |
| TSan 报 `double lock of a mutex` + `data race on stop` | 本 VM 的 g++11/libtsan 对「两个 condvar 共用同一个 mutex」**必误报**（30 行最小用例可复现）。线程池已改成「单 condvar + 原子 live 计数器 + 1 ms 轮询退出」，改完 TSan 干净。以后加 condvar 别再共用 mutex |
| 慢客户端打不出输出背压 | 内核发送缓冲（autotune 可到几 MB）会把响应全吞掉，`out_buf` 恒为 0。用 `--sndbuf 8192` 压小 accepted socket 的 SO_SNDBUF + 客户端 `SO_RCVBUF=4096` 才稳定复现 |
| 两个网关同时挂同一个 shm | SPSC 队列只允许**一个**消费者，第二个 `pop()` 会破坏 `read_idx`。背压/对照网关一律 `--no-shm` |
| `pkill -f "gateway_proc --port 1808x"` | 会匹配到 ssh 自身命令行，把自己杀掉（rc=255）。换端口或别 pkill |
| Python 3.10 f-string 内含反斜杠 | 语法错误，先取变量再格式化 |
| 长稳的 FD 判据 | 不能用「压测期 FD min/max 差」（连接在抖动，这个差值必然大），要用「停压静置后 FD 回空载基线」 |
| 长稳的 RSS 判据 | 不要要求「精确回到初始值」：glibc arena 不会全归还，碎片也在。看**趋势是否单调增长**、峰值多少、停压后回落到什么水位，给一个允许区间（本工程用「不单调增长 + 峰值 < 2× 基线」） |
| `loadgen --latency` 在长跑里会吃光内存 | 原来每个 RTT 都 `push_back`，不加锁也不设上限：24 h × 2 万 QPS ≈ 17 亿条 × 4 B ≈ 6.9 GB（这台 VM 只有 3.8 GB）。现改成蓄水池采样（`--rtt-cap`，默认 100 万 = 4 MB），内存固定且对全程无偏；`n=1000000(of 172800000)` 里括号内是流过的总数，两者不等是**正常**的 |
| 长跑只看最后一行输出 | 24 h 中途全黑：挂了不知道何时挂、延迟从第几小时开始劣化看不见。现加 `--progress 60`，每窗口一行 `t/win_qps/win_p50/win_p99/win_max`，1440 行够画曲线 |
| 用 `soak.py` 自带负载跑 24 h | 它的 worker **每个请求新建一条连接**，2 千 QPS × 60 s 的 TIME_WAIT = 12 万 > ephemeral 端口 28 232 个，靠 `tcp_tw_reuse=2`（仅 loopback 复用）侥幸兜住。长跑改成 `--load none` 只采样，负载交给 `loadgen`（固定连接 keep-alive） |
| 停压后立刻采 FD 就判泄漏 | 连接回收有延迟，`sleep 5` 再采。更短的静置会把 TIME_WAIT 当成泄漏 |
| 编排脚本里 `kill` 子进程后拿到的 rc | `wait` 返回 143（SIGTERM）是「我们主动停的」，不是失败；真失败是 soak.py 自己返回 1。两者要分开判，否则每次长稳都假 FAIL |
| 长任务输出接 `tail` | 前端看起来像卡死；重定向到文件、结束再读，或后台跑 |
| 心跳帧进队列 | `Slot` 没有 TYPE 字段，`LEN=0` 会被当成畸形载荷（`payload_err` 虚高）。心跳不进队列 |
| `writev` 部分写 | 必须按 iovec 偏移把剩余段拷进输出缓冲，不能只记总字节数 |
| 无 socat 的环境 | `tests/integration_pty.py` 用 `pty.openpty()` 替代 |
| 背压后用「等新数据」恢复 | 600 个请求早已在 `in_buf` 里、客户端不会再发数据，会永久卡死。恢复只能由 Reactor 迭代钩子驱动 |
| 停机时 worker 卡在满的完成队列 | `CompletionQueue::close()` 让 push 立即返回 false，否则 `pool.stop()` 必然超时 + detach |
| `--queue` 小于并发连接数 | 每个连接最多 1 个在途，所以「同时在途任务 ≤ 连接数」。`--queue` 调到小于连接数时 503 会真的出现——这是预期行为，压测时别误判成 bug |
| bpftrace 装了但跑不了 | VM 上 `sudo` 要密码、`CapEff=0`，bpftrace 用不了（`sudo -n true` 失败）。脚本 `scripts/bpftrace_send.bt` 保留，实测用 `strace -e trace=writev,sendto` |
| `strace -p <pid>` 附加失败 | `ptrace_scope=1` 只允许跟踪子进程。必须把网关放在 `strace` 下面启动，再用 `pgrep -P $STRACE_PID` 找到网关去 kill |
| `strace -c` 的表格不好解析 | `errors` 列会随有无错误而变，列位置不定。用逐次记录 `-e trace=...` 再 `grep -c 'writev('` 计数，稳定 |
| 没有 wrk | `snap` 不可用、apt 源也没有。用自带 `build/loadgen`（单线程 epoll，Windows 下用 select 分支）；Python 客户端只有 ~2k QPS，会掩盖服务端差异 |
| 「同机 5.8k 已是整机触顶」 | **阶段 7 推翻了**：那是 pool 模式的唤醒/锁开销顶。同机同条件 inline 到 28–32k（4 vCPU 只用约 1.5 核）。换执行模式必须重测，不能沿用旧结论 |
| 同机压测的 QPS 别当网关上限 | 客户端与服务端抢同一批核；引用时必须写明「同机」，独立客户端数字另算（阶段 7 那组受每包 ≈80 µs 跨 VM 成本限制，只到 22k） |
| 客户端 `SO_RCVBUF` 用默认值压 pipeline=8 | Windows 默认 64 KB，512 个在途响应就打满窗口 → 服务端退化成「部分写 + EPOLLOUT 反复」，延迟 5 ms 抖到 145 ms、吞吐掉 4 倍。`loadgen --rcvbuf 1048576` 后稳定 |
| 远程压测连续多轮 | 每轮重启网关必须等 `pgrep -x gateway_proc` 确认为空，否则端口复用 + 双进程抢核，两组数据会混在一起 |
| `loadgen` 只数状态行 | 它不校验 body 长度，所以「客户端 requests」必须与网关 `/api/stats` 的 `requests` 对齐才算数；`verify_stage7.sh` 每轮都比 |
| 演示脚本先起网关、后起 sensor，`/api/latest` 恒 1001 | `sensor_proc` 用 `create()`，入口会 `cleanup_stale()` 再新建队列；网关若先挂载，映射的是马上被 unlink 的旧队列，生产者写新的、消费者读旧的 → `frames_ok` 恒 0。**必须生产者先建、消费者后挂**（`scripts/run_demo.sh` 踩过，已改成先起 sensor 并等 `/dev/shm/<name>` 出现） |
| `buf_overflow` 看着像水位计，其实恒为 0 | `FrameParser` 构造函数把 `cap` clamp 到 ≥ `kMaxFrameLen`(524)，合法帧永远装得下，`room==0` 分支**不可达**。它是契约兜底（`/api/stats` 已暴露），不是背压指标。看到它非 0 = 有人改了 cap 下限策略；`test_frame_parser` 用例 11b 守着「不误报」 |
| 以为 `payload_err` 有单测 | 它的触发路径在网关 `drain_shm()`（`LEN≠8`），不在解析器，纯单测碰不到。`test_router` 只测了字段序列化。正向路径靠 `e2e_pipeline.py` 的「坏载荷」段：`sensor_sim --mode badlen` 造 LEN=4 的 DATA 帧，断言 `payload_err` 精确 +4、快照停在最后好帧 |
| 每请求一次 `drain_shm()` 把全链路吞吐砍掉 58% | `make_snapshot()` 每个请求都调 `drain_shm()`，而 `ShmRing::pop(s, 0)` 走 `sem_timedwait`（timeout=0）——即使立即超时也要取内核信号量锁，与生产者每秒 200 次的 `sem_post` 争用。实测全链路 2 392 qps→修复后 5 746.8 qps（两轮 5 696.1 / 5 797.5），p50 52.9→22.7 ms。**修法只是开头加一行 `if (ring_.pending() == 0) return;`**（两个 atomic 读）。当时误判成「帧处理吃 58% CPU」，但 perf 里 `drain_shm` 占比 <0.3%、gateway 只用 0.617 核——**CPU 使用率和吞吐都看不出真因，方向错了会去优化错的代码** |

## 6. 工作方式约定（用户偏好）

- 本机改代码 → `tar \| ssh` 同步 → VM 构建/跑测试 → 结果回填 `docs/stageN-verify.md`。
- 每阶段：实现 → 单测 → 一键验收脚本 → 实测报告 → 更新 README 状态表与本文档。
- 简历数字只能来自实测日志；没跑完 24 h 不写「完成 24 h 长稳」。
- **性能类结论必须多轮**：每模式 ≥3 轮取中位数并写极差，组间差小于组内极差就不许下结论。
- 写数字必须写清分母与口径（占进程还是占整机、同机还是独立客户端、几次几秒），否则不写。
- 交付路径固定在 `D:\project-2`，临时文件用完即删。

## 7. 新会话开场模板（复制给新会话）

```
读 D:\project-2\docs\HANDOFF.md、docs/protocol.md、docs/http-api.md，
按「§4.2 下一步」继续：阶段 3 的 1800 s FD 档与阶段 8 的 24 h 长稳均已完成
（证据见 §2.1）；多 Reactor 当前无收益前提、暂缓。
开工先跑 `python3 tools/check_docs_consistency.py`（退出码 0）与 `ctest`（9/9），
再处理文档与简历证据收尾；改代码后同步 VM 构建并实测。
环境用 ssh ubuntu-vm，工程在 ~/work/project-2，改完同步过去构建并实测。
```

> 阶段 0~8 已完成并实测（最新证据见 §2.1）。开工前先确认两件事：
> ① 长稳判据不能用「压测期 FD min/max 差」，要用「停压静置后 FD 回空载基线」；
> ② 24 h 期间不要在同一台 VM 上跑别的压测，否则 CPU/内存数字全作废。

## 8. 最近一次实测数字（可直接引用）

| 阶段 | 数字 |
|---|---|
| 1 | 10 万帧解析 0 错误、12.1 s（≈8.2k 帧/s）；badcrc 900/100 精确对齐；ASan 5 模式无报告 |
| 2 | 跨进程 100 万帧 1 886 792 帧/s（530 ms）；端到端 10 万帧 0 丢弃；满队列 put=1024 drop=3976 |
| 3 | 并发 64×25 → 1179 QPS（Python 客户端，非上限）P99 94 ms；SIGTERM 68 ms 退出；长稳 347 280 请求 0 错误、FD 7→7 |
| 4 | keep-alive 1000 连发全 200；1 字节分段 OK；431/413/400/404/405 全对；慢客户端 300 流水线响应零截断；采集暂停 5 s 后 `age_ms` 6936→12019；`requests=1310 bad=4 payload_err=0 dropped=0` |
| 5 | 543 个单测全过（**阶段 5 当时的快照**：新增 thread_pool 258 + router 33；现为 564，见 §2.1 注）；并发 8/32/128 → 2204/2117/1950 QPS（Python 客户端上限）零错配；背压 `out_peak=65586`、慢客户端 600/600 完整响应、探针 P99 2.9 ms；SIGTERM 35 ms、`clean=1 abandoned=0`；ASan/TSan 均无报告 |
| 6 | 发送系统调用 **1.00 vs 2.00 次/响应**（strace 1178:0 / 0:1732）；每模式 3 轮取中位数：two-send 吞吐 −12.6%、CPU +13.0%，组内极差 ±2%；本机 5.1~5.9k QPS（loadgen，**pool 模式**）；Reactor 占**网关进程 CPU** 74%（≈1.14 核 = 4 vCPU 整机 28%） |
| 7 | `--inline` vs pool（同机 · 纯 HTTP `--no-shm`，16×8，5 轮中位）：**5 809 → 28 299 QPS（4.87×）**，CPU/请求 198.5 → 34.0 µs（−82.9%），P99 26.4 → 8.4 ms；64×1：7 919 → 22 066（+178.7%）；同机扫描 16/64/128×p8 → 30.4k / 27.6k / 32.1k，CPU/请求 31–36 µs（**单 Reactor 满 1 核**）；两进程合计 59.7k = 单进程 2.16×（纯 HTTP 口径）；独立客户端（Windows→VM）16×8: 3 238(pool) / 5 446(inline)，128×8: 22 462（受每包 ≈80 µs 跨 VM 成本限制）；e2e 11 项全 PASS（11-30 扩到 13 项，补 `payload_err` 正向路径），`frames_ok=1188 dropped=0` |

## 9. 与原方案的偏差（唯一登记处）

原方案 = `项目二实施方案.md`（写在需求侧，不随代码更新）。
**本表是唯一登记处。规矩：原计划被现实替换时，先在这里加一行并写清 DoD 怎么折算，再去改方案 §11 与 README 的导航表；
那两处只允许出现「类别 + 指向本表条目号」的摘要，不允许重复维护条目（曾经三份表各写各的，行数都对不上）。**

| # | 原计划（方案条款） | 实际做法 | 原因 | DoD 折算 |
|---|---|---|---|---|
| 1 | 每阶段一次 Git 提交，历史按阶段可读（§4、DoD 12） | 仓库已于 2026-11-30 一次性 bootstrap（`8e8a194`）并持续提交，已推送到 GitHub（`dcyclone631-droid/edge-gateway`）；阶段验收日志先于对应提交（不回填） | 单人开发；阶段内多次重写，回填出来的历史是假证据 | DoD 12 → 「时间线与证据在 §2.1」 |
| 2 | bpftrace 有原始统计（阶段 6 工作项 2、DoD 9） | `strace -e trace=writev,sendto` 逐次计数；`scripts/bpftrace_send.bt` 保留未跑 | VM `sudo` 要密码、`CapEff=0`——**不是**内核受限，换台有 root 的机器就能跑 | DoD 9 → 「有原始统计（bpftrace 或 strace），1:2 可复现」 |
| 3 | wrk 三轮压测（阶段 7、DoD 8） | 自带 `build/loadgen`（单线程 epoll）；阶段 6 已用它出 3 轮中位数 | wrk 不在 apt 源、snap 不可用、装不上 | DoD 8 → 「有原始日志与三轮对比；允许等价客户端但须写明口径」 |
| 4 | TSan 小规模运行（阶段 7、DoD 7） | 阶段 5 跑过一次并留结论（含 libtsan 误报规避）；常规验收不跑 | TSan 把 6 s 压测拖成分钟级；本机 libtsan 对「双 condvar 共用 mutex」误报 | DoD 7 → 「ASan/UBSan 必过；TSan 在涉线程阶段留结论」 |
| 5 | `protocol.md` 与头文件由「CI 或脚本」比对（§2.2） | 新增 `tools/check_protocol_consts.py`，接进 CI，含负向用例 | 原条款无人执行 | DoD 2 补「脚本通过」 |
| 6 | 阶段 3 验收：运行 30 分钟后 FD 稳定（§5 阶段 3） | 验收脚本默认 300 s；1800 s 档已于 2026-11-30 完成 | 日常回归要快 | 已闭合：1800 s 结果见 `docs/stage3-verify.md` |
| 7 | 阶段 6 记录 P50/P95/P99（阶段 6 工作项 5） | 阶段 6 当时只出 QPS / CPU / 系统调用；**阶段 7 补齐**：`loadgen --latency` + 16/64/128 三档扫描 | 阶段 6 的 `loadgen` 没有延迟采样，硬凑就是假数据 | DoD 9 现含延迟分位，数据见 `docs/stage7-verify.md` §2 |
| 8 | `timer_queue.cpp`（§4 目录） | 无此文件，定时逻辑在 `gateway_main.cpp::on_tick()` | 单 Reactor 只有一个 timerfd，独立类无内容可放 | 无影响（方案 §4 已注明） |
| 9 | `shm_layout.h` 在 `src/ipc/`（§4 目录） | 在 `include/ipc/` | 跨进程 ABI 属于头文件 | 无影响（方案 §4 已更正） |
| 10 | 阶段 7「独立客户端 16/64/128 扫描」用来定网关上限（DoD 8） | 独立客户端跑通了，但受 VMware host-only 每包 ≈80 µs 的跨 VM 成本限制只到 22k QPS；网关上限改用「同机 inline 扫描 + 两进程伸缩实验」定 | 没有第二台 Linux 压测机；跨 VM 的每包成本高于被测系统的每请求成本，量的是路径不是网关 | DoD 8 → 「有独立客户端的 3 轮以上原始日志与延迟分位；上限另给同机口径并写明」 |
| 11 | 阶段 4「首次发送优先 `writev`」与阶段 6「改造为 `writev`」两处工作项重叠 | 阶段 4 落地 `writev` 发送；阶段 6 用 `--send-mode two-send` 做 A/B，把开关保留下来 | 原方案两处描述重复，实际是「一次实现 + 一次对照」 | 无影响：DoD 10 按「有 1:2 原始统计且可复现」判 |
| 12 | 阶段 0 验收「`env_check.sh` 输出 FAIL = 0」 | 2026-11-30 首跑 FAIL 4（缺 `clang++`/`git`/`curl` + git 身份未配）；**当日补装后 FAIL 0**，git 身份用项目占位 `edge-gateway <ci@edge-gateway.local>` | 这台 VM 的包原本是零散手装的，漏了这三个；工程本身用 g++，clang++ 仅为满足方案清单 | 已闭合：`docs/stage0-verify.md` 记录两次结果；README 联调命令与 DoD 13 现在都可兑现 |

## 10. 尚未闭合的 DoD

当前无未闭合的 DoD。已闭合的关键项：

- 24 h 长稳（DoD 11）：2026-12-02 跑满 86 406 s，失败项 0，报告 `docs/soak-24h.md`。
- 阶段 3 的 1800 s FD 档：2026-11-30 完成，435 万请求零错、FD 8→8。
- 阶段 7 的并发 16/64/128 扫描与延迟分位（DoD 8/9）、`--inline` 对照。

多 Reactor 为「有意暂缓」（当前无收益前提），不属未闭合 DoD，依据见 `docs/benchmark.md` §8.5。
