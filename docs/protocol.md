# 帧协议规范 v1（冻结）

> 本文件的数值必须与 `include/common/protocol.h` 逐字一致。改任何一处，必须同时改另一处，并在 PR/commit 说明。
> 协议已于阶段 0 冻结，后续阶段的实现不得单方面修改；确需变更则升 `VER`。

## 1. 物理层

| 项 | 值 |
|---|---|
| 接口 | 串口 / PTY（开发期用 `socat` 造虚拟串口） |
| 波特率 | 115200 |
| 数据格式 | 8N1（8 数据位、无校验、1 停止位） |
| 流控 | 无 |
| 打开方式 | `O_RDWR \| O_NOCTTY \| O_NONBLOCK` + `cfmakeraw` |
| 帧间隔 | 默认 20 ms（50 Hz），允许连续粘包 |

## 2. 帧格式

```text
+--------+-----+------+-------+-------+---------+-------+
| SOF    | VER | TYPE | LEN   | SEQ   | PAYLOAD | CRC16 |
| 2 B    | 1 B | 1 B  | 2 B   | 4 B   | N B     | 2 B   |
| 0xAA55 | 0x01| ...  | LE    | LE    | N≤512   | LE    |
+--------+-----+------+-------+-------+---------+-------+
```

| 偏移 | 字段 | 长度 | 取值 | 说明 |
|---|---|---:|---|---|
| 0 | SOF | 2 B | `0xAA 0x55` | 字节序列固定，不参与端序转换 |
| 2 | VER | 1 B | `0x01` | 当前仅支持 1；其他值 CRC 通过后丢弃 |
| 3 | TYPE | 1 B | `0x01` 数据 / `0x02` 心跳 | 阶段 1 只透传，不解析 |
| 4 | LEN | 2 B | `0x0000`–`0x0200` | **PAYLOAD 字节数**，小端 |
| 6 | SEQ | 4 B | 递增 | 小端，用于丢帧/乱序判断 |
| 10 | PAYLOAD | LEN B | 不透明字节 | 阶段 1 不做业务解析，原样入队 |
| 10+LEN | CRC16 | 2 B | 小端 | 覆盖 `VER` 到 `PAYLOAD` 末字节 |

## 3. 长度定义

| 常量 | 值 | 含义 |
|---|---:|---|
| `kHeaderLen` | 10 | SOF+VER+TYPE+LEN+SEQ，不含 CRC |
| `kTrailerLen` | 2 | CRC16 |
| `kMaxPayload` | 512 | PAYLOAD 上限 |
| `kMaxFrameLen` | 524 | `10 + 512 + 2`，最大整帧 |
| `kRxBufferCap` | 1024 | 解析器接收缓冲上限（容忍垃圾字节与半帧） |

- `LEN = 0` 合法（心跳帧），整帧 12 B。
- 整帧长度公式：`frame_len(n) = 12 + n`，`n ∈ [0, 512]`。
- **接收缓冲上限与最大帧长不是同一个量**：前者包含垃圾字节，取 1024 是为了在丢包/噪声后仍能重新同步。

## 4. 字节序与序列化

- 所有多字节字段一律**小端**。
- **禁止** 用 `struct` 整块 `memcpy` 解帧（结构体对齐会插 padding，且端序依赖宿主）。只加 `#pragma pack` 也不解决端序问题。
- 统一使用 `include/common/protocol.h` 的 `read_le16` / `read_le32` / `write_le16` / `write_le32` 逐字段读写。
- SOF 按字节比较，不做端序处理。

## 5. CRC16

| 项 | 值 |
|---|---|
| 算法 | CRC-16/CCITT-FALSE |
| poly | `0x1021` |
| init | `0xFFFF` |
| refin / refout | false / false |
| xorout | `0x0000` |
| 覆盖范围 | `VER` 首字节 → `PAYLOAD` 末字节，共 `8 + LEN` 字节 |
| 排除 | SOF、CRC 自身 |
| 写入 | 结果小端 2 B |
| 实现 | 256 项查表（编译期生成），不逐位循环 |

### 校验向量

| 输入 | 期望 |
|---|---|
| 空串（len=0） | `0xFFFF` |
| `"123456789"` | `0x29B1` |
| `{0x00}` | `0xE1F0` |

**整帧示例**（`LEN=8, SEQ=1, PAYLOAD=01..08`，TYPE=0x01）：

```text
AA 55 01 01 08 00 01 00 00 00 01 02 03 04 05 06 07 08 60 F2
└SOF┘ V  T  └LEN┘ └───SEQ───┘ └──────PAYLOAD──────┘ └CRC┘
                                                    = 0xF260
```

- 反例：若误把 SOF 算进 CRC，结果为 `0xFB42`。`tests/test_crc16.cpp` 保留该断言，一旦范围写错立即失败。
- **心跳帧**（`LEN=0, SEQ=0x01020304, TYPE=0x01`）：`01 01 00 00 04 03 02 01 6E 2B` → CRC `0x2B6E`。

## 6. 异常处理（解析器行为，逐条可测）

| 情况 | 动作 | 计数 |
|---|---|---|
| 收到 SOF 之前的垃圾字节 | 逐字节丢弃直至匹配 `0xAA 0x55` | `resync_bytes++` |
| `LEN > kMaxPayload` | 丢弃当前 SOF 首字节，从下一字节重扫 | `len_err++` |
| 缓冲达 1024 B 仍无完整帧 | 丢弃最老字节，保持扫描 | `buf_overflow++` |
| CRC 不符 | 丢弃当前 SOF 首字节后重扫，**不跳过 LEN** | `crc_err++` |
| `VER != 0x01` | CRC 通过后丢弃 | `ver_err++` |
| 半帧到达 | 保留缓冲，等待下一批数据 | — |
| 粘包（多帧一次到达） | 循环解析直至缓冲不足一帧 | — |
| 采集暂停 | 保留最后值，不报错 | — |

