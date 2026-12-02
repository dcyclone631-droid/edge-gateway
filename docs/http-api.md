# HTTP 接口契约（v1.1）

> 服务端只实现 HTTP/1.1 子集：`GET` + `Content-Length` + keep-alive。不做 TLS、HTTP/2、chunked。
>
> **安全边界**：没有 TLS，也没有身份认证；默认监听 `0.0.0.0`（所有网络接口）。适用于本地实验、
> 可信内网或受控设备网络，**不要直接暴露到公网**。需要对外访问时，请在前面串一层带访问控制的
> 反向代理，或用防火墙限制来源。认证、密钥管理、日志脱敏均未实现。
>
> 请求头方面：`Content-Length` 出现多次、值为空、含非数字或超出 `uint64` 一律按 400 拒绝；
> `Transfer-Encoding` 出现多次同样拒绝（防止「`identity` 在前、`chunked` 在后」绕过检查）；
> 单个 `Transfer-Encoding` 只接受 `identity`。
>
> 阶段 5 起响应由**线程池**生成：Reactor 收到完整请求后拍一份全整数快照，工作线程只做路由与 JSON 拼装，结果经 `eventfd` 回投，仍由 Reactor 写回 socket。状态码、字段、字节格式没有变化。

## 0. 版本与变更记录

| 版本 | 阶段 | 变更 |
|---|---|---|
| v1 | 4 | 冻结：三个 GET 接口、统一 `{"code","data","msg"}`、错误码 1001–1008、头 8 KiB / 体 64 KiB |
| v1.1 | 5 | **只增不改**：新增错误码 `1009`（任务队列满 → 503 + 关连接，见第 5 节）；`/api/stats` 追加 7 个字段（`pool_queue`/`pool_busy`/`pool_executed`/`pool_rejected`/`inflight`/`paused_conns`/`out_backlog_peak`）；响应改由线程池生成（对外不可见） |

> 兼容性：v1 的客户端在 v1.1 上不需要改动——新增字段不删旧字段，`1009` 只在过载时出现。

## 1. 通用约定

| 项 | 值 |
|---|---|
| 监听 | `0.0.0.0:8080`（`--port` 可改） |
| 响应头 | `Content-Type: application/json; charset=utf-8`、`Content-Length`、`Connection: keep-alive\|close`、`Server: edge-gateway/0.1` |
| 响应体 | 统一 `{"code":<int>,"data":<object\|null>,"msg":"..."}`；`code=0` 表示成功 |
| keep-alive | HTTP/1.1 默认保持；请求带 `Connection: close` 则响应后关闭 |
| 请求上限 | 请求头 8 KiB、请求体 64 KiB |
| 方法 | 只支持 `GET`，其它方法返回 405 |

## 2. 错误码

| code | HTTP | 含义 |
|---:|---:|---|
| 0 | 200 | 成功 |
| 1001 | 503 | 暂无数据（队列没有样本，或未接共享内存） |
| 1002 | 400 | 请求非法（请求行/请求头格式错、`Content-Length` 非法、重复且冲突） |
| 1003 | 405 | 方法不支持 |
| 1004 | 404 | 路径不存在 |
| 1005 | 413 | 请求体超过 64 KiB |
| 1006 | 431 | 请求头超过 8 KiB |
| 1007 | 500 | 服务端内部错误 |
| 1008 | 400 | 不支持的 `Transfer-Encoding` |
| 1009 | 503 | 服务过载（任务队列满），响应后关闭连接 |

## 3. 接口

### 3.1 `GET /health`

```json
{"code":0,"data":{"status":"ok","uptime_s":42}}
```

### 3.2 `GET /api/latest`

有样本时：

```json
{"code":0,"data":{"seq":1024,"ax":-100,"ay":-100,"az":1000,"heart_rate":60,"spo2":95,"age_ms":37}}
```

- `ax/ay/az` 单位 milli-g（int16），`heart_rate` bpm，`spo2` %。
- `age_ms` = 网关当前单调时钟 − 样本打点时间（样本在采集进程打点，同一台机器上的 `CLOCK_MONOTONIC` 一致）。
- **无样本**（未接 `--shm`、队列空、或队列里全是畸形载荷）：

```json
{"code":1001,"data":null,"msg":"no sample"}
```
HTTP 状态 503。

### 3.3 `GET /api/stats`

```json
{"code":0,"data":{
  "frames_ok":347280,"crc_err":0,"len_err":0,"ver_err":0,
  "resync_bytes":0,"buf_overflow":0,"payload_err":0,
  "dropped":0,"queue_pending":0,"queue_capacity":1024,
  "requests":347324,"bad_requests":0,"active_conns":2,
  "pool_queue":0,"pool_busy":1,"pool_executed":347324,"pool_rejected":0,
  "inflight":1,"paused_conns":0,"out_backlog_peak":65852,
  "uptime_s":300}}
```

字段口径见 `docs/protocol.md` 6.2。阶段 5 新增的字段（7 个）：

| 字段 | 含义 |
|---|---|
| `pool_queue` | 任务队列当前积压条数（有界，上限 `--queue`） |
| `pool_busy` | 正在执行任务的线程数 |
| `pool_executed` | 已执行完的任务总数 |
| `pool_rejected` | 因队列满被拒的任务数（对应 1009），正常恒为 0 |
| `inflight` | 当前有在途请求的连接数（每连接最多 1 个） |
| `paused_conns` | 因输出积压超水位而暂停解析的连接数 |
| `out_backlog_peak` | 单连接输出积压的历史峰值（字节），用于证明背压真的触发过 |

