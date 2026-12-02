# 阶段 4 验收记录（VM 实测）

> 原始日志：VM `~/work/project-2/logs/stage4-<时间戳>/`（基线：`stage4-20261129-185206`，18:52 复跑；本阶段共 5 个批次，见 `docs/logs-index.md`）
> 重跑：`bash scripts/verify_stage4.sh`（默认 port=18084）
>
> **2026-11-29 17:40 补了一项**：方案 §7 故障矩阵里的「采集暂停 5 s」原来没有脚本覆盖，
> 现在 `verify_stage4.sh` 第 4 步会杀掉 producer 再连查两次 `/api/latest`，断言网关存活且 `age_ms` 递增。

## 结果（2026-11-29 16:35，失败项 0；17:40、18:52 两次复跑仍为 0）

> **项数口径**：脚本自己打印的汇总表是 **15 行**（构建 + 6 个单测 + 采集链路 + 挂载 + 「HTTP 检查（13 项）」一行 + 采集暂停 + `--no-shm` + 退出码 + 请求计数 + 清理）。
> 下表把其中的「HTTP 检查」拆成 13 行明细，所以是 21 行——两个数字不矛盾，21 行里有 6 行是 ctest、2 行是数据准备。
> 18:52 复跑：汇总 15 行全 PASS，明细 13 项全 PASS，失败项 0。

| 项 | 期望 | 实际 | 结果 |
|---|---|---|---|
| 构建 + 6 个单测（crc16/frame_parser/shm_ring/event_loop/http_parser/partial_write） | PASS | 22/59/48/34/62/27 项 | PASS |
| 采集链路（socat + sensor + 模拟器 2000 帧） | 队列有数据 | 已灌入 | PASS |
| 网关挂载队列 | 成功 | 成功 | PASS |
| `/health` | 200 code=0 | 200 | PASS |
| `/api/latest` | 200 含 seq/ax/spo2 | `{"seq":1033,"ax":-69,"ay":-71,"az":1049,"heart_rate":93,"spo2":...}` | PASS |
| `/api/stats` | 200 含统计字段 | 200 | PASS |
| 1 字节分段请求 | 200 | 200 | PASS |
| 两请求一次到达 | 200 + 200 | 200 + 200 | PASS |
| keep-alive 1000 连发 | 1000 个 200 | 1000 个 200 | PASS |
| 超长请求头（9 KB） | 431 | 431 | PASS |
| 超长请求体（CL=70000） | 413 | 413 | PASS |
| 非法请求行 | 400 | 400 | PASS |
| 非 GET 方法 | 405 | 405 | PASS |
| 未知路径 | 404 | 404 | PASS |
| 400 后关闭连接 | recv 返回空 | 空 | PASS |
| 慢客户端 300 流水线（SO_RCVBUF=4K，先不读） | 300 个完整响应 | 300 个 | PASS |
| **采集暂停 5 s（杀 producer）** | 网关存活 + `age_ms` 递增 | `age 6936 → 12019 ms` | PASS |
| 无共享内存降级（`--no-shm`） | 503 code=1001 | 503 code=1001 | PASS |
| 网关 SIGTERM 退出码 | 0 | 0 | PASS |
| 请求计数 | > 1000 | 1310 | PASS |
| 共享内存清理 | 无残留 | 无残留 | PASS |

退出前最终统计：`active=0 accepted=13 closed=13 requests=1310 bad=4 payload_err=0 seq=1033 dropped=0 fds=4`

### 「采集暂停」这一项为什么这么测

`/api/latest` 的语义是「最近一次成功解析的样本」，不是「当前一定有新鲜数据」。
杀掉 producer 后共享内存文件被 `shm_unlink`，但网关卡已映射的内存仍可读（POSIX 语义），
所以正确行为是 **HTTP 200 + 快照不变 + `age_ms` 继续增长**，而不是 503。
两次采样的 `age_ms` 差 ≥ 4 s 才算真的在涨（留 1 s 容差给调度）。

## 实现要点

| 点 | 做法 |
|---|---|
| 增量解析 | `Parser::feed(std::string&)` 就地消费前缀，状态机 RequestLine → Headers → Body → Complete；1 字节分段与多请求粘包都靠它天然成立 |
| 上限 | 头 8 KiB → 431/1006；体 64 KiB → 413/1005；`Content-Length` 非数字或重复冲突 → 400 |
| keep-alive | HTTP/1.1 默认保持；`Connection: close` 或 HTTP/1.0 无 `keep-alive` 则响应后关闭；错误响应一律关闭（避免半截请求污染后续） |
| 发送 | 头 + 体两个 `iovec` 一次 `writev`；部分写把剩余段按偏移拷进输出缓冲，交 `EPOLLOUT` 续发 |
| 背压雏形 | 输出积压 > 64 KiB 时暂停解析（完整版留给阶段 5 的线程池 + 503） |
| 数据源 | 每次请求前 + 每秒 tick 非阻塞 `pop()` 排空队列，只留最后一条；`LEN != 8` 计 `payload_err` 且不更新快照 |
| 解耦 | `http` 模块不依赖 `ipc`：路由的 data 片段由 gateway 以回调注入，单测直接喂假数据 |

## 实测暴露的一个语义缺陷（已修）

首轮 `payload_err=10`。原因：模拟器每 100 帧发一个心跳帧（`TYPE_HEARTBEAT`、`LEN=0`），而共享内存 `Slot` 里**没有 TYPE 字段**，网关只能按「`LEN != 8`」判畸形，把心跳误算成坏数据。

修法：心跳只表示链路存活，**不进队列**（`sensor_proc` 里 `type != kTypeData` 直接跳过）。修完 `payload_err=0`。
同时把这条写进 `docs/protocol.md` 6.1，避免后面的会话再“优化”回来。

## 待办（阶段 5）

- 固定线程池 `min(4, hardware_concurrency)`，有界任务队列；工作线程只生成响应，不碰 socket。
- 完成队列经 `eventfd` 回投 Reactor，由 Reactor 统一写回。
- 每连接最多一个在途请求（保证响应顺序）。
- 输出缓冲高水位：暂停解析 / 必要时 503，内存不许无限涨。
- 验收：并发 8/32/128 无崩溃无错配；慢客户端不拖垮全局；停止服务时线程池限时退出。
