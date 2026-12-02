# 架构说明

> 状态：阶段 0 冻结边界与线程模型；阶段 3/4/5 落地后补时序图与实测数字。

## 1. 进程与数据流

```text
sensor_sim.py / 真实串口
          │ 115200 8N1，自定义帧（见 protocol.md）
          ▼
┌──────────────────────┐
│ sensor_proc          │
│ termios + 非阻塞 I/O │
│ 帧解析 + CRC 校验    │
└──────────┬───────────┘
           │ 共享内存 SPSC 环形队列（items/slots 信号量）
           ▼
┌──────────────────────────────────────┐
│ gateway_proc                         │
│                                      │
│ Reactor 线程                         │
│  epoll ET / accept / read / write    │
│  timerfd / signalfd / eventfd        │
│           │ 投递纯内存任务           │
│           ▼                          │
│ 固定线程池：路由 + JSON + 统计        │
│           │ 完成队列经 eventfd 回投   │
│           └──────────────► Reactor   │
│                                      │
│ 最新传感器快照 + 请求/FD/错误计数      │
└──────────────────┬───────────────────┘
                   │ HTTP/1.1（keep-alive）
                   ▼
         curl / loadgen（wrk 不可用）
```

## 2. 线程模型（关键边界）

| 规则 | 原因 |
|---|---|
| Reactor 只负责 I/O、连接生命周期、定时器 | 单线程处理 I/O 去除锁，逻辑可推理 |
| 线程池只处理纯内存请求，不持有 Socket fd | 避免多线程写同一 fd 导致响应交错 |
| 每连接同一时刻最多一个在途请求 | 保证响应顺序，省掉有序队列 |
| 工作线程完成后经 eventfd 唤醒 Reactor，由 Reactor 统一写回 | 写操作单一归属，杜绝竞态 |
| 连接对象用延迟关闭队列销毁 | 防止 epoll 回调中 delete 自身导致悬空/重入 |
| 共享内存只放大块 POD 数据 | 跨进程放 STL/虚函数对象必然崩 |

### 2.1 阶段 5 落地后的具体形态

```text
Reactor 线程                                  worker × min(4, nproc)
  epoll_wait ─┬─ accept/read/write              ┌───────────────────────┐
              ├─ timerfd / signalfd             │ route(Request, Snap)  │ 纯函数
              ├─ eventfd ◄───── 完成队列 ◄──────│  → Response           │
              │                                 └───────────────────────┘
              └─ 迭代钩子：收尸 / 恢复背压 / 打点
```

| 边界 | 具体约定 |
|---|---|
| 数据传递 | Reactor 拍 `Snapshot`（全整数）+ 拷贝 `Request` → 工作线程；返回值只有 `Response` |
| 保序 | `ConnCtx::inflight_id != 0` 时不再喂解析器；完成回投后才继续下一个请求 |
| 拒绝 | 任务队列满 → 立刻 503/1009 + 关连接，**不排队、不阻塞 Reactor** |
| 背压 | 输出 ≥ 64 KiB 停解析（进 `paused_ids_`），≤ 16 KiB 由迭代钩子恢复 |
| 停机 | 摘 listen → `CompletionQueue::close()` → `ThreadPool::stop(2000)` 限时 join（超时 detach） |
| 发送 | 头+体一次 `writev`（1 个系统调用）；`--send-mode two-send` 走两次 `send`，仅供对照，字节流不变 |
| 计数 | 所有统计只在 Reactor 线程读写，worker 不碰 |

### 2.2 阶段 7：`--inline` 对照（线程池在这里是负收益）

同一条链路的第二种执行方式：`--inline` 让 Reactor 自己调 `http::route()` 并直接 `send_iovec`，
不经过任务队列、完成队列与 eventfd。对外语义（保序、keep-alive、背压滞回）完全一致，
只是没了「队列满 → 503/1009」这条路径（没有队列可满）。

```text
pool 模式：Reactor ──submit(锁+唤醒)──► worker ──route──► cq.push(锁) ──eventfd──► Reactor ──send
inline  ：Reactor ──route──► send
```

实测（`docs/benchmark.md` §3~§4，纯 HTTP、6 s × 5 轮）：330 B 响应、16 连接 × 8 在途下，
inline 的 QPS 是 pool 的 **4.87 倍**（28 299 vs 5 809），CPU/请求从 199 µs 降到 31 µs，
P99 从 26.4 ms 降到 8.4 ms。原因是小响应下「两次唤醒 + 三次加锁」的成本远大于路由本身；
线程池的价值在「有阻塞/慢处理」的场景，本项目没有。

> 这个倍数只在**纯 HTTP** 成立。挂上 200 Hz 采集链路后 inline 与 pool 只差 1%，因为此时瓶颈
> 不在路由——见 `docs/benchmark.md` §8。引用时务必带上口径。

结论：**默认仍走 pool**（保留过载保护与阻塞隔离能力），`--inline` 作为可配置项并在文档里写明实测结论；
不要因为 inline 快就默认打开——它把慢处理直接压在 Reactor 上。

## 3. 单连接状态机

```text
         accept
           │
           ▼
      ┌─────────┐  EPOLLIN 可读且解析出完整请求  ┌────────────┐
      │ reading │ ─────────────────────────────► │ dispatching│
      └─────────┘                                └─────┬──────┘
           ▲                                           │ 线程池完成
           │ 响应发完且 keep-alive                     ▼
      ┌─────────┐  EPOLLOUT 可写直至 EAGAIN      ┌──────────┐
      │ closing │ ◄───────────────────────────── │ writing  │
      └─────────┘   EPOLLRDHUP/HUP/ERR/超时        └──────────┘
```

## 4. 待补（对应阶段）

- 阶段 3：epoll ET 的就绪处理与本文件的时序细节（含 fd 复用防护）。
- 阶段 4：HTTP 解析状态机图、部分写偏移示意。
- 阶段 5：~~背压阈值与 503 触发条件~~ 已补，见 2.1 与 `docs/http-api.md` 第 5 节。
- 阶段 6：~~`writev` 前后的系统调用次数对比图~~ 已补，见 `docs/benchmark.md` 第 4 节（1:2，实测）。
- 阶段 8：24 h 长稳期间 FD/RSS 曲线。
