// gateway_proc：单 Reactor + epoll ET + 固定线程池 + 背压（阶段 5）
//
// 线程边界（改代码前先读）：
//   * Reactor 线程独占：连接表、解析器、共享内存消费者、全部统计计数。
//   * 工作线程只拿到 (Request, Snapshot) 的值拷贝，调 http::route 生成 Response，
//     经完成队列 + eventfd 交回 Reactor 统一发送。工作线程**不碰 fd、不碰 conns_**。
//   * 每连接同时最多一个在途请求 → 响应天然有序，无需重排序队列。
//   * 输出积压 ≥ 高水位就停止解析该连接（背压），降到低水位由迭代钩子恢复。
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "http/http_parser.h"
#include "http/http_response.h"
#include "http/router.h"
#include "ipc/shm_ring.h"
#include "net/connection.h"
#include "net/event_loop.h"
#include "thread/completion_queue.h"
#include "thread/thread_pool.h"

using edge::Connection;
using edge::EventLoop;

namespace {

// 输出缓冲高/低水位：≥ 高水位停止解析，≤ 低水位恢复（滞回避免抖动）
constexpr size_t kOutHighWater = 64 * 1024;
constexpr size_t kOutLowWater = 16 * 1024;

struct Config {
  int port = 8080;
  int backlog = 512;
  int idle_ms = 30000;
  int stats_ms = 5000;
  int threads = 0;       // 0 = min(4, hardware_concurrency)
  int queue = 1024;      // 任务队列上限（有界）
  int shutdown_ms = 2000;
  int sndbuf = 0;        // >0 时强制 accepted socket 的 SO_SNDBUF（压测/背压实验用）
  // 阶段 6：头+体的发送方式，仅用于系统调用对照实验，不改变字节流
  Connection::SendMode send_mode = Connection::SendMode::Writev;
  // 阶段 7：--inline 让 Reactor 直接路由，不经过线程池/完成队列（对照实验）
  bool inline_mode = false;
  std::string shm = "edge-gateway";
  bool use_shm = true;
};

void usage(const char* prog) {
  std::fprintf(stderr,
               "用法: %s [--port 8080] [--backlog 512] [--idle-ms 30000] [--stats-ms 5000]\n"
               "      [--threads 0] [--queue 1024] [--shutdown-ms 2000] [--sndbuf 0]\n"
               "      [--send-mode writev|two-send] [--inline]\n"
               "      [--shm edge-gateway] [--no-shm]\n",
               prog);
}

// 严格解析十进制整数：整串必须被消费（拒绝 "123abc"），并落在 [lo, hi] 内。
// 不用 atoi 的原因：它失败返回 0，而 0 常常本身是个合法值，错误就被后续
// 默认值或 clamp 悄悄盖住了（`--idle-ms abc` 会变成 100 然后启动成功）。
static bool parse_int_arg(const char* name, const char* s, long lo, long hi, int& out) {
  if (s == nullptr || *s == '\0') {
    std::fprintf(stderr, "%s 缺少数值\n", name);
    return false;
  }
  const char* end = s + std::strlen(s);
  long v = 0;
  const auto r = std::from_chars(s, end, v);
  if (r.ec != std::errc() || r.ptr != end) {
    std::fprintf(stderr, "%s 需要十进制整数，收到: %s\n", name, s);
    return false;
  }
  if (v < lo || v > hi) {
    std::fprintf(stderr, "%s 超出范围 [%ld, %ld]，收到: %ld\n", name, lo, hi, v);
    return false;
  }
  out = static_cast<int>(v);
  return true;
}

bool parse_args(int argc, char** argv, Config& cfg) {
  for (int i = 1; i < argc; ++i) {
    const bool has_next = (i + 1 < argc);
    if (std::strcmp(argv[i], "--port") == 0 && has_next) {
      if (!parse_int_arg("--port", argv[++i], 1, 65535, cfg.port)) return false;
    } else if (std::strcmp(argv[i], "--backlog") == 0 && has_next) {
      if (!parse_int_arg("--backlog", argv[++i], 1, 65535, cfg.backlog)) return false;
    } else if (std::strcmp(argv[i], "--idle-ms") == 0 && has_next) {
      if (!parse_int_arg("--idle-ms", argv[++i], 100, 3600000, cfg.idle_ms)) return false;
    } else if (std::strcmp(argv[i], "--stats-ms") == 0 && has_next) {
      if (!parse_int_arg("--stats-ms", argv[++i], 100, 3600000, cfg.stats_ms)) return false;
    } else if (std::strcmp(argv[i], "--threads") == 0 && has_next) {
      if (!parse_int_arg("--threads", argv[++i], 0, 64, cfg.threads)) return false;
    } else if (std::strcmp(argv[i], "--queue") == 0 && has_next) {
      if (!parse_int_arg("--queue", argv[++i], 1, 1 << 20, cfg.queue)) return false;
    } else if (std::strcmp(argv[i], "--shutdown-ms") == 0 && has_next) {
      if (!parse_int_arg("--shutdown-ms", argv[++i], 0, 600000, cfg.shutdown_ms)) return false;
    } else if (std::strcmp(argv[i], "--sndbuf") == 0 && has_next) {
      if (!parse_int_arg("--sndbuf", argv[++i], 0, 1 << 30, cfg.sndbuf)) return false;
    } else if (std::strcmp(argv[i], "--send-mode") == 0 && has_next) {
      const char* v = argv[++i];
      if (std::strcmp(v, "writev") == 0) {
        cfg.send_mode = Connection::SendMode::Writev;
      } else if (std::strcmp(v, "two-send") == 0) {
        cfg.send_mode = Connection::SendMode::TwoSend;
      } else {
        std::fprintf(stderr, "--send-mode 只支持 writev / two-send，收到: %s\n", v);
        return false;
      }
    } else if (std::strcmp(argv[i], "--inline") == 0) {
      cfg.inline_mode = true;
    } else if (std::strcmp(argv[i], "--shm") == 0 && has_next) {
      cfg.shm = argv[++i];
    } else if (std::strcmp(argv[i], "--no-shm") == 0) {
      cfg.use_shm = false;
    } else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
      usage(argv[0]);
      std::exit(0);
    } else {
      std::fprintf(stderr, "未知参数: %s\n", argv[i]);
      usage(argv[0]);
      return false;
    }
  }
  if (cfg.port <= 0 || cfg.port > 65535) return false;
  if (cfg.idle_ms < 100) cfg.idle_ms = 100;
  if (cfg.stats_ms < 100) cfg.stats_ms = 100;
  if (cfg.threads < 0 || cfg.threads > 64) return false;
  if (cfg.queue < 1 || cfg.queue > (1 << 20)) return false;
  if (cfg.shutdown_ms < 0) cfg.shutdown_ms = 0;
  if (cfg.sndbuf < 0) return false;
  return true;
}

