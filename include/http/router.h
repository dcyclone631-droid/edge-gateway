#pragma once
//
// 路由：请求 → 响应
//
// 阶段 5 起是**纯函数**：只依赖 `Request` 和 `Snapshot` 两个入参，不读任何全局/成员状态，
// 因此可以被线程池里的多个 worker 并发调用，不需要锁。
//
// 代价是快照必须由 Reactor 线程**在提交任务前**拍好（全为整数，拷贝廉价），
// 好处是「路由 + JSON 拼装」整体搬出了 Reactor。
//
// 与数据源解耦：http 模块不依赖 ipc，gateway 负责把共享内存样本塞进 Snapshot。
//
#include <cstddef>
#include <cstdint>
#include <string>

#include "http/http_parser.h"
#include "http/http_response.h"

namespace edge::http {

// /api/latest 的数据行（age_ms 已在拍快照时算好）
struct LatestRow {
  bool has = false;
  uint64_t seq = 0;
  int16_t ax = 0;
  int16_t ay = 0;
  int16_t az = 0;
  uint8_t heart_rate = 0;
  uint8_t spo2 = 0;
  long long age_ms = 0;
};

// /api/stats 的数据行（口径见 docs/protocol.md 6.2 与 docs/http-api.md 3.3）
struct StatsRow {
  uint64_t frames_ok = 0;
  uint64_t crc_err = 0;
  uint64_t len_err = 0;
  uint64_t ver_err = 0;
  uint64_t resync_bytes = 0;
  uint64_t buf_overflow = 0;
  uint64_t payload_err = 0;
  uint64_t dropped = 0;
  uint64_t queue_pending = 0;
  uint32_t queue_capacity = 0;
  uint64_t requests = 0;
  uint64_t bad_requests = 0;
  size_t active_conns = 0;
  // 阶段 5：线程池与背压
  uint64_t pool_queue = 0;
  uint64_t pool_busy = 0;
  uint64_t pool_executed = 0;
  uint64_t pool_rejected = 0;
  uint64_t inflight = 0;
  uint64_t paused_conns = 0;
  uint64_t out_backlog_peak = 0;
  uint64_t uptime_s = 0;
};

struct Snapshot {
  uint64_t uptime_s = 0;
  LatestRow latest;
  StatsRow stats;
};

// 纯函数：入参决定输出，可在任意线程并发调用
Response route(const Request& req, const Snapshot& snap);

}  // namespace edge::http
