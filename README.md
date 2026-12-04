# edge-gateway

边缘数据采集网关。串口进程按 50–500 Hz 读传感器帧，校验后写进 POSIX 共享内存；
单 Reactor 的 HTTP 服务从共享内存取最新快照，对外提供三个 JSON 接口。C++17，无第三方运行时依赖。

整个项目就守着两条：

- 采集侧不能被 HTTP 拖住。队列满了丢新帧并计数，不反压串口——反压会让上游静默丢数据，丢了多少也说不清。
- HTTP 侧不能假装内存无限。每连接同时只允许一个在途请求，响应天然保序；输出积压到 64 KiB 就暂停解析。

开发和验收的过程记录（每个阶段的命令、断言和原始日志批次）只留在本地，不入库；仓库里保存的是架构、协议、接口、压测与长稳的结论。

## 快速开始

```bash
sudo apt install -y build-essential cmake ninja-build socat curl python3

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build          # 9 个测试，628 项断言

bash scripts/run_demo.sh        # PTY → sensor_proc → 共享内存 → HTTP，最后 curl 三个接口
bash scripts/env_check.sh       # 环境自检，退出码 = FAIL 项数
```

只想看帧解析、不起 HTTP：`python3 tools/sensor_sim.py --dry-run --mode half`。

## 架构

```
serial_proc                  共享内存（SPSC 环 + 命名信号量）          gateway
┌──────────┐    PTY        ┌────────────────────────┐   drain   ┌──────────────────┐
│ 串口/模拟 │ ───────────→  │ 1024 槽位，满则丢帧计数  │ ───────→  │ Reactor（epoll ET）│
│ 帧解析    │               │ write_idx / read_idx    │           │  ├ 线程池（默认）  │
└──────────┘               └────────────────────────┘           │  └ --inline 直通  │
                                                                 └──────────────────┘
```

生产端是单线程，消费端只有 Reactor 一个线程读，所以环形队列不用加锁，靠 `write_idx`／`read_idx`
的 acquire-release 和一对命名信号量保证可见性。帧是 8 字节定长 DATA，每 100 帧夹一个心跳。

## 接口

三个接口都返回 `{"code":0,"data":{...}}`，错误码和字段口径在 `docs/http-api.md`。

```bash
curl -s localhost:8080/health          # {"code":0,"data":{"status":"ok","uptime_s":42}}
curl -s localhost:8080/api/latest      # ax/ay/az 是 int16 毫单位 g（1 g = 1000），不是浮点
curl -s localhost:8080/api/stats       # 队列、请求、线程池、背压的累计计数
```

`/api/stats` 里 `requests = pool_executed + pool_rejected + pool_busy + pool_queue` 在稳态成立，
对账时可以直接用它看有没有丢请求。唯一的例外是 `/api/stats` 自己：它的快照是在 `++requests`
之前拍的，所以这个接口看到的是「上一次请求之后、本次请求之前」的状态，等式会差 1。
逐字段口径见 `docs/http-api.md`。

## 性能

一台 4 vCPU / 3.8 GB 的 Ubuntu 22.04 虚拟机，同机压测（客户端和服务端抢同一批核），
16 连接 × 8 在途，响应约 330 B。

`logs/` 不进仓库（在 `.gitignore` 里），原始日志只留在跑验收的机器上；仓库存的是
`docs/logs-index.md` 的批次索引和本文档的汇总数字。要复现，直接跑 `scripts/run_soak.sh`（用法见脚本
头部注释），新批次会落在 `logs/soak-<时间戳>/`，其中 `load.txt` 就是这些数字的来源。

| 场景 | QPS | P50 | 窗口 | 备注 |
|---|---:|---:|---|---|
| 纯 HTTP，线程池 | 5 809 | 22.3 ms | 6 s × 5 轮 | 默认路径，`--inline` 的 4.87× 以它为基准 |
| 纯 HTTP，`--inline` | 28 299 | 4.6 ms | 6 s × 5 轮 | 4.87×，省掉两次线程唤醒和三次加锁 |
| 纯 HTTP，线程池（稳态） | 6 222 | 21.1 ms | 1 800 s | 长窗值，反映启动瞬态摊薄后的水平 |
| 全链路，线程池 | 6 181 | 21.4 ms | 1 800 s | 带 200 Hz 帧处理，与上行同窗长可比 |
| 双进程各 64×8 | 59 663 | — | 6 s | 合计，2.16× 单进程 |

