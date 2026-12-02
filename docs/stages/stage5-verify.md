# 阶段 5 验收记录（VM 实测）

> 原始日志：VM `~/work/project-2/logs/stage5-20261129-171223/`（基线；本阶段共 4 个批次，`-165002` 首跑 FAIL 2 后修复，见 `docs/logs-index.md`）
> 重跑：`bash scripts/verify_stage5.sh`（默认 port=18095，背压网关 18096）
> 时间：2026-11-29 16:54:49（失败项 0）

## 结果

| 项 | 期望 | 实际 | 结果 |
|---|---|---|---|
| 构建 + 8 个单测（crc16/router/frame_parser/shm_ring/event_loop/http_parser/partial_write/thread_pool） | PASS | 22/33/59/48/34/62/27/258 = 543 项 | PASS |
| 采集链路（socat + sensor + 模拟器 2000 帧） | 队列有数据 | 已灌入 | PASS |
| 线程池启动参数 | threads=2 queue=512 | threads=2 queue=512 | PASS |
| `/health` | 200 含 uptime_s | 200 | PASS |
| `/api/latest` | 200 含 seq/age_ms | `{"seq":1033,"ax":-69,...}` | PASS |
| `/api/stats` | 含 pool_\* / inflight / paused_conns | 200 | PASS |
| 单连接 200 流水线（stats/latest/health 混排） | 200 个响应 + 顺序一致 | 200 个，坏帧 0 | PASS |
| 并发 8×10 | 全部 200 且无错配 | 2204 QPS，P50 15.0 ms，P99 25.8 ms | PASS |
| 并发 32×10 | 全部 200 且无错配 | 2117 QPS，P50 37.7 ms，P99 87.1 ms | PASS |
| 并发 128×5 | 全部 200 且无错配 | 1950 QPS，P50 10.3 ms，P99 25.8 ms | PASS |
| 背压触发（600 流水线 + 4 KiB rcvbuf + sndbuf 8192） | paused≥1 或积压≥64 KiB | `paused_conns=1 out_backlog_peak=65586` | PASS |
| 慢客户端时期探针延迟 | 20/20 且 P99 < 500 ms | 20/20，P50 0.9 ms，P99 2.9 ms | PASS |
| 慢客户端流水线 | 600 个完整响应 | 600 个 | PASS |
| 背压解除 | paused_conns 回 0 | 0 | PASS |
| 任务队列未拒绝 | pool_rejected=0 | 0 | PASS |
| 无在途残留 | inflight=0 | 0 | PASS |
| 连接回收 | active_conns ≤ 1 | 1 | PASS |
| 池执行数对齐 | 0 < executed ≤ requests | executed=1243 requests=1243 | PASS |
| 带负载 SIGTERM（64 连接 × 20 个在途） | 退出码 0 | 0 | PASS |
| SIGTERM 退出耗时 | ≤ 2000 ms | 35 ms | PASS |
| 线程池限时退出 | clean=1 | clean=1（耗时 2 ms） | PASS |
| 队列无丢弃残留 | abandoned=0 | abandoned=0 | PASS |
| 退出时无在途 | inflight=0 | 0 | PASS |
| 网关 RSS（带载） | < 200 MB | 3 MB | PASS |
| 背压暂停/恢复次数（背压网关 final） | pause > 0 | pause/resume = 3/3，out_peak 65852 | PASS |
| 共享内存清理 | 无残留 | 无残留 | PASS |

两台网关的退出行（可直接引用）：

```text
[gateway] 线程池停止：threads=2 executed=2524 rejected=0 clean=1 abandoned=0 用时 2 ms
[gateway] (final) active=0 accepted=237 closed=173 requests=2524 bad=0 payload_err=0 \
  seq=1033 dropped=0 fds=5 inflight=0 pool_q=0 pool_busy=0 pool_rej=0 paused=0 \
  out_peak=0 backpressure=0/0
[gateway] (final) active=0 accepted=4 closed=4 requests=622 bad=0 ... \
  out_peak=65852 backpressure=3/3        # 背压网关
```

> QPS 数字来自 Python 线程客户端（GIL + 逐响应 recv），反映的是**客户端上限**，不是网关上限；
> 真正的吞吐对比在阶段 7 用 `loadgen` 做（wrk 装不上）：同机 inline 16–32k QPS 触 1 核上限。
> 本表只用来证明「并发 8/32/128 下零错配、零崩溃」。

## Sanitizer

| 工具 | 范围 | 结果 |
|---|---|---|
| ASan + UBSan | `test_router`(33) / `test_thread_pool`(258) / `test_http_parser`(62) / `test_partial_write`(27) / `test_event_loop`(34) | 无报告 |
| TSan | `test_thread_pool`(258)、`test_router`(33)、网关并发 32×5 + 慢客户端 150 流水线 + SIGTERM | `tsan_warnings=0` |

TSan 跑法（本 VM 必须关 ASLR）：

```bash
cmake -S . -B build-tsan -G Ninja -DEDGE_TSAN=ON && cmake --build build-tsan
cd build-tsan && setarch $(uname -m) -R ./test_thread_pool
```

## 这轮为什么用 `--threads 2 --queue 512`（刻意选的实验值，不是默认）

| 参数 | 取值 | 理由 |
|---|---|---|
| `--threads` | 2 | 默认是 `min(4,nproc)=4`。压到 2 是为了证明「worker 数远小于并发连接数时，仍能靠**每连接单在途**排队工作」；同时给同机压测的客户端留出 CPU（同机压测时客户端和服务端抢同一批核） |
| `--queue` | 512 | 大于本轮最大并发连接数（128），所以**这一轮不该出现 503**——出现了就是 bug，而不是背压 |

