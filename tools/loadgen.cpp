// tools/loadgen.cpp —— 单线程压测客户端（Linux epoll / Windows WSAPoll 两套就绪通知，逻辑共享）
//
// 为什么自己写：这台 VM 装不了 wrk（无 snap、sudo 要密码），而 Python 客户端受 GIL 限制
// 只有 ~2k QPS，压不出网关的真实上限。这个客户端单线程跑事件循环，本机回环能到几万 QPS。
//
// 口径：
//   * 每条连接维持 --pipeline 个在途请求，收一个补一个（流水线，闭环）
//   * 只认响应状态行 "HTTP/1.1 XXX"（响应体是 JSON，不会出现这个词），顺便统计非 200 数
//   * QPS = 完成响应数 / (最后一次响应 - 首次发送)，不含建连时间
//   * --latency：每连接维护「已发请求时刻」FIFO（与响应顺序一一对应，HTTP/1.1 单连接有序），
//     收到响应**状态行**时出队算 RTT。因此量到的是「入发送缓冲 → 收到响应头首字节」，
//     不含响应体传输；同一次 recv 里成串到达的多个响应共用一个时间戳（会略微高估）。
//     要「无排队干扰」的延迟就配 --pipeline 1（闭环，每条连接同一时刻只有 1 个在途）。
//
// 用法：
//   ./build/loadgen --port 18097 --conns 16 --pipeline 8 --seconds 6
//   ./build/loadgen --host 192.168.174.128 --port 18097 --conns 64 --pipeline 1 --seconds 6 --latency
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <deque>
#include <numeric>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef FD_SETSIZE
#define FD_SETSIZE 1024  // 默认 64，容不下 128 连接
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_len_t = int;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
using socket_len_t = socklen_t;
#endif