比 QPS 时窗长要对齐：短窗（6 s）含进程预热，比长窗低 7~9%。全链路和纯 HTTP 的长窗值只差 0.66%，
说明修掉 `drain_shm` 之后帧处理不再是瓶颈。

小响应下线程池是负收益，inline 快 4.87 倍。默认还是走线程池，因为队列满时它能返回 `503/1009`
做保护，inline 没有这条路径。

全链路（带帧处理）一度只有 2 392 QPS。查下来是 `drain_shm()` 每个请求都调一次 `sem_timedwait`，
跟生产端每秒 200 次的 `sem_post` 抢同一把锁。改成先读索引判断有没有新帧，现在 1 800 s 跑下来 6 181，
跟纯 HTTP 基本持平。过程写在 `docs/benchmark.md` 第 8 节。

## 测试

```bash
cd build && ctest --output-on-failure
```

9 个可执行测试，628 项断言。覆盖 CRC、帧解析（任意切分、粘包、坏 CRC、超长 LEN、10 万帧随机分块）、
共享内存往返与跨进程、epoll ET 分发、HTTP 增量解析、部分写、路由、线程池、两种发送方式。

顺带说一句：`EDGE_SANITIZE=ON` 是 ASan + UBSan + LSan，`EDGE_TSAN=ON` 是 TSan，两者不能同时开。
CI 里两个都各跑一遍（`.github/workflows/ci.yml` 的 `sanitize` job），本地要复现：

```bash
cmake -S . -B build-asan -G Ninja -DEDGE_SANITIZE=ON && cmake --build build-asan
(cd build-asan && ASAN_OPTIONS=detect_leaks=1 ctest --output-on-failure)

cmake -S . -B build-tsan -G Ninja -DEDGE_TSAN=ON && cmake --build build-tsan
(cd build-tsan && setarch $(uname -m) -R ctest --output-on-failure)
```

TSan 那条必须带 `setarch -R`：内核 ASLR 熵高时 TSan 会直接 `FATAL: unexpected memory mapping`，
和代码无关，关掉地址随机化即可。这一条在 Ubuntu 22.04 / 内核 6.8 上必踩。

几个不算单测的检查：

```bash
python3 tools/check_protocol_consts.py   # protocol.md 与 protocol.h 的常量比对
python3 tools/frame_codec.py --selftest  # Python 侧组帧与 C++ 一致
python3 tests/e2e_pipeline.py            # 端到端 13 项断言，含坏载荷
```

CI 接了 GitHub Actions，push 到 main 跑两个 job：`build-and-test`（常量比对 → 文档一致性 → 构建 → ctest）
和 `sanitize`（同一套单测在 ASan+UBSan、TSan 下各跑一遍，矩阵 2 个）。静态检查不碰网络和端口；
端到端脚本要 socat 和固定端口，没进 CI，仍在本地跑。

## 目录

```
src/serial/       串口读写、帧解析（采集进程，50–500 Hz）
src/ipc/          POSIX 共享内存环与命名信号量
src/common/       CRC16
src/thread/       固定线程池、完成队列（eventfd）
src/net/          Reactor、连接、网关主程序
src/http/         请求/响应、路由
include/          对外头文件，协议常量在 protocol.h
tests/            单元测试 + e2e_pipeline.py
tools/            loadgen、sensor_sim、soak、一致性检查
scripts/          构建、验收、长稳编排
docs/             架构、协议、接口、压测、长稳报告
```

## 已知边界

**不提供 TLS，也没有身份认证。** 默认监听 `0.0.0.0`，即对所有网络接口开放。这套服务适合本地实验、
可信内网或受控设备网络，**不应直接暴露在公网或不可信网络中**。要对外提供访问，请在前面加一层
带访问控制的反向代理，或用防火墙限制来源；认证、密钥管理、日志脱敏都没有实现，也没有留接口。

所有数字都是同机测的，客户端和服务端抢 CPU，不能当生产容量外推。换物理机加独立压测机必须重测。

多 Reactor 只做了两进程实验，拿到 2.16× 的伸缩比，没实现单进程多 Reactor。单端口 `SO_REUSEPORT`
的行为和两进程不完全一样，所以这个数字只能说明"加核有收益"，不能当实现依据。

CI 能跑，但只在线网环境验证过；离线时手工 `ctest`。