背压网关为什么可以 `--no-shm`：`--no-shm` **只影响 `/api/latest`**（恒返回 `503/1001`），
`/health` 与 `/api/stats` 照常 200，而这一轮只用这两个接口，所以省掉共享内存不影响结论。

## 实现要点

| 点 | 做法 |
|---|---|
| 线程池 | 固定 `min(4, hardware_concurrency)` 线程；`std::deque` 有界任务队列；`submit()` 满则**立即**返回 false，绝不阻塞 Reactor |
| 任务内容 | 只有 `Request` + `Snapshot` 两份值拷贝 → `http::route()` 纯函数 → `Response`；工作线程不持有 fd、不碰连接表、不读共享内存 |
| 回投 | 完成队列 `CompletionQueue<Completion>`（有界 + `eventfd`），Reactor 用 `EPOLLIN\|EPOLLET` 收，先 `consume_event()` 再整体 `drain()` |
| 每连接单在途 | `ConnCtx::inflight_id`：非 0 时 `pump()` 直接返回，不再喂解析器；完成回投后才继续，天然保序，无需重排序队列 |
| 背压 | 输出积压 ≥ 64 KiB 停解析（进 `paused_ids_`），≤ 16 KiB 由迭代钩子恢复（滞回，避免抖动）；恢复不依赖「客户端再来数据」 |
| 过载 | 任务队列满 → 立刻 `503 + 1009` 并关连接（拒绝而不是排队） |
| 停机 | 先摘 listen fd → `CompletionQueue::close()` → `pool.stop(shutdown_ms)` 限时 join（超时 detach，State 由 shared_ptr 续命）→ 关连接 |
| 统计同源 | 所有计数只在 Reactor 线程读写；`/api/stats` 的字段来自 Reactor 拍的快照，worker 只做格式化 |

### 背压为什么有界

`inflight = 1` 把「一次回投能增加多少字节」限制成**一个响应**，所以单连接的内存上界是可算的：

| 缓冲 | 上界 | 触顶行为 |
|---|---|---|
| 输出 `out_buf_` | 高水位 64 KiB + 单个响应（统计接口约 0.4 KiB） | 停止解析，等 EPOLLOUT 排空 |
| 输入 `in_buf` | 64 KiB（`Connection::kMaxInBuf`） | 超限直接关连接 |
| 任务队列 | `--queue`（默认 1024） | 立即 503，不排队 |
| 完成队列 | `--queue + 线程数` | 满则挡 worker（正常永不触发） |

反过来说：**没有 `inflight=1` 的话高水位挡不住任何东西**——Reactor 可以连续解析 1000 个请求、灌 1000 个响应，`out_buf` 照样涨到几百 KiB。

## 踩坑记录

| 坑 | 结论 |
|---|---|
| TSan 报 `double lock of a mutex` + `data race on st->stop` | 本 VM 的 g++11/libtsan 对「两个 condvar 共用同一个 mutex」必误报，30 行最小用例即可复现（与业务代码无关）。改成：退出同步用 `std::atomic<size_t> live` + `stop()` 里 1 ms 轮询，只保留一个 condvar → `tsan_warnings=0` |
| 慢客户端测试打不出背压 | 内核发送缓冲（autotune 可达几 MB）会把响应全吞掉，`out_buf` 一直是 0。加 `--sndbuf N` 把 accepted socket 的 `SO_SNDBUF` 压到 8 KiB，配合客户端 4 KiB rcvbuf 才能稳定复现 |
| `--sndbuf` 网关不能同时接共享内存 | SPSC 队列只允许一个消费者，两个网关同时 `pop()` 会破坏 `read_idx`；背压网关一律 `--no-shm` |
| 输出高水位后用「等新数据」恢复会卡死 | 客户端 600 个请求早已在 `in_buf` 里、不会再发数据；恢复必须由 Reactor 侧驱动（迭代钩子），不能依赖 `EPOLLIN` |
| 停机时 worker 阻塞在满的完成队列上 | `CompletionQueue::close()` 让 push 立即返回 false，worker 才能按时退出，否则 `pool.stop()` 必然超时 |

## 当时留给阶段 6/7 的三件事（均已闭环）

| 原待办 | 结果 | 证据 |
|---|---|---|
| `writev` vs「两次 send」的系统调用次数与耗时对比（原计划 bpftrace） | 阶段 6 完成：**1.000 vs 2.000 次/响应**；3 轮中位吞吐 −12.6%、CPU/请求 +13.0%。统计用 `strace`（本机无 root，bpftrace 跑不了） | `docs/stage6-verify.md` |
| `send_iovec` 在「有积压」时退化成 append 的行为需要对照数据 | `tests/test_partial_write.cpp`（27 项）用 4 KiB SNDBUF 强制部分写，覆盖 iovec 偏移与积压追加顺序 | `tests/test_partial_write.cpp` |
| 压测脚本改用 wrk，把「客户端上限」与「网关上限」分开 | wrk 装不上 → 自带 `loadgen`。上限口径已分开：同机 28–32k QPS 是「单 Reactor 1 核」上限；独立客户端 22k 受跨 VM 每包 ≈80 µs 限制，只作方向性证据 | `docs/stage7-verify.md` §2/§4 |