**三个计数不是同一个口径**（示例 `requests:347324 / bad_requests:0 / pool_executed:347324` 即由此自洽）：

| 字段 | 口径 |
|---|---|
| `requests` | **解析成功、进入调度**的请求数（含因队列满被 `1009` 拒绝的）；每个这样的请求对应一个任务 |
| `bad_requests` | 解析失败（请求行/头/体非法、405、404、413、431、1008 等）单独累计，**不含在 `requests` 里** |
| `pool_executed` | **已执行完**的任务数：`task()` 返回后才在 worker 里 `++`，正在执行的不算（那个在 `pool_busy` 里）。被 `1009` 拒绝的请求已计入 `requests`、但永不进本字段，所以不能简化成「`requests − inflight`」。`--inline` 下无线程池，恒为 0 |

**四个计数的恒等式**（同一把锁内维护，可放心相加）：

```text
requests = pool_executed + pool_rejected + pool_busy + pool_queue
```

唯一偏差来自快照时机：`/api/stats` 的快照在 `++requests` **之前**拍，而这一刻本次请求的任务已经在 worker 里（`pool_busy` 已 +1），
所以 `/api/stats` 自己看到的数会满足 `pool_executed + pool_rejected + pool_busy + pool_queue = requests + 1`。
上面示例正好是这个情形：`347324 + 0 + 1 + 0 = 347325 = 347324 + 1`。

采集侧字段（`frames_ok` / `payload_err` / `buf_overflow` / `dropped` 等）的口径见 `docs/protocol.md` 6.2：
`payload_err` = 队列里取出的 `TYPE_DATA` 样本 `LEN≠8` 的次数（只计数、不更新快照），
`buf_overflow` = 解析缓冲达 1024 B 仍无完整帧而丢弃最老字节的次数。

> 快照在 `requests` 自增**之前**拍，所以 `/api/stats` 里的 `requests` 不含本次请求自身；
> `age_ms` 按 Reactor 拍快照的时刻计算，不随工作线程排队时间变长。
>
> **阶段 7 补充**：启动参数 `--inline` 时（Reactor 内直接路由，不经线程池），
> `pool_queue` / `pool_busy` / `pool_executed` / `pool_rejected` 恒为 `0`，其余字段口径不变。
> 字段集合没有变化，v1.1 客户端不需要改。

### 3.4 其它

- 未知路径：`{"code":1004,"data":null,"msg":"not found"}`，404。
- 非 GET：`{"code":1003,...}`，405。
- 请求非法：`{"code":1002,...}`，400，**响应后关闭连接**（避免残留半截请求污染后续解析）。
- 服务过载：`{"code":1009,"data":null,"msg":"server busy"}`，503，**响应后关闭连接**。
  触发条件只有一个：**任务队列满**（`--queue`，默认 1024）。这里选择「拒绝 + 断开」而不是排队，
  因为排队只会在内存里堆更多无法及时处理的请求；客户端重连即可。

## 4. 时序约定（共享内存消费）

1. 网关启动时 `ShmRing::open(base)`；打不开则 `--shm` 视为未启用，`/api/latest` 恒为 1001，并在启动日志里说明。
2. 消费时机：**每次处理请求前**以及每秒的 timerfd tick 里，非阻塞 `pop()` 直到空，只保留最后一条合法样本。
3. `seq` 回退或跳变都不影响服务：`/api/latest` 只保证「最近一次成功解析的样本」。
4. 载荷 `LEN != 8` 计入 `payload_err`，不更新快照。
5. 生产者退出后队列文件消失，网关已映射的内存仍可读（POSIX 语义），只是不再有新数据；`age_ms` 持续增长，可据此告警。

## 5. 能力进度

| 能力 | 状态 |
|---|---|
| 线程池执行 + eventfd 回投（响应不再在 Reactor 线程内生成） | ✅ 阶段 5 |
| 每连接一个在途请求（响应保序，省掉重排序队列） | ✅ 阶段 5 |
| 输出缓冲高水位 → 暂停解析 / 低水位恢复；队列满 → 503/1009 | ✅ 阶段 5 |
| `writev` 对比与发送系统调用统计 | ✅ 阶段 6（`strace` 计数；bpftrace 本机无 root） |
| `--inline` 直通（Reactor 内路由，`pool_executed=0`、无 1009） | ✅ 阶段 7 |
| 并发扫描与 P50/P95/P99 | ✅ 阶段 7（`loadgen --latency`） |
| 24 h 长稳 | 阶段 8 |

背压相关阈值（改之前先读 `src/net/gateway_main.cpp` 顶部）：

| 量 | 值 | 触顶行为 |
|---|---|---|
| 输出积压高水位 | 64 KiB | 暂停该连接解析，进 `paused_conns` |
| 输出积压低水位 | 16 KiB | 恢复解析（滞回） |
| 输入缓冲 | 64 KiB | 关连接（`Connection::kMaxInBuf`） |
| 任务队列 | `--queue`（1024） | 503 + 1009 + 关连接 |
| 完成队列 | `--queue` + 线程数 | 挡 worker（正常永不触发） |