namespace {

#ifdef _WIN32
constexpr int kNoSigPipe = 0;  // Windows 没有 SIGPIPE
#else
constexpr int kNoSigPipe = MSG_NOSIGNAL;
#endif

bool would_block() {
#ifdef _WIN32
  return WSAGetLastError() == WSAEWOULDBLOCK;
#else
  return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

bool in_progress() {
#ifdef _WIN32
  return WSAGetLastError() == WSAEWOULDBLOCK;
#else
  return errno == EINPROGRESS;
#endif
}

void close_sock(int fd) {
#ifdef _WIN32
  ::closesocket(static_cast<SOCKET>(fd));
#else
  ::close(fd);
#endif
}

int last_error() {
#ifdef _WIN32
  return WSAGetLastError();
#else
  return errno;
#endif
}

struct Conn {
  int fd = -1;
  std::string rx;
  std::string tx;  // EAGAIN 时残留的待发字节
  std::deque<long long> pending_ts;  // --latency：每个已发出请求的打点时刻（µs）
  uint64_t sent = 0;
  uint64_t done = 0;
  uint64_t ok = 0;
  uint64_t other = 0;
  bool eof = false;
  bool want_out = false;
};

long long now_us() {
  using namespace std::chrono;
  return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

// 固定容量的蓄水池采样（reservoir sampling）。
// 为什么不用裸 vector：24 h × 2 万 QPS ≈ 17 亿个 RTT，每个 4 B 就是 6.9 GB，必 OOM。
// 蓄水池的好处是「内存固定 + 对全程无偏」——任何时刻的 RTT 都有同等机会进入样本，
// 所以最后算出来的 p99 仍然代表全程，而不是「只采了前 100 万条」。
struct Sampler {
  size_t cap = 1;
  uint64_t seen = 0;                 // 流过的样本总数（含被替换掉的）
  std::vector<unsigned> v;           // 实际保留的样本，最多 cap 个
  uint64_t rng = 0x9E3779B97F4A7C15ull;

  void init(size_t c) {
    cap = c ? c : 1;
    v.clear();
    v.reserve(cap < (1u << 22) ? cap : (1u << 22));  // 预留上限 400 万条 ≈ 16 MB
  }

  void add(unsigned x) {
    ++seen;
    if (v.size() < cap) {
      v.push_back(x);
      return;
    }
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    const uint64_t j = rng % seen;
    if (j < cap) v[static_cast<size_t>(j)] = x;
  }

  void sortv() { std::sort(v.begin(), v.end()); }

  // 调用前必须 sortv()。q 为百分位（99 表示 p99）。
  unsigned pct(double q) const {
    if (v.empty()) return 0;
    const double pos = q / 100.0 * static_cast<double>(v.size() - 1);
    size_t i = static_cast<size_t>(pos + 0.5);
    if (i >= v.size()) i = v.size() - 1;
    return v[i];
  }

  // 只清样本、保留已分配的容量：窗口统计每 60 s 复用一次，24 h 要重来 1440 次
  void reset_window() {
    seen = 0;
    v.clear();
  }
};

// 就绪事件：Linux 用 epoll(ET)，Windows 用 select()。上层循环只关心「哪个连接、可读/可写」。
struct Ready {
  int idx = 0;
  bool in = false;
  bool out = false;
  bool err = false;
};

class Waiter {
 public:
  bool init() {
#ifdef _WIN32
    return true;
#else
    epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
    return epfd_ >= 0;
#endif
  }

  bool add(int fd, int idx) {
#ifdef _WIN32
    (void)idx;
    fds_.push_back(static_cast<SOCKET>(fd));
    want_out_.push_back(false);
    return fds_.size() <= static_cast<size_t>(FD_SETSIZE);
#else
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u32 = static_cast<uint32_t>(idx);
    return ::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) == 0;
#endif
  }

  bool set_out(int fd, int idx, bool want) {
#ifdef _WIN32
    (void)fd;
    if (idx < 0 || idx >= static_cast<int>(want_out_.size())) return false;
    want_out_[static_cast<size_t>(idx)] = want;
    return true;
#else
    epoll_event ev{};
    ev.events = static_cast<uint32_t>(EPOLLIN) |
                (want ? static_cast<uint32_t>(EPOLLOUT) : static_cast<uint32_t>(0));
    ev.data.u32 = static_cast<uint32_t>(idx);
    return ::epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev) == 0;
#endif
  }

  // 返回就绪事件个数；ready 里是连接下标
  int wait(std::vector<Ready>& ready, int timeout_ms) {
    ready.clear();
#ifdef _WIN32
    fd_set rfds;
    fd_set wfds;
    FD_ZERO(&rfds);
    FD_ZERO(&wfds);
    for (size_t i = 0; i < fds_.size(); ++i) {
      FD_SET(fds_[i], &rfds);
      if (want_out_[i]) FD_SET(fds_[i], &wfds);
    }
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    const int n = ::select(0, &rfds, &wfds, nullptr, &tv);
    if (n <= 0) return n;
    for (size_t i = 0; i < fds_.size(); ++i) {
      const bool rd = FD_ISSET(fds_[i], &rfds) != 0;
      const bool wr = FD_ISSET(fds_[i], &wfds) != 0;
      if (!rd && !wr) continue;
      Ready r;
      r.idx = static_cast<int>(i);
      r.in = rd;
      r.out = wr;
      ready.push_back(r);
    }
    return static_cast<int>(ready.size());
#else
    epoll_event evs[256];
    const int n = ::epoll_wait(epfd_, evs, 256, timeout_ms);
    if (n <= 0) return n;
    for (int i = 0; i < n; ++i) {
      Ready r;
      r.idx = static_cast<int>(evs[i].data.u32);
      r.in = (evs[i].events & EPOLLIN) != 0;
      r.out = (evs[i].events & (EPOLLOUT | EPOLLERR | EPOLLHUP)) != 0;
      r.err = (evs[i].events & (EPOLLERR | EPOLLHUP)) != 0;
      ready.push_back(r);
    }
    return n;
#endif
  }

  void close_all() {
#ifdef _WIN32
    fds_.clear();
    want_out_.clear();
#else
    if (epfd_ >= 0) ::close(epfd_);
    epfd_ = -1;
#endif
  }

 private:
#ifdef _WIN32
  std::vector<SOCKET> fds_;
  std::vector<bool> want_out_;
#else
  int epfd_ = -1;
#endif
};

// 数出缓冲里完整的响应个数；把已处理的前缀丢掉，只留未解析的尾巴。
// --latency 时按到达顺序与 pending_ts FIFO 配对，得到每个请求的 RTT（µs）。
void count_responses(Conn& c, bool latency, Sampler* total, Sampler* win) {
  const char* kStart = "HTTP/1.1 ";
  const size_t kStartLen = 9;
  size_t pos = 0;
  size_t last = 0;
  for (;;) {
    pos = c.rx.find(kStart, pos);
    if (pos == std::string::npos) break;
    if (c.rx.size() < pos + kStartLen + 3) break;  // 状态码还没收全，下一轮再数
    const int code = std::atoi(c.rx.c_str() + pos + kStartLen);
    if (code == 200) {
      ++c.ok;
    } else {
      ++c.other;
    }
    ++c.done;
    if (latency && !c.pending_ts.empty()) {
      const long long dt = now_us() - c.pending_ts.front();
      c.pending_ts.pop_front();
      const unsigned rtt = static_cast<unsigned>(dt > 0 ? dt : 0);
      if (total) total->add(rtt);
      if (win) win->add(rtt);
    }
    pos += kStartLen;
    last = pos;
  }
  if (last > 0) c.rx.erase(0, last);
}

bool flush_tx(Conn& c) {
  while (!c.tx.empty()) {
    const int n = static_cast<int>(::send(static_cast<int>(c.fd), c.tx.data(),
                                          static_cast<int>(c.tx.size()), kNoSigPipe));
    if (n > 0) {
      c.tx.erase(0, static_cast<size_t>(n));
      continue;
    }
    if (n < 0 && would_block()) return true;  // 等可写
    if (n < 0 && last_error() == EINTR) continue;
    c.eof = true;
    return false;
  }
  return true;
}

// IPv4 字面量解析：MinGW 8.1 的 ws2tcpip.h 没有 inet_pton，用 inet_addr 兜底
bool parse_ipv4(const std::string& host, in_addr& out) {
#ifdef _WIN32
  out.s_addr = ::inet_addr(host.c_str());
  return out.s_addr != INADDR_NONE;
#else
  return ::inet_pton(AF_INET, host.c_str(), &out) == 1;
#endif
}

void usage(const char* prog) {
  std::fprintf(stderr,
               "用法: %s [--host 127.0.0.1] [--port 18097] [--conns 16] [--pipeline 8]\n"
               "      [--seconds 6] [--path /api/stats] [--latency] [--rcvbuf 0]\n"
               "      [--rtt-cap 1000000] [--progress 0]\n"
               "  长跑：--rtt-cap 限制 RTT 内存（蓄水池），--progress 60 每 60 s 打一行窗口统计\n",
               prog);
}

// 分位计算统一走 Sampler::pct（最近秩，与原来的 percentile 同算法），这里不再单独保留。
}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
  WSADATA wsa{};
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    std::fprintf(stderr, "WSAStartup 失败\n");
    return 1;
  }
