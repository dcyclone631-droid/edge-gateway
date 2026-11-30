# 阶段 3 验收记录（VM 实测）

> 原始日志：VM `~/work/project-2/logs/stage3-<时间戳>/`
> 重跑：`bash scripts/verify_stage3.sh`（默认 port=18080、idle=2000ms）

## 结果（2026-11-29 16:13，失败项 0）

| 项 | 期望 | 实际 | 结果 |
|---|---|---|---|
| 构建 | 成功 | 成功 | PASS |
| ctest crc16 / frame_parser / shm_ring / event_loop | PASS | 22 / 59 / 48 / 34 项 | PASS |
| 监听启动 | `0.0.0.0:18080` | 已监听 | PASS |
| 单次请求 | 200 | 200（7.9 ms） | PASS |
| 分段请求（1 字节/次） | 200 OK | 200 OK | PASS |
| 并发 64×25 | 错误 0 | 1600 请求 / 1.36 s → 1179 QPS，P50 25.7 / P95 68.1 / P99 94.0 ms，错误 0 | PASS |
| 空闲连接回收（idle=2 s） | 服务端关闭 | 已关闭 | PASS |
| 并发 32×40 | 错误 0 | 1280 请求 / 1.23 s → 1045 QPS，错误 0 | PASS |
| FD 稳定性 | 前后差 ≤ 2 | 7 → 7 | PASS |
| SIGTERM 退出码 | 0 且 ≤ 2 s | 0，68 ms | PASS |
| signalfd 记录信号 | 有日志 | 已记录 `收到信号 15` | PASS |
| 退出前最终统计 | 有 `[gateway](final)` | `active=0 accepted=2883 closed=2883 requests=2882 fds=4` | PASS |

## 关键实现点（面试会追问）

| 机制 | 做法 | 不做会怎样 |
|---|---|---|
| ET 读循环 | `recv` 循环到 `EAGAIN`，`accept4` 循环到 `EAGAIN` | 漏读/漏接，连接永久沉默 |
| fd 复用防护 | `epoll_event.data.u64 = gen<<32 \| fd`，分发时校验 gen | 旧事件投到新连接，读到别人的数据 |
| 延迟关闭 | 回调里只 `close_now()` + 入 `pending_close_`，批次结束统一 erase | 回调栈里 delete 自身 → 悬空/重入崩溃 |
| 部分写 | 输出缓冲 + `sent_` 偏移，未发完注册 `EPOLLOUT`，发完立即 `EPOLL_CTL_MOD` 去掉 | ET 下持续可写 → 忙循环烧 CPU |
| SIGPIPE | `send(MSG_NOSIGNAL)` + 建连前 `pthread_sigmask` 屏蔽 + signalfd 兜底 | 客户端提前断开直接杀进程 |
| 空闲回收 | `timerfd` 1 s 一跳，扫 `idle_ms()` | 半开连接堆积，FD 泄漏 |
| 优雅退出 | `signalfd` → `loop_.stop()`；退出前关监听、关连接、打 final 统计 | Ctrl+C 卡死或残留连接 |

## 长稳采样（FD/RSS）

| 轮次 | 时长 | 请求 | 错误 | 压测期 FD | 静置后 FD（基线） | RSS | 判定 |
|---|---:|---:|---:|---|---|---|---|
| 第 1 轮 | 300 s | 347 280 | 0 | 23–32 | — | 3104 → 3124 KB（+20 KB） | 通过 |
| 第 2 轮 | 125 s | 133 368 | 0 | 26–32 | **7（基线 7）** | 3020 → 3112 KB（+92 KB） | **PASS** |

两轮的 `accepted == closed == requests`，连接全部配对回收：
`accepted=133400 closed=133400 requests=133400 fds=4`（退出前）。

> 第 1 轮最初被我判成 FAIL，原因是判据写错：拿「压测期 FD 最大值 − 最小值 ≤ 4」当泄漏标准。32 个并发客户端本来就会让 FD 在 26–32 之间波动，这不是泄漏。
> 正确判据是「停止负载、静置后 FD 是否回落到空载基线」，已改进 `tools/soak.py`：空载基线 → 加载采样 → 停压静置 → 对比基线。

## 数字说明（避免误读）

上面的 QPS/P99 **不是服务端性能上限**：客户端是 Python 多线程，每个请求新建 TCP 连接，且受 GIL 限制，4 vCPU 上先被压垮的是客户端。

**阶段 7 已补齐**（`loadgen`，keep-alive + 多连接 + `--latency`；wrk 在本机装不上）：16/64/128 连接扫描
30.4k / 27.6k / 32.1k QPS，P50 4.44 / 19.67 / 32.65 ms，数据见 `docs/stage7-verify.md` §2。本表数字只作阶段 3 的功能证据。

## 待办（阶段 4 接手）

- `handle_input()` 目前是临时实现：找 `\r\n\r\n` 就回固定 JSON。阶段 4 换成 `src/http/` 的增量解析 + 真实路由 + 部分写响应。
- 请求头/请求体上限（8 KiB / 64 KiB）与非法请求 400 在阶段 4 补齐。
