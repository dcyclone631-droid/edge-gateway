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
void count_responses(Conn& c, bool latency, std::vector<unsigned>& rtts) {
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
      rtts.push_back(static_cast<unsigned>(dt > 0 ? dt : 0));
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
               "      [--seconds 6] [--path /api/stats] [--latency] [--rcvbuf 0]\n",
               prog);
}

// 最近秩（nearest-rank）分位：sorted 已升序，p ∈ (0,100]
unsigned percentile(const std::vector<unsigned>& sorted, double p) {
  if (sorted.empty()) return 0;
  size_t k = static_cast<size_t>(p / 100.0 * static_cast<double>(sorted.size()));
  if (k >= sorted.size()) k = sorted.size() - 1;
  return sorted[k];
}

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
  std::vector<unsigned> rtts;
  if (latency) rtts.reserve(1u << 20);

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
            count_responses(c, latency, rtts);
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
    std::sort(rtts.begin(), rtts.end());
    const double avg = rtts.empty() ? 0.0 : static_cast<double>(
        std::accumulate(rtts.begin(), rtts.end(), 0ULL)) / static_cast<double>(rtts.size());
    std::printf("lat_us n=%zu avg=%.0f p50=%u p95=%u p99=%u p999=%u max=%u\n", rtts.size(), avg,
                percentile(rtts, 50), percentile(rtts, 95), percentile(rtts, 99),
                percentile(rtts, 99.9), rtts.empty() ? 0u : rtts.back());
  }

#ifdef _WIN32
  WSACleanup();
#endif
  if (other > 0 || done != sent) return 1;
  return 0;
}