#endif

  int port = 18097;
  int nconn = 16;
  int pipeline = 8;
  double seconds = 6.0;
  std::string path = "/api/stats";
  std::string host = "127.0.0.1";
  int rcvbuf = 0;  // >0 时放大客户端接收缓冲：窗口太小会把自己变成瓶颈（现象是延迟 100ms+ 抖动）
  bool latency = false;
  // 长跑（24 h）专用的两个参数：
  //   --rtt-cap   RTT 蓄水池容量（默认 100 万 = 4 MB）。不设上限的话 24 h 要 6.9 GB。
  //   --progress  每 N 秒打一行窗口统计（默认 0 = 不打，只在结束时汇总）。
  int rtt_cap = 1000000;
  int progress_s = 0;

  for (int i = 1; i < argc; ++i) {
    const bool has_next = (i + 1 < argc);
    if (std::strcmp(argv[i], "--port") == 0 && has_next) {
      port = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--host") == 0 && has_next) {
      host = argv[++i];
    } else if (std::strcmp(argv[i], "--conns") == 0 && has_next) {
      nconn = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--pipeline") == 0 && has_next) {
      pipeline = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--seconds") == 0 && has_next) {
      seconds = std::atof(argv[++i]);
    } else if (std::strcmp(argv[i], "--path") == 0 && has_next) {
      path = argv[++i];
    } else if (std::strcmp(argv[i], "--rcvbuf") == 0 && has_next) {
      rcvbuf = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--latency") == 0) {
      latency = true;
    } else if (std::strcmp(argv[i], "--rtt-cap") == 0 && has_next) {
      rtt_cap = std::atoi(argv[++i]);
      if (rtt_cap < 1000) rtt_cap = 1000;  // 太小分位就没意义了
    } else if (std::strcmp(argv[i], "--progress") == 0 && has_next) {
      progress_s = std::atoi(argv[++i]);
    } else {
      usage(argv[0]);
      return 2;
    }
  }
  if (nconn <= 0 || pipeline <= 0 || seconds <= 0) {
    usage(argv[0]);
    return 2;
  }

  const std::string req = "GET " + path + " HTTP/1.1\r\nHost: loadgen\r\n\r\n";
  Waiter waiter;
  if (!waiter.init()) {
    std::fprintf(stderr, "事件循环初始化失败\n");
    return 1;
  }

  std::vector<Conn> conns(static_cast<size_t>(nconn));
  for (int i = 0; i < nconn; ++i) {
    Conn& c = conns[static_cast<size_t>(i)];
#ifdef _WIN32
    c.fd = static_cast<int>(::socket(AF_INET, SOCK_STREAM, 0));
    if (c.fd < 0) {
      std::fprintf(stderr, "socket: %d\n", last_error());
      return 1;
    }
    u_long nb = 1;
    ::ioctlsocket(static_cast<SOCKET>(c.fd), FIONBIO, &nb);
#else
    c.fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (c.fd < 0) {
      std::perror("socket");
      return 1;
    }
#endif
    int one = 1;
    ::setsockopt(static_cast<int>(c.fd), IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<const char*>(&one), sizeof(one));
    if (rcvbuf > 0) {
      ::setsockopt(static_cast<int>(c.fd), SOL_SOCKET, SO_RCVBUF,
                   reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (!parse_ipv4(host, addr.sin_addr)) {
      std::fprintf(stderr, "非法地址: %s\n", host.c_str());
      return 1;
    }
    if (::connect(static_cast<int>(c.fd), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 &&
        !in_progress()) {
      std::fprintf(stderr, "connect %s:%d 失败: %d\n", host.c_str(), port, last_error());
      return 1;
    }
    if (!waiter.add(c.fd, i)) {
      std::fprintf(stderr, "注册连接失败\n");
      return 1;
    }
  }

  const long long t_start = now_us();
  const long long deadline = t_start + static_cast<long long>(seconds * 1e6);
  long long t_end = 0;
  bool finished = false;
  std::vector<Ready> ready;
  Sampler total, win;
  if (latency) {
    total.init(static_cast<size_t>(rtt_cap));
    // 窗口采样只要分位精度：60 s 内 20 万样本足够 p99 稳定，且每次窗口只需排 20 万条
    win.init(std::min<size_t>(static_cast<size_t>(rtt_cap), 200000));
  }
  long long win_start = t_start;
  uint64_t win_done_base = 0;

  for (;;) {
    const int n = waiter.wait(ready, 50);
    if (n < 0) {
#ifdef _WIN32
      if (last_error() == WSAEINTR) continue;
#else
      if (errno == EINTR) continue;
#endif
      std::fprintf(stderr, "事件循环失败: %d\n", last_error());
      break;
    }
    for (const Ready& r : ready) {
      Conn& c = conns[static_cast<size_t>(r.idx)];
      if (r.out && !c.tx.empty()) {
        flush_tx(c);
        if (c.tx.empty() && c.want_out) {
          c.want_out = false;
          waiter.set_out(c.fd, r.idx, false);
        }
      }
      if (r.in) {
        char buf[65536];
        for (;;) {
          const int got = static_cast<int>(::recv(static_cast<int>(c.fd), buf, sizeof(buf), 0));
          if (got > 0) {
            c.rx.append(buf, static_cast<size_t>(got));
            count_responses(c, latency, &total, progress_s > 0 ? &win : nullptr);
            continue;
          }
          if (got == 0) {
            c.eof = true;
            break;
          }
          if (would_block()) break;
          if (last_error() == EINTR) continue;
          c.eof = true;
          break;
        }
      } else if (r.err) {
        c.eof = true;
      }
    }

    const long long t = now_us();

    // 周期进度：24 h 只靠最后一行输出等于「中途全黑」——挂了不知道何时挂、劣化不知从第几小时开始。
    // 每窗口一行（建议 60 s），窗口内单独算 qps 与分位，画曲线/定位拐点都靠它。
    if (progress_s > 0 && t - win_start >= static_cast<long long>(progress_s) * 1000000LL) {
      uint64_t done_now = 0, ok_now = 0, other_now = 0;
      for (const auto& c : conns) {
        done_now += c.done;
        ok_now += c.ok;
        other_now += c.other;
      }
      const double secs = static_cast<double>(t - win_start) / 1e6;
      const double wqps = secs > 0 ? static_cast<double>(done_now - win_done_base) / secs : 0.0;
      std::printf("t=%.0fs win_qps=%.1f done=%llu ok=%llu other=%llu",
                  static_cast<double>(t - t_start) / 1e6, wqps,
                  static_cast<unsigned long long>(done_now),
                  static_cast<unsigned long long>(ok_now),
                  static_cast<unsigned long long>(other_now));
      if (latency) {
        win.sortv();
        std::printf(" win_p50=%u win_p99=%u win_max=%u", win.pct(50), win.pct(99),
                    win.v.empty() ? 0u : win.v.back());
      }
      std::printf("\n");
      std::fflush(stdout);
      win_start = t;
      win_done_base = done_now;
      win.reset_window();
    }

    if (!finished) {
      if (t >= deadline) {
        finished = true;
        t_end = t;
      } else {
        // 补满流水线
        for (size_t i = 0; i < conns.size(); ++i) {
          Conn& c = conns[i];
          if (c.eof) continue;
          bool added = false;
          while (c.sent - c.done < static_cast<uint64_t>(pipeline)) {
            c.tx += req;
            if (latency) c.pending_ts.push_back(now_us());
            ++c.sent;
            added = true;
          }
          if (added) {
            if (!flush_tx(c)) continue;
            const bool need = !c.tx.empty();
            if (need != c.want_out) {
              c.want_out = need;
              waiter.set_out(c.fd, static_cast<int>(i), need);
            }
          }
        }
      }
    } else {
      // 收尾：不再发新请求，等已发的都回来（最多 3 s）
      bool all_done = true;
      for (const auto& c : conns) {
        if (c.done < c.sent && !c.eof) all_done = false;
      }
      if (all_done || t - t_end > 3'000'000) break;
    }
  }

  uint64_t sent = 0;
  uint64_t done = 0;
  uint64_t ok = 0;
  uint64_t other = 0;
  int eofs = 0;
  for (auto& c : conns) {
    sent += c.sent;
    done += c.done;
    ok += c.ok;
    other += c.other;
    if (c.eof) ++eofs;
    close_sock(c.fd);
  }
  waiter.close_all();

  const double wall = static_cast<double>(t_end - t_start) / 1e6;
  std::printf("requests=%llu ok=%llu other=%llu sent=%llu eof=%d wall=%.3fs qps=%.1f\n",
              static_cast<unsigned long long>(done), static_cast<unsigned long long>(ok),
              static_cast<unsigned long long>(other), static_cast<unsigned long long>(sent), eofs,
              wall, wall > 0 ? static_cast<double>(done) / wall : 0.0);

  if (latency) {
    total.sortv();
    const double avg = total.v.empty() ? 0.0 : static_cast<double>(
        std::accumulate(total.v.begin(), total.v.end(), 0ULL)) / static_cast<double>(total.v.size());
    // n 是蓄水池实际保留的样本数，(of N) 是流过的总数：长跑时两者不等是正常的（这就是不 OOM 的原因）
    std::printf("lat_us n=%zu(of %llu) avg=%.0f p50=%u p95=%u p99=%u p999=%u max=%u\n",
                total.v.size(), static_cast<unsigned long long>(total.seen), avg,
                total.pct(50), total.pct(95), total.pct(99), total.pct(99.9),
                total.v.empty() ? 0u : total.v.back());
  }

#ifdef _WIN32
  WSACleanup();
#endif
  if (other > 0 || done != sent) return 1;
  return 0;
}
