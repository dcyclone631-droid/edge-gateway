# 24 小时长稳报告

> 状态：模板待填。**未真实跑满 24 h 前，不得在简历中写"完成 24 h 长稳"。**
>
> 跑之前先看两件事：① 阶段 3 的 1800 s 档已经过了（见 `docs/stage3-verify.md`），
> 那是这条 24 h 的前置门槛；② 工具不是以前的 stub 了，用法见 §0。

## 0. 怎么跑（一行，别手搓）

```bash
# 脱离 ssh：断开不影响；日志落在 logs/soak-<时间戳>/
setsid bash scripts/run_soak.sh 86400 16 8 18120 </dev/null >/tmp/soak-launch.log 2>&1 &

# 看进度（loadgen 每 60 s 一行窗口：qps / p50 / p99 / max）
tail -f logs/soak-<时间戳>/load.txt

# 跑完看判定
cat logs/soak-<时间戳>/summary.txt
```

`run_soak.sh` 自己会做：检查无残留网关 → 建 PTY → 起 `sensor_proc`（**生产者先建队列**）→
起网关 → `soak.py --load none` 旁路采样 → 每 5 min 一次 `/health` → 跑 `loadgen` →
停压静置 5 s 再采 FD/RSS → SIGTERM 网关验优雅退出 → 九项判定 → 退出码 = 失败项数。

## 1. 基本信息

| 项 | 值 |
|---|---|
| 开始时间 | |
| 结束时间 | |
| 实际时长 | |
| 进程版本 | commit __（`git -C ~/work/project-2 rev-parse --short HEAD`） |
| 环境 | Ubuntu 22.04 VM，4 vCPU / 3.8 GB（`docs/stage0-verify.md`） |
| 执行模式 | `pool`（默认路径；`--inline` 的吞吐数据在 `docs/stage7-verify.md`） |

## 2. 负载参数

| 项 | 值 |
|---|---|
| 编排脚本 | `scripts/run_soak.sh 86400 16 8 18120` |
| 压测工具 | `build/loadgen`（单线程 epoll、固定连接 keep-alive；wrk 在本机装不上） |
| 连接 / 在途 | `--conns 16 --pipeline 8`（128 在途，每连接串行） |
| 目标接口 | `/api/stats`（≈330 B 响应，与 `benchmark.md` 同口径） |
| 采集链路 | 全链路：socat PTY → `sensor_proc`（200 Hz）→ 共享内存 → 网关 |
| 采样 | `soak.py --load none --interval 10`，即每 10 s 一个点，共约 8 640 点 |
| 健康检查 | 每 5 min 一次 `/health` |
| RSS 阈值 | 32 MB（`RSS_MAX_GROWTH=32768`；24 h 尺度下 glibc arena 会正常增长，取严了会假 FAIL） |

> 为什么是 16×8 而不是更大的档：这台 4 vCPU 上全链路要同时跑网关(4 worker) + loadgen + sensor +
> socat，32×8 实测 p50 从 56 ms 涨到 102 ms、QPS 反而降到 2.4k——机器已经满了。
> 长稳要的是「稳定压力下不泄漏」，不是「压到极限」，压满了只会把调度抖动当成内存问题。

## 3. 结果

| 指标 | 值 |
|---|---|
| 总请求数 | |
| 错误数（`other`/`eof`） | |
| QPS（全程均值 / 首末窗口） | |
| P50 / P95 / P99（全程） | |
| FD 空载基线 → 压测期 min/max → 静置后 | |
| RSS 基线 → 压测期 min/max → 静置后 | |
| RSS 趋势（前 1/3 → 后 1/3 均值） | |
| 采样点数（预期 8 640） | |

## 4. 异常事件

| 时间 | 现象 | 原因 | 处理 |
|---|---|---|---|
| | | | |

## 5. 结论

- [ ] 服务 24 h 未崩溃（`soak.py` 全程采样到进程，`samples.csv` 无 `-1`）
- [ ] FD：停压静置后回到空载基线（差 ≤ 2）。**不看「压测期极差」**——连接在抖动，那个值必然大
- [ ] RSS：终点涨幅 < 阈值，**且**前 1/3→后 1/3 均值变化 < 阈值（两条都过才算）
- [ ] 请求量持续增长、`other=0`、`eof=0`
- [ ] 健康检查全部 200
- [ ] SIGTERM 优雅退出（rc=0 且日志有 `final`）

## 6. 原始数据（`logs/soak-<时间戳>/`）

| 文件 | 内容 |
|---|---|
| `summary.txt` | 逐步检查 + 九项判定，与报告 §5 一一对应 |
| `samples.csv` | `t,fd,rss_kb,ok,err`，10 s 一点，作图/复算都从这个文件来 |
| `load.txt` | loadgen 每 60 s 一行窗口 + 最后的 `requests/qps` 与 `lat_us` 汇总 |
| `gateway.log` | 网关 stderr（含 `final` 统计） |
| `health.log` | 每 5 min 一行 `HH:MM:SS code` |
| `baseline.txt` | 空载 `fd_base` / `rss_base_kb`，判据的参照点 |

> `logs/` 在 `.gitignore` 里，原始日志只留在跑验收的机器上。入库的是本报告与
> `docs/logs-index.md` 里的那一行——**跑完记得回去补一行**，否则重建机器后说不清这批数据。
