#include "http/router.h"

#include <cstdio>

namespace edge::http {

namespace {

Response ok(std::string data_json, bool keep_alive) {
  return Response::json(200, "{\"code\":0,\"data\":" + data_json + "}", keep_alive);
}

Response no_data(bool keep_alive) {
  // 无样本属于「暂不可用」，不是请求错误：keep_alive 跟随请求
  return Response::json(503, "{\"code\":1001,\"data\":null,\"msg\":\"no sample\"}", keep_alive);
}

std::string health_json(uint64_t uptime_s) {
  char buf[96];
  std::snprintf(buf, sizeof(buf), "{\"status\":\"ok\",\"uptime_s\":%llu}",
                static_cast<unsigned long long>(uptime_s));
  return buf;
}

std::string latest_json(const LatestRow& r) {
  char buf[256];
  std::snprintf(buf, sizeof(buf),
                "{\"seq\":%llu,\"ax\":%d,\"ay\":%d,\"az\":%d,\"heart_rate\":%u,"
                "\"spo2\":%u,\"age_ms\":%lld}",
                static_cast<unsigned long long>(r.seq), static_cast<int>(r.ax),
                static_cast<int>(r.ay), static_cast<int>(r.az),
                static_cast<unsigned>(r.heart_rate), static_cast<unsigned>(r.spo2), r.age_ms);
  return buf;
}

std::string stats_json(const StatsRow& s) {
  char buf[1024];
  std::snprintf(
      buf, sizeof(buf),
      "{\"frames_ok\":%llu,\"crc_err\":%llu,\"len_err\":%llu,\"ver_err\":%llu,"
      "\"resync_bytes\":%llu,\"buf_overflow\":%llu,\"payload_err\":%llu,"
      "\"dropped\":%llu,\"queue_pending\":%llu,\"queue_capacity\":%u,"
      "\"requests\":%llu,\"bad_requests\":%llu,\"active_conns\":%zu,"
      "\"pool_queue\":%llu,\"pool_busy\":%llu,\"pool_executed\":%llu,\"pool_rejected\":%llu,"
      "\"inflight\":%llu,\"paused_conns\":%llu,\"out_backlog_peak\":%llu,"
      "\"uptime_s\":%llu}",
      static_cast<unsigned long long>(s.frames_ok),
      static_cast<unsigned long long>(s.crc_err),
      static_cast<unsigned long long>(s.len_err),
      static_cast<unsigned long long>(s.ver_err),
      static_cast<unsigned long long>(s.resync_bytes),
      static_cast<unsigned long long>(s.buf_overflow),
      static_cast<unsigned long long>(s.payload_err),
      static_cast<unsigned long long>(s.dropped),
      static_cast<unsigned long long>(s.queue_pending), s.queue_capacity,
      static_cast<unsigned long long>(s.requests),
      static_cast<unsigned long long>(s.bad_requests), s.active_conns,
      static_cast<unsigned long long>(s.pool_queue),
      static_cast<unsigned long long>(s.pool_busy),
      static_cast<unsigned long long>(s.pool_executed),
      static_cast<unsigned long long>(s.pool_rejected),
      static_cast<unsigned long long>(s.inflight),
      static_cast<unsigned long long>(s.paused_conns),
      static_cast<unsigned long long>(s.out_backlog_peak),
      static_cast<unsigned long long>(s.uptime_s));
  return buf;
}

}  // namespace

Response route(const Request& req, const Snapshot& snap) {
  if (req.method != "GET") return Response::error(405, 1003, "method not allowed");

  const std::string path = req.path();
  if (path == "/health") return ok(health_json(snap.uptime_s), req.keep_alive);

  if (path == "/api/latest") {
    if (!snap.latest.has) return no_data(req.keep_alive);
    return ok(latest_json(snap.latest), req.keep_alive);
  }

  if (path == "/api/stats") return ok(stats_json(snap.stats), req.keep_alive);

  return Response::error(404, 1004, "not found");
}

}  // namespace edge::http
