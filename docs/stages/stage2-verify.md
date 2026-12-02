# 阶段 2 验收记录（VM 实测）

> 原始日志：VM `~/work/project-2/logs/stage2-<时间戳>/`（最近一次：`stage2-20261129-174339`）
> 重跑：`bash scripts/verify_stage2.sh`
>
> **2026-11-29 复跑修正**：阶段 4 之后心跳帧不再进队列（`docs/protocol.md` 6.1），
> 而本脚本原来用「含心跳」的 10 万帧当输入，于是 `got/gaps` 会少 `N/100`（实测 got=99000 / gaps=999，
> 满队列轮 drop 也从 3976 变 3926），看起来像丢帧。
> 修法：给 `sensor_sim.py` 加 `--heartbeat-every 0`，队列层压测只发 `TYPE_DATA`；
> 心跳「不进队列」这条语义由阶段 4 的 `payload_err=0` 继续守着。复跑后回到 `got=100000 gaps=0`。

## 结果（2026-11-29 16:02，失败项 0；17:43 复跑仍为 0）

| 项 | 期望 | 实际 | 结果 |
|---|---|---|---|
| 构建（Release） | 成功 | 成功 | PASS |
| `ctest crc16` / `frame_parser` / `shm_ring` | PASS | 22 / 59 / 48 项 | PASS |
| 队列创建 | `/dev/shm/stage2-e2e` 存在 | 存在 | PASS |
| 端到端 10 万帧（sensor → shm → dump） | `got=100000 gaps=0 dropped=0` | `got=100000 gaps=0 dropped=0` | PASS |
| 生产者退出清理 | `/dev/shm` 无残留 | 已删除 | PASS |
| 队列满（无消费者，5 000 帧） | `put=1024 drop=3976` | `put=1024 drop=3976` | PASS |
| `kill -9` 后残留 | 残留存在（预期） | 存在 | PASS |
| 同名重建（自动清残留） | 启动成功 | 启动成功 | PASS |
| 重建后正常退出 | 无残留 | 无残留 | PASS |
| ASan + UBSan 下 `test_shm_ring` | 无报告 | 48 项 PASS，无报告 | PASS |

## 关键实测数字

| 场景 | 数字 |
|---|---|
| 跨进程 100 万帧（Release，背压重试） | **1 886 792 帧/秒**，530 ms，48 项断言全过 |
| 同用例 ASan 构建 | 1 443 001 帧/秒，693 ms，无 sanitizer 报告 |
| 满队列 1 034 次 push | 1 ms（常数时间，未阻塞） |
| 端到端 10 万帧（含串口解析 + 共享内存） | 0 丢弃、0 乱序 |

## 设计要点（可讲给面试官）

1. **push 永不阻塞**：`sem_trywait(slots)` 失败即 `dropped++` 返回 false。采集进程若被背压卡住，串口读会丢数据且无法计数，反而更糟。
2. **计数与数据一致性分离**：两个具名信号量只做计数；槽位数据的可见性靠 `write_idx` 的 release store / `read_idx` 的 acquire load（信号量不提供数据屏障语义）。
3. **崩溃自愈**：`create()` 入口先 `cleanup_stale()`（shm_unlink + 两个 sem_unlink），否则 `O_EXCL` 会失败、或消费者挂到旧信号量上读到脏数据。
4. **销毁归属明确**：只有生产者调 `destroy()`；消费者只 `close()`。避免消费者把还在用的队列 unlink 掉。
5. **布局冻结在头文件**：`shm_layout.h` 里用 `static_assert` 卡住「2 的幂容量」「atomic 无锁」「slot 装得下最大 payload」「总量 < 16 MB」。

## 满队列用例为什么是 `put=1024 drop=3976`

不启消费者、灌 5 000 帧，容量 1 024：
- 前 1 024 帧入队成功 → `shm_put=1024`
- 之后每次 `sem_trywait` 都 EAGAIN → `shm_drop` 精确等于 3 976
这个等式同时证明「丢弃计数准确」和「采集侧未被阻塞」（否则 sensor 的读循环会卡住，帧数会远小于 5 000）。

## 待办（阶段 3 接手）

- `gateway_proc` 用 `ShmRing::open()` 消费，把 `Sample` 转成 `/api/latest` 的 JSON。
- 阶段 3 起 `shm_dump` 仅作为排查工具保留。