> 坏帧只丢 1 字节而不是整帧：坏帧内部可能嵌着真实帧头，整帧跳过会连带丢掉好帧。代价是重扫开销，实测 10 万帧无压力。

## 6.1 TYPE_DATA 的载荷编码

阶段 4 起网关要把 payload 转成 JSON，所以在协议层把 `TYPE_DATA` 的载荷固定下来（`TYPE_HEARTBEAT` 的 `LEN` 必须为 0）：

| 偏移 | 字段 | 类型 | 单位 | 说明 |
|---:|---|---|---|---|
| 0 | ax | int16 LE | milli-g | 1 g = 1000 |
| 2 | ay | int16 LE | milli-g | |
| 4 | az | int16 LE | milli-g | |
| 6 | heart_rate | uint8 | bpm | |
| 7 | spo2 | uint8 | % | |

- `TYPE_DATA` 的 `LEN` 必须等于 8；不等于 8 视为畸形帧：解析器仍按 CRC 交付，但网关侧计入 `payload_err` 并**不更新**最新快照。
- `TYPE_HEARTBEAT` 只表示链路存活，**不进入共享内存队列**——队列里的 `Slot` 没有 TYPE 字段，混入后会被误判为畸形载荷。
- 示例：`AA 55 01 01 08 00 01 00 00 00 9C FF 9C FF E8 03 3C 5F 39 DF`
  → ax=-100, ay=-100, az=1000, heart_rate=60, spo2=95。

## 6.2 统计字段命名（跨进程统一）

| 阶段 1/2 输出（sensor_proc） | 阶段 4 输出（/api/stats） | 含义 |
|---|---|---|
| `ok` | `frames_ok` | 成功解析帧数 |
| `crc_err` | `crc_err` | CRC 不符次数 |
| `len_err` / `ver_err` | 同名字段 | LEN 超限 / 版本不符 |
| `resync`（带 B 单位） | `resync_bytes`（纯数字） | 重新同步丢弃的字节 |
| `buf_ovf` | `buf_overflow` | 解析缓冲裁剪次数。**当前实现下恒为 0**（构造函数把 cap 抬到 ≥ `kMaxFrameLen`=524，合法帧都装得下，该分支不可达），作为契约兜底保留；`test_frame_parser` 用例 11b 守着「不误报」 |
| `shm_drop` | `dropped`（来自共享内存头） | 队列满丢弃帧数 |
| —（阶段 4 新增，采集侧不统计） | `payload_err` | 网关从队列取出样本时 `TYPE_DATA` 的 `LEN≠8` 的次数；**只计数、不更新快照** |
| —（阶段 4 新增） | `queue_pending` / `queue_capacity` | 队列当前积压与容量（读共享内存头） |

> 早期 `sensor_proc` 的 `resync=123B` 带单位是给人读的；JSON 里必须用纯数字，字段名以本表为准。
> HTTP 侧的 `requests` / `bad_requests` / `pool_executed` 属于网关口径，不在本表；它们的关系见 `docs/http-api.md` 3.3。

## 7. 一致性要求

| 要求 | 校验方式 |
|---|---|
| C++ 与 Python 的 CRC 结果一致 | `python3 tools/frame_codec.py --selftest` + `ctest -R crc16` |
| 文档与头文件常量一致 | `python3 tools/check_protocol_consts.py`（5 个长度常量 + CRC poly/init，退出码=不一致项数） |
| 示例帧字节一致 | `tests/test_crc16.cpp` 的 `kSampleFrame` 与本文第 5 节 hex 逐字节相同 |

## 8. 共享内存实例的生命周期

队列以「名字」标识（`/dev/shm/<base>` 与两个命名信号量）。生产者 `create()` **会先无条件清掉
同名残留**再 `O_EXCL` 新建——这是为了让崩溃重启不必人工干预，代价是：生产者重启期间仍挂着旧映射的
消费者，会继续读一份**不再更新的死队列**，表现得像「一切正常但数据停更」。

约定：

| 角色 | 行为 |
|---|---|
| 生产者 `create()` | 清残留 → 新建。若同时存在两个生产者，后起的那个会把先起的队列摘掉，**不做互斥** |
| 消费者 `open()` | 只在启动时挂一次，失败退避重试 200 ms（覆盖「create 还没写完 header」的窗口） |
| 消费者运行中 | 每秒比对一次 `stat("/dev/shm/<base>")` 的 dev/ino；**变了就 close 并重挂**。这样可以发现生产者重启 |
| 对象已 unlink 但未重建 | `stat` 失败，**不重挂**，继续读旧映射。这是既定行为：`/api/latest` 仍返回最后一次快照，`age_ms` 持续增长 |

因此「同一时刻只允许一个生产者」由部署保证，不由队列保证；`generation` 之类的实例标识没有实现，
检测靠的是文件系统 inode——它足够区分「重建」和「还在」，且不需要改帧头或升版本号。

## 9. 版本演进

- `VER` 只增不减；老版本帧在新解析器里按 `ver_err` 丢弃并计数，不崩溃。
- 新增字段只能追加在 PAYLOAD 内，帧头布局不变；否则必须升 `VER`。
