// 阶段 5 验收：路由是纯函数——同样的 Snapshot 必得同样的字节，可多线程并发调用
#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "http/http_parser.h"
#include "http/router.h"
#include "test_check.h"

using namespace edge::http;

namespace {

Request make_req(const char* method, const char* target, bool keep_alive = true) {
  Request r;
  r.method = method;
  r.target = target;
  r.version = "HTTP/1.1";
  r.keep_alive = keep_alive;
  return r;
}

Snapshot sample_snapshot() {
  Snapshot s;
  s.uptime_s = 42;
  s.latest.has = true;
  s.latest.seq = 1024;
  s.latest.ax = -100;
  s.latest.ay = 200;
  s.latest.az = 1000;
  s.latest.heart_rate = 60;
  s.latest.spo2 = 95;
  s.latest.age_ms = 37;

  s.stats.frames_ok = 347280;
  s.stats.crc_err = 2;
  s.stats.len_err = 0;
  s.stats.ver_err = 0;
  s.stats.resync_bytes = 11;
  s.stats.buf_overflow = 0;
  s.stats.payload_err = 3;
  s.stats.dropped = 5;
  s.stats.queue_pending = 7;
  s.stats.queue_capacity = 1024;
  s.stats.requests = 347324;
  s.stats.bad_requests = 4;
  s.stats.active_conns = 2;
  s.stats.pool_queue = 3;
  s.stats.pool_busy = 4;
  s.stats.pool_executed = 999;
  s.stats.pool_rejected = 1;
  s.stats.inflight = 2;
  s.stats.paused_conns = 1;
  s.stats.out_backlog_peak = 70000;
  s.stats.uptime_s = 300;
  return s;
}

}  // namespace

int main() {
  const Snapshot snap = sample_snapshot();

  // ---------- 1. /health ----------
  {
    const Response r = route(make_req("GET", "/health"), snap);
    CHECK_EQ(r.status, 200);
    CHECK(r.body.find("\"code\":0") != std::string::npos);
    CHECK(r.body.find("\"uptime_s\":42") != std::string::npos);
    CHECK(r.keep_alive);
    CHECK(r.header_block().find("Connection: keep-alive") != std::string::npos);
  }

  // ---------- 2. /api/latest 有样本 ----------
  {
    const Response r = route(make_req("GET", "/api/latest"), snap);
    CHECK_EQ(r.status, 200);
    CHECK(r.body.find("\"seq\":1024") != std::string::npos);
    CHECK(r.body.find("\"ax\":-100") != std::string::npos);
    CHECK(r.body.find("\"ay\":200") != std::string::npos);
    CHECK(r.body.find("\"az\":1000") != std::string::npos);
    CHECK(r.body.find("\"heart_rate\":60") != std::string::npos);
    CHECK(r.body.find("\"spo2\":95") != std::string::npos);
    CHECK(r.body.find("\"age_ms\":37") != std::string::npos);
  }

  // ---------- 3. /api/latest 无样本：503 + 1001，但保持连接 ----------
  {
    Snapshot empty = snap;
    empty.latest.has = false;
    const Response r = route(make_req("GET", "/api/latest"), empty);
    CHECK_EQ(r.status, 503);
    CHECK(r.body.find("\"code\":1001") != std::string::npos);
    CHECK(r.keep_alive);  // 「暂无数据」不是请求错误，不掐连接
    CHECK_EQ(route(make_req("GET", "/api/latest", false), empty).keep_alive, false);
  }

  // ---------- 4. /api/stats 字段齐全（口径见 docs/http-api.md 3.3）----------
  {
    const Response r = route(make_req("GET", "/api/stats"), snap);
    CHECK_EQ(r.status, 200);
    const char* must[] = {"\"frames_ok\":347280", "\"crc_err\":2",  "\"len_err\":0",
                          "\"ver_err\":0",        "\"resync_bytes\":11",
                          "\"buf_overflow\":0",   "\"payload_err\":3",
                          "\"dropped\":5",        "\"queue_pending\":7",
                          "\"queue_capacity\":1024", "\"requests\":347324",
                          "\"bad_requests\":4",   "\"active_conns\":2",
                          "\"pool_queue\":3",     "\"pool_busy\":4",
                          "\"pool_executed\":999", "\"pool_rejected\":1",
                          "\"inflight\":2",       "\"paused_conns\":1",
                          "\"out_backlog_peak\":70000", "\"uptime_s\":300"};
    bool all = true;
    for (const char* k : must) {
      if (r.body.find(k) == std::string::npos) all = false;
    }
    CHECK(all);
    CHECK(r.body.rfind("{\"code\":0,\"data\":{\"frames_ok\"", 0) == 0);
    CHECK(r.body.size() > 1 && r.body.back() == '}');
  }

  // ---------- 5. 错误路径 ----------
  {
    const Response m = route(make_req("POST", "/health"), snap);
    CHECK_EQ(m.status, 405);
    CHECK(m.body.find("\"code\":1003") != std::string::npos);
    CHECK(!m.keep_alive);  // 错误响应一律关闭

    const Response n = route(make_req("GET", "/nope"), snap);
    CHECK_EQ(n.status, 404);
    CHECK(n.body.find("\"code\":1004") != std::string::npos);
    CHECK(!n.keep_alive);
  }

  // ---------- 6. query 串不参与路由 ----------
  {
    const Response r = route(make_req("GET", "/api/stats?x=1&y=2"), snap);
    CHECK_EQ(r.status, 200);
  }

  // ---------- 7. 纯函数：同一快照 → 逐字节相同 ----------
  {
    const Request req = make_req("GET", "/api/stats");
    const Response a = route(req, snap);
    const Response b = route(req, snap);
    CHECK_EQ(a.status, b.status);
    CHECK(a.body == b.body);
    CHECK(a.header_block() == b.header_block());
  }

  // ---------- 8. 并发调用：4 线程 × 500 次，输出必须完全一致 ----------
  {
    const std::string ref_stats = route(make_req("GET", "/api/stats"), snap).body;
    const std::string ref_latest = route(make_req("GET", "/api/latest"), snap).body;
    std::atomic<int> mismatch{0};
    std::atomic<int> done{0};

    std::vector<std::thread> ths;
    for (int t = 0; t < 4; ++t) {
      ths.emplace_back([&] {
        for (int i = 0; i < 500; ++i) {
          if (route(make_req("GET", "/api/stats"), snap).body != ref_stats) ++mismatch;
          if (route(make_req("GET", "/api/latest"), snap).body != ref_latest) ++mismatch;
          ++done;
        }
      });
    }
    for (auto& th : ths) th.join();

    CHECK_EQ(mismatch.load(), 0);
    CHECK_EQ(done.load(), 2000);
  }

  return test::report("test_router");
}