long long now_ms() {
  using namespace std::chrono;
  return static_cast<long long>(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

size_t count_open_fds() {
  DIR* d = ::opendir("/proc/self/fd");
  if (d == nullptr) return 0;
  size_t n = 0;
  while (::readdir(d) != nullptr) ++n;
  ::closedir(d);
  return n >= 3 ? n - 3 : n;
}

struct Latest {
  bool has = false;
  uint64_t seq = 0;
  uint64_t ts_ms = 0;
  int16_t ax = 0;
  int16_t ay = 0;
  int16_t az = 0;
  uint8_t heart_rate = 0;
  uint8_t spo2 = 0;
};

struct Stats {
  uint64_t accepted = 0;
  uint64_t closed = 0;
  uint64_t requests = 0;
  uint64_t bytes_in = 0;
  uint64_t responses = 0;
  uint64_t payload_err = 0;
  uint64_t bad_requests = 0;
  uint64_t samples_ok = 0;
  uint64_t overload_503 = 0;     // 任务队列满 → 503
  uint64_t pause_events = 0;     // 进入背压的次数
  uint64_t resume_events = 0;    // 从背压恢复的次数
  uint64_t orphan_completions = 0;  // 连接已关闭才回投的完成项
  uint64_t stale_completions = 0;   // req_id 对不上（正常应为 0）
  uint64_t inflight = 0;         // 当前有在途请求的连接数
  size_t out_backlog_peak = 0;   // 单连接输出积压峰值
};

// 工作线程 → Reactor 的唯一载荷
struct Completion {
  uint64_t conn_id = 0;
  uint64_t req_id = 0;
  edge::http::Response resp;
};

// 每条连接的 Reactor 侧状态
struct ConnCtx {
  std::unique_ptr<Connection> conn;
  edge::http::Parser parser;
  uint64_t inflight_id = 0;  // 0 = 无在途
  bool paused = false;       // 输出积压超水位，暂停解析
};

}  // namespace

class Gateway {
 public:
  explicit Gateway(Config cfg) : cfg_(cfg) {}
  ~Gateway() { shutdown(); }

  bool init() {
    if (!loop_.init()) return false;

    // ---- 线程池 + 完成队列 ----
    // 完成队列先建：worker 一旦跑起来就可能用到它（虽然首个任务要等 Reactor 提交）
    if (!cfg_.inline_mode) {
      const size_t threads = cfg_.threads > 0 ? static_cast<size_t>(cfg_.threads)
                                              : edge::thread::ThreadPool::default_threads();
      cq_ = std::make_shared<edge::thread::CompletionQueue<Completion>>(
          static_cast<size_t>(cfg_.queue) + threads);
      if (!cq_->valid()) {
        std::fprintf(stderr, "[gateway] eventfd 创建失败: %s\n", std::strerror(errno));
        return false;
      }
      if (!pool_.start(threads, static_cast<size_t>(cfg_.queue))) {
        std::fprintf(stderr, "[gateway] 线程池启动失败\n");
        return false;
      }
      if (!loop_.add(cq_->event_fd(), EPOLLIN | EPOLLET, [this](uint32_t) { on_completion_ready(); })) {
        return false;
      }
      std::fprintf(stderr, "[gateway] 执行模式: pool（线程池 threads=%zu queue=%d，完成队列 capacity=%zu）\n",
                   threads, cfg_.queue, cq_->capacity());
    } else {
      // 对照实验：路由在 Reactor 线程内完成，没有队列、没有 eventfd、没有 503/1009 拒绝路径
      std::fprintf(stderr,
                   "[gateway] 执行模式: inline（Reactor 内直接 route，无线程池/完成队列；"
                   "--queue/--threads 不生效）\n");
    }
    std::fprintf(stderr, "[gateway] 发送模式: %s（%s）\n",
                 cfg_.send_mode == Connection::SendMode::Writev ? "writev" : "two-send",
                 cfg_.send_mode == Connection::SendMode::Writev
                     ? "头+体 1 次 writev"
                     : "头、体各 1 次 send —— 基线对照");

    // ---- 共享内存（可选）----
    if (cfg_.use_shm) {
      if (ring_.open(cfg_.shm)) {
        shm_ok_ = true;
        std::fprintf(stderr, "[gateway] 已挂载队列 %s（capacity=%u）\n", cfg_.shm.c_str(),
                     ring_.capacity());
      } else {
        std::fprintf(stderr, "[gateway] 挂载队列 %s 失败：%s（/api/latest 将返回 1001）\n",
                     cfg_.shm.c_str(), ring_.last_error().c_str());
      }
    } else {
      std::fprintf(stderr, "[gateway] 已禁用共享内存（--no-shm）\n");
    }

    // ---- 监听 socket ----
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
      std::fprintf(stderr, "[gateway] socket: %s\n", std::strerror(errno));
      return false;
    }
    int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(cfg_.port));
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      std::fprintf(stderr, "[gateway] bind %d: %s\n", cfg_.port, std::strerror(errno));
      return false;
    }
    if (::listen(listen_fd_, cfg_.backlog) != 0) {
      std::fprintf(stderr, "[gateway] listen: %s\n", std::strerror(errno));
      return false;
    }
    if (!loop_.add(listen_fd_, EPOLLIN | EPOLLET, [this](uint32_t) { do_accept(); })) return false;

    // ---- timerfd ----
    timer_fd_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timer_fd_ < 0) {
      std::fprintf(stderr, "[gateway] timerfd_create: %s\n", std::strerror(errno));
      return false;
    }
    itimerspec its{};
    its.it_interval.tv_sec = 1;
    its.it_value.tv_sec = 1;
    if (::timerfd_settime(timer_fd_, 0, &its, nullptr) != 0) {
      std::fprintf(stderr, "[gateway] timerfd_settime: %s\n", std::strerror(errno));
      return false;
    }
    if (!loop_.add(timer_fd_, EPOLLIN | EPOLLET, [this](uint32_t) { on_tick(); })) return false;

    // ---- signalfd ----
    sigset_t mask;
    ::sigemptyset(&mask);
    ::sigaddset(&mask, SIGINT);
    ::sigaddset(&mask, SIGTERM);
    ::sigaddset(&mask, SIGPIPE);
    sig_fd_ = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sig_fd_ < 0) {
      std::fprintf(stderr, "[gateway] signalfd: %s\n", std::strerror(errno));
      return false;
    }
    if (!loop_.add(sig_fd_, EPOLLIN, [this](uint32_t) { on_signal(); })) return false;

    // 每轮 epoll_wait 之后：收尸 → 恢复被背压暂停的连接 → 打点
    loop_.set_iteration_hook([this] {
      drain_closed();
      resume_paused();
      maybe_print_stats();
    });
    return true;
  }

  int run() {
    std::fprintf(stderr, "[gateway] 监听 0.0.0.0:%d（backlog=%d idle=%dms），Ctrl+C 退出\n",
                 cfg_.port, cfg_.backlog, cfg_.idle_ms);
    start_ms_ = now_ms();
    loop_.run();
    std::fprintf(stderr, "[gateway] 主循环退出，用时 %lld ms\n", now_ms() - start_ms_);
    shutdown();
    print_stats(true);
    return 0;
  }

 private:
  // ---------------- 连接 ----------------
  void do_accept() {
    for (;;) {
      sockaddr_in peer{};
      socklen_t plen = sizeof(peer);
      const int cfd = ::accept4(listen_fd_, reinterpret_cast<sockaddr*>(&peer), &plen,
                                SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (cfd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        if (errno == EINTR) continue;
        if (errno == EMFILE || errno == ENFILE) {
          std::fprintf(stderr, "[gateway] fd 耗尽，暂停 accept\n");
          break;
        }
        std::fprintf(stderr, "[gateway] accept4: %s\n", std::strerror(errno));
        break;
      }
      int one = 1;
      ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
      if (cfg_.sndbuf > 0) {
        // 压测/背压实验用：把内核发送缓冲压小，逼出应用层输出积压
        ::setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &cfg_.sndbuf, sizeof(cfg_.sndbuf));
      }

      const uint64_t id = next_id_++;
      auto conn = std::make_unique<Connection>(loop_, cfd, id);
      conn->set_send_mode(cfg_.send_mode);
      conn->on_data = [this](Connection& c) { on_readable(c); };
      conn->on_closed = [this](uint64_t cid) { pending_close_.push_back(cid); };
      Connection* raw = conn.get();
      if (!loop_.add(cfd, EPOLLIN | EPOLLET | EPOLLRDHUP,
                     [raw](uint32_t ev) { raw->on_event(ev); })) {
        continue;
      }
      ConnCtx slot;
      slot.conn = std::move(conn);
      conns_.emplace(id, std::move(slot));
      ++stats_.accepted;
    }
  }

  void on_readable(Connection& c) {
    auto it = conns_.find(c.id());
    if (it == conns_.end()) return;
    pump(it->second);
  }

  // 解析 + 投递：一个 TCP 段里可能有多个请求，但每连接同时只允许一个在途
  void pump(ConnCtx& ctx) {
    Connection& c = *ctx.conn;
    // 之前 pause 只置了个标志，pump 并不看它，全靠 pending_out 再判一次挡住。
    // 既然有标志就让它生效，逻辑上更直白。
    if (ctx.paused) return;

    for (;;) {
      if (c.closed()) return;
      if (ctx.inflight_id != 0) return;  // 上一个请求还没回，先别再解析（保序）
      if (c.pending_out() >= kOutHighWater) {
        pause(ctx);
        return;
      }

      // 暂停只挡住解析，挡不住 Connection 继续 recv 进 in_buf。给个硬上限，
      // 免得慢客户端用流水线请求把内存顶上去。
      if (c.in_buf.size() > Connection::kMaxInBuf) {
        ++stats_.bad_requests;
        send_response(c, edge::http::Response::error(413, 1005, "in_buf overflow"));
        c.close_now();
        return;
      }

      const size_t before = c.in_buf.size();
      const auto r = ctx.parser.feed(c.in_buf);
      stats_.bytes_in += before - c.in_buf.size();

      if (r == edge::http::Parser::Result::NeedMore) return;

      if (r == edge::http::Parser::Result::Error) {
        ++stats_.bad_requests;
        auto resp = edge::http::Response::error(ctx.parser.error_status(),
                                               ctx.parser.error_code(), ctx.parser.error_msg());
        send_response(c, resp);
        c.close_now();
        return;
      }

      if (cfg_.inline_mode) {
        dispatch_inline(ctx);  // 同步路由；下一轮循环顶部继续处理同连接的后续请求
      } else {
        dispatch(ctx);
      }
    }
  }

  // --inline：Reactor 内直接路由并发送，不经过线程池/完成队列。
  // 对外语义与 pool 版一致（保序、keep-alive、背压滞回），差别只在「在哪算」；
  // 因为少了队列，也就没有 503/1009 这条拒绝路径。
  void dispatch_inline(ConnCtx& ctx) {
    Connection& c = *ctx.conn;
    const edge::http::Request req = ctx.parser.request();
    ctx.parser.reset();
    // 与 pool 版同序：先拍快照，再让 requests 自增（/api/stats 不含本次）
    const edge::http::Snapshot snap = make_snapshot();
    ++stats_.requests;
    edge::http::Response resp = edge::http::route(req, snap);
    resp.keep_alive = resp.keep_alive && req.keep_alive;
    if (!send_response(c, resp)) return;
    if (!resp.keep_alive) c.close_now();
  }

  // 把一个已解析完的请求交给线程池；工作线程只看到 Request + Snapshot 的值
  void dispatch(ConnCtx& ctx) {
    Connection& c = *ctx.conn;
    edge::http::Request req_copy = ctx.parser.request();  // 值拷贝，工作线程独占
    ctx.parser.reset();

    const uint64_t cid = c.id();
    const uint64_t rid = ++req_seq_;
    // 快照必须在 Reactor 侧拍：工作线程不允许读共享内存/连接表
    edge::http::Snapshot snap = make_snapshot();
    ++stats_.requests;

    // 这里**只捕获完成队列的 shared_ptr，不捕获 this**。stop() 超时会对 worker
    // 做 detach，之后 Gateway 可能已经析构——闭包里任何 this-> 都是 use-after-free。
    // 完成队列在 shutdown 第一步就 close()，detach 残留的任务 push 会拿到 false，
    // 只是把结果丢掉，不会阻塞也不会碰已释放的成员。
    std::shared_ptr<edge::thread::CompletionQueue<Completion>> cq = cq_;
    auto task = [cq, cid, rid, req = std::move(req_copy), snap]() mutable {
      edge::http::Response resp;
      try {
        resp = edge::http::route(req, snap);
        resp.keep_alive = resp.keep_alive && req.keep_alive;
      } catch (...) {
        // 路由/序列化里抛了（分配失败等）：回 500 并关连接，别让这条请求
        // 一直挂在 inflight 上等到空闲超时。线程池那层还有一道兜底计数。
        resp = edge::http::Response::error(500, 1000, "internal error");
        resp.keep_alive = false;
      }
      if (!cq->push(Completion{cid, rid, std::move(resp)})) {
        // 队列已关闭（正在停机）：结果直接丢弃，worker 不阻塞
      }
    };

    if (!pool_.submit(std::move(task))) {
      // 队列满：拒绝而不是排队；立刻回 503 并关连接，内存不涨
      ++stats_.overload_503;
      send_response(c, edge::http::Response::error(503, 1009, "server busy"));
      c.close_now();
      return;
    }

    ctx.inflight_id = rid;
    ++stats_.inflight;
  }

  // ---------------- 完成回投 ----------------
  void on_completion_ready() {
    cq_->consume_event();
    batch_.clear();
    cq_->drain(batch_);
    for (auto& cm : batch_) handle_completion(std::move(cm));
    batch_.clear();
  }

  void handle_completion(Completion&& cm) {
    auto it = conns_.find(cm.conn_id);
    if (it == conns_.end()) {
      ++stats_.orphan_completions;  // 连接在任务执行期间被关/超时
      return;
    }
    ConnCtx& ctx = it->second;
    if (ctx.inflight_id != cm.req_id) {
      ++stats_.stale_completions;  // 每连接单在途，正常恒为 0
      return;
    }
    ctx.inflight_id = 0;
    if (stats_.inflight > 0) --stats_.inflight;

    Connection& c = *ctx.conn;
    if (c.closed()) return;

    const bool keep = cm.resp.keep_alive;
    if (!send_response(c, cm.resp)) return;
    if (!keep) {
      c.close_now();
      return;
    }
    if (c.pending_out() >= kOutHighWater) {
      pause(ctx);
      return;
    }
    pump(ctx);  // 继续处理同一连接里排队的下一个请求
  }

  // ---------------- 背压 ----------------
  void pause(ConnCtx& ctx) {
    if (ctx.paused) return;
    ctx.paused = true;
    paused_ids_.insert(ctx.conn->id());
    ++stats_.pause_events;
  }

  // 输出积压降到低水位以下 → 恢复解析。放在迭代钩子里，不依赖「客户端再来数据」。
  void resume_paused() {
    if (paused_ids_.empty()) return;
    ready_buf_.clear();
    for (uint64_t id : paused_ids_) {
      auto it = conns_.find(id);
      if (it == conns_.end() || it->second.conn->closed()) {
        ready_buf_.push_back(id);
        continue;
      }
      if (it->second.conn->pending_out() <= kOutLowWater) ready_buf_.push_back(id);
    }
    for (uint64_t id : ready_buf_) {
      paused_ids_.erase(id);
      auto it = conns_.find(id);
      if (it == conns_.end()) continue;
      ConnCtx& ctx = it->second;
      if (ctx.conn->closed()) continue;
      ctx.paused = false;
      ++stats_.resume_events;
      pump(ctx);
    }
  }

  // ---------------- 发送 ----------------
  bool send_response(Connection& c, const edge::http::Response& resp) {
    if (c.closed()) return false;
    const std::string head = resp.header_block();
    iovec iov[2];
    iov[0].iov_base = const_cast<char*>(head.data());
    iov[0].iov_len = head.size();
    iov[1].iov_base = const_cast<char*>(resp.body.data());
    iov[1].iov_len = resp.body.size();
    ++stats_.responses;
    const bool ok = c.send_iovec(iov, 2);
    if (c.pending_out() > stats_.out_backlog_peak) stats_.out_backlog_peak = c.pending_out();
    return ok;
  }

  // ---------------- 定时与信号 ----------------
  void on_tick() {
    uint64_t expirations = 0;
    while (::read(timer_fd_, &expirations, sizeof(expirations)) == sizeof(expirations)) {
    }
    // do_accept 撞上 EMFILE 会提前 break，而 ET 不会因为「队列里还有连接」再报一次可读，
    // 新连接可能一直挂着。每秒兜底重试一次，代价只是一次 accept4 拿到 EAGAIN。
    do_accept();
    // 生产者重启会把同名 shm 换掉（unlink + O_EXCL 重建），旧映射从此收不到新数据。
    // 不检测的话 /api/latest 会静默停在旧值上，看上去一切正常。这里每秒看一次 inode，
    // 变了就重挂；重挂失败只记日志，不退出（生产中会等下一次 tick 继续试）。
    if (shm_ok_ && ring_.instance_changed()) {
      std::fprintf(stderr, "[gateway] 共享内存实例已更换（生产者重启？），重新挂载 ...\n");
      ring_.close();
      shm_ok_ = false;
    }
    if (!shm_ok_ && cfg_.use_shm) {
      if (ring_.open(cfg_.shm)) {
        shm_ok_ = true;
        std::fprintf(stderr, "[gateway] 重挂成功：capacity=%u\n", ring_.capacity());
      }
    }
    drain_shm();
    for (auto& kv : conns_) {
      Connection& c = *kv.second.conn;
      if (!c.closed() && c.idle_ms() >= cfg_.idle_ms) c.close_now();
    }
    drain_closed();
  }

  void on_signal() {
    signalfd_siginfo si{};
    for (;;) {
      const ssize_t n = ::read(sig_fd_, &si, sizeof(si));
      if (n != static_cast<ssize_t>(sizeof(si))) break;
      if (si.ssi_signo == SIGPIPE) continue;
      std::fprintf(stderr, "[gateway] 收到信号 %u，优雅退出\n", si.ssi_signo);
      loop_.stop();
    }
  }

  void drain_closed() {
    if (pending_close_.empty()) return;
    for (uint64_t id : pending_close_) {
      auto it = conns_.find(id);
      if (it != conns_.end()) {
        if (it->second.inflight_id != 0 && stats_.inflight > 0) --stats_.inflight;
        conns_.erase(it);
        ++stats_.closed;
      }
      paused_ids_.erase(id);
    }
    pending_close_.clear();
  }

  // ---------------- 数据源 ----------------
  void drain_shm() {
    if (!shm_ok_) return;
    // 先看索引差：没有新帧就直接返回，不碰内核信号量。
    // pop(s, 0) 走的是 sem_timedwait（timeout=0），即使立即超时也要取信号量锁，
    // 并与生产者每秒 200 次的 sem_post 争用同一把锁——实测「每请求调一次」
    // 把全链路吞吐从 5.7k 压到 2.4k（p50 23ms -> 53ms）。预检只读两个 atomic。
    if (ring_.pending() == 0) return;
    edge::ipc::Sample s;
    while (ring_.pop(s, 0)) {  // 非阻塞：把积压全部排空，只留最后一条
      if (s.len != edge::kDataPayloadLen) {
        ++stats_.payload_err;  // 畸形载荷不更新快照
        continue;
      }
      latest_.has = true;
      ++stats_.samples_ok;
      latest_.seq = s.seq;
      latest_.ts_ms = s.ts_mono_ns / 1000000ULL;
      latest_.ax = static_cast<int16_t>(edge::read_le16(&s.payload[edge::kDataOffAx]));
      latest_.ay = static_cast<int16_t>(edge::read_le16(&s.payload[edge::kDataOffAy]));
      latest_.az = static_cast<int16_t>(edge::read_le16(&s.payload[edge::kDataOffAz]));
      latest_.heart_rate = s.payload[edge::kDataOffHeartRate];
      latest_.spo2 = s.payload[edge::kDataOffSpo2];
    }
  }

  // Reactor 侧拍快照：全整数，拷贝给 worker 无竞争
  edge::http::Snapshot make_snapshot() {
    drain_shm();
    edge::http::Snapshot snap;
    snap.uptime_s = static_cast<uint64_t>((now_ms() - start_ms_) / 1000);

    if (latest_.has) {
      snap.latest.has = true;
      snap.latest.seq = latest_.seq;
      snap.latest.ax = latest_.ax;
      snap.latest.ay = latest_.ay;
      snap.latest.az = latest_.az;
      snap.latest.heart_rate = latest_.heart_rate;
      snap.latest.spo2 = latest_.spo2;
      const long long age = now_ms() - static_cast<long long>(latest_.ts_ms);
      snap.latest.age_ms = age < 0 ? 0 : age;
    }

    edge::http::StatsRow& st = snap.stats;
    st.frames_ok = stats_.samples_ok;
    st.payload_err = stats_.payload_err;
    st.dropped = shm_ok_ ? ring_.dropped() : 0;
    st.queue_pending = shm_ok_ ? ring_.pending() : 0;
    st.queue_capacity = ring_.capacity();
    st.requests = stats_.requests;
    st.bad_requests = stats_.bad_requests;
    st.active_conns = conns_.size();
    st.pool_queue = pool_.queue_depth();
    st.pool_busy = pool_.busy();
    st.pool_executed = pool_.executed();
    st.pool_rejected = pool_.rejected();
    st.inflight = stats_.inflight;
    st.paused_conns = paused_ids_.size();
    st.out_backlog_peak = stats_.out_backlog_peak;
    st.uptime_s = snap.uptime_s;
    return snap;
  }

  // ---------------- 统计输出 ----------------
  void maybe_print_stats() {
    const long long t = now_ms();
    if (t - last_stats_ms_ < cfg_.stats_ms) return;
    last_stats_ms_ = t;
    print_stats(false);
  }

  void print_stats(bool final) {
    std::printf(
        "[gateway]%s active=%zu accepted=%llu closed=%llu requests=%llu bad=%llu "
        "payload_err=%llu seq=%llu dropped=%llu fds=%zu inflight=%llu pool_q=%zu "
        "pool_busy=%zu pool_rej=%llu paused=%zu out_peak=%zu backpressure=%llu/%llu\n",
        final ? "(final)" : "", conns_.size(),
        static_cast<unsigned long long>(stats_.accepted),
        static_cast<unsigned long long>(stats_.closed),
        static_cast<unsigned long long>(stats_.requests),
        static_cast<unsigned long long>(stats_.bad_requests),
        static_cast<unsigned long long>(stats_.payload_err),
        static_cast<unsigned long long>(latest_.seq),
        static_cast<unsigned long long>(shm_ok_ ? ring_.dropped() : 0), count_open_fds(),
        static_cast<unsigned long long>(stats_.inflight), pool_.queue_depth(), pool_.busy(),
        static_cast<unsigned long long>(pool_.rejected()), paused_ids_.size(),
        stats_.out_backlog_peak, static_cast<unsigned long long>(stats_.pause_events),
        static_cast<unsigned long long>(stats_.resume_events));
    std::fflush(stdout);
  }

  // ---------------- 退出 ----------------
  void shutdown() {
    if (stopping_) return;
    stopping_ = true;

    // 1. 先停止接受新请求
    if (listen_fd_ >= 0) {
      loop_.del(listen_fd_);
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
    if (timer_fd_ >= 0) {
      loop_.del(timer_fd_);
      ::close(timer_fd_);
      timer_fd_ = -1;
    }
    if (sig_fd_ >= 0) {
      loop_.del(sig_fd_);
      ::close(sig_fd_);
      sig_fd_ = -1;
    }
    if (cq_) {
      loop_.del(cq_->event_fd());
      // 2. 关闭完成队列：worker 排空队列期间产出的结果直接丢弃，不会阻塞在满队列上
      cq_->close();
    }

    // 3. 线程池限时退出（排空已入队的任务）
    if (pool_.started()) {
      const long long t0 = now_ms();
      pool_.stop(cfg_.shutdown_ms);
      std::fprintf(stderr,
                   "[gateway] 线程池停止：threads=%zu executed=%llu failed=%llu rejected=%llu "
                   "clean=%d abandoned=%zu 用时 %lld ms\n",
                   pool_.thread_count(), static_cast<unsigned long long>(pool_.executed()),
                   static_cast<unsigned long long>(pool_.failed()),
                   static_cast<unsigned long long>(pool_.rejected()), pool_.exited_clean() ? 1 : 0,
                   pool_.abandoned(), now_ms() - t0);
    }

    // 4. 丢掉停机期间残留的完成项，再关连接
    if (cq_) {
      batch_.clear();
      cq_->drain(batch_);
      batch_.clear();
    }
    for (auto& kv : conns_) kv.second.conn->close_now();
    conns_.clear();
    paused_ids_.clear();
    pending_close_.clear();

    if (shm_ok_) {
      ring_.close();
      shm_ok_ = false;
    }
  }

  Config cfg_;
  EventLoop loop_;
  int listen_fd_ = -1;
  int timer_fd_ = -1;
  int sig_fd_ = -1;
  bool stopping_ = false;
  uint64_t next_id_ = 1;
  uint64_t req_seq_ = 0;

  std::unordered_map<uint64_t, ConnCtx> conns_;
  std::unordered_set<uint64_t> paused_ids_;
  std::vector<uint64_t> ready_buf_;   // resume_paused() 复用，省掉每轮迭代的堆分配
  std::vector<uint64_t> pending_close_;
  std::vector<Completion> batch_;

  edge::thread::ThreadPool pool_;
  // shared_ptr 而不是 unique_ptr：任务闭包需要按值持有一份，见 dispatch() 的注释。
  std::shared_ptr<edge::thread::CompletionQueue<Completion>> cq_;

  edge::ipc::ShmRing ring_;
  bool shm_ok_ = false;
  Latest latest_;
  Stats stats_;
  long long start_ms_ = 0;
  long long last_stats_ms_ = 0;
};

int main(int argc, char** argv) {
  Config cfg;
  if (!parse_args(argc, argv, cfg)) {
    usage(argv[0]);
    return 1;
  }

  sigset_t mask;
  ::sigemptyset(&mask);
  ::sigaddset(&mask, SIGINT);
  ::sigaddset(&mask, SIGTERM);
  ::sigaddset(&mask, SIGPIPE);
  if (::pthread_sigmask(SIG_BLOCK, &mask, nullptr) != 0) {
    std::fprintf(stderr, "[gateway] pthread_sigmask 失败\n");
    return 1;
  }

  Gateway gw(cfg);
  if (!gw.init()) return 1;
  return gw.run();
}
