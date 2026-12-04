#include "net/connection.h"

#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace edge {

namespace {

// writev() 没有 MSG_NOSIGNAL：对端已关闭时内核会发 SIGPIPE，默认处置是终止进程。
// 这里在首次建连接时把 SIGPIPE 置为忽略（幂等、进程级），让 EPIPE 只以 errno 的形式
// 出现在返回值里，交给上层按普通写错误处理。
void ensure_sigpipe_ignored() {
  static std::once_flag once;
  std::call_once(once, [] { ::signal(SIGPIPE, SIG_IGN); });
}

}  // namespace

long long Connection::now_ms() {
  using namespace std::chrono;
  return static_cast<long long>(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

Connection::Connection(EventLoop& loop, int fd, uint64_t id)
    : loop_(loop), fd_(fd), id_(id), last_active_(now_ms()) {
  ensure_sigpipe_ignored();
}

Connection::~Connection() {
  if (fd_ >= 0) {
    loop_.del(fd_);
    ::close(fd_);
    fd_ = -1;
  }
}

long long Connection::idle_ms() const { return now_ms() - last_active_; }

void Connection::close_now() {
  if (state_ == State::Closed) return;
  state_ = State::Closed;
  if (fd_ >= 0) {
    loop_.del(fd_);  // 先摘 epoll，之后同批次里该 fd 的事件会被安全跳过
    ::close(fd_);
    fd_ = -1;
  }
  if (on_closed) on_closed(id_);
}

bool Connection::fail(const char* why) {
  if (errno != 0) {
    std::fprintf(stderr, "[conn %llu] %s: %s\n", static_cast<unsigned long long>(id_), why,
                 std::strerror(errno));
  } else {
    std::fprintf(stderr, "[conn %llu] %s\n", static_cast<unsigned long long>(id_), why);
  }
  close_now();
  return false;
}

bool Connection::do_read() {
  char buf[kReadChunk];
  bool got_any = false;
  for (;;) {
    const ssize_t n = ::recv(fd_, buf, sizeof(buf), 0);
    if (n > 0) {
      got_any = true;
      in_buf.append(buf, static_cast<size_t>(n));
      last_active_ = now_ms();
      if (in_buf.size() > kMaxInBuf) return fail("输入缓冲超限");
      continue;
    }
    if (n == 0) {  // 对端关了写端：本批已读到的数据仍要交给上层，不能丢
      peer_eof_ = true;
      break;
    }
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) break;  // ET：读干净了
    return fail("recv");
  }
  if (got_any && on_data) on_data(*this);
  if (closed()) return false;
  if (peer_eof_ && pending_out() == 0) {
    close_now();  // 半关闭且没有待发响应：这一轮就可以收摊
    return false;
  }
  return true;
}

bool Connection::do_write() {
  while (sent_ < out_buf_.size()) {
    const ssize_t n = ::send(fd_, out_buf_.data() + sent_, out_buf_.size() - sent_,
                             MSG_NOSIGNAL);  // 不产生 SIGPIPE
    if (n > 0) {
      sent_ += static_cast<size_t>(n);
      last_active_ = now_ms();
      continue;
    }
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;  // 内核缓冲满，等 EPOLLOUT
      return fail("send");
    }
  }
  if (sent_ == out_buf_.size()) {
    out_buf_.clear();
    sent_ = 0;
    state_ = State::Reading;
  } else {
    state_ = State::Writing;
  }
  if (peer_eof_ && pending_out() == 0) {
    close_now();  // 对端半关闭：响应已经写完，可以关了
    return false;
  }
  update_interest();
  return !closed();
}

void Connection::update_interest() {
  if (fd_ < 0) return;
  uint32_t ev = EPOLLIN | EPOLLET | EPOLLRDHUP;
  if (peer_eof_) ev &= ~static_cast<uint32_t>(EPOLLIN);  // 对端已半关闭，再等 EPOLLIN 只会空转
  if (pending_out() > 0) ev |= EPOLLOUT;
  loop_.mod(fd_, ev);
}

bool Connection::send(const void* data, size_t n) {
  if (closed()) return false;
  if (n == 0) return true;
  out_buf_.append(static_cast<const char*>(data), n);
  return do_write();
}

bool Connection::send_iovec(const iovec* iov, int cnt) {
  if (closed()) return false;
  size_t total = 0;
  for (int i = 0; i < cnt; ++i) total += iov[i].iov_len;
  if (total == 0) return true;

  // 基线模式：头、体各一次 send → 2 个系统调用 + 2 次用户态拷贝。
  // 顺序仍然正确：第二次 send 若遇到部分写，会追加到第一次留下的积压之后。
  if (send_mode_ == SendMode::TwoSend) {
    for (int i = 0; i < cnt; ++i) {
      if (!send(static_cast<const char*>(iov[i].iov_base), iov[i].iov_len)) return false;
    }
    return !closed();
  }

  // 已有积压：直接追加，保持字节顺序
  if (!out_buf_.empty()) {
    for (int i = 0; i < cnt; ++i) {
      out_buf_.append(static_cast<const char*>(iov[i].iov_base), iov[i].iov_len);
    }
    return do_write();
  }

  ssize_t n;
  do {
    n = ::writev(fd_, iov, cnt);
  } while (n < 0 && errno == EINTR);  // 信号打断就循环重试，不递归吃栈
  if (n < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      for (int i = 0; i < cnt; ++i) {
        out_buf_.append(static_cast<const char*>(iov[i].iov_base), iov[i].iov_len);
      }
      state_ = State::Writing;
      update_interest();
      return true;
    }
    return fail("writev");
  }
  if (static_cast<size_t>(n) == total) {
    state_ = State::Reading;
    update_interest();
    return true;
  }

  // 部分写：把剩余段按偏移拷进输出缓冲，之后由 EPOLLOUT 续发
  size_t skip = static_cast<size_t>(n);
  for (int i = 0; i < cnt; ++i) {
    if (skip >= iov[i].iov_len) {
      skip -= iov[i].iov_len;
      continue;
    }
    out_buf_.append(static_cast<const char*>(iov[i].iov_base) + skip, iov[i].iov_len - skip);
    skip = 0;
  }
  state_ = State::Writing;
  return do_write();
}

void Connection::on_event(uint32_t events) {
  if (closed()) return;

  if ((events & EPOLLIN) != 0) {
    last_active_ = now_ms();
    if (!do_read()) return;
  }
  if (closed()) return;

  if ((events & EPOLLOUT) != 0) {
    if (!do_write()) return;
  }
  if (closed()) return;

  if ((events & EPOLLRDHUP) != 0) {
    peer_eof_ = true;
    if (pending_out() == 0) {
      close_now();  // 读端已关且没有待发数据：本轮处理完就收摊
      return;
    }
    update_interest();  // 还有响应没写完，等 EPOLLOUT 排空后再关
    return;
  }
  if ((events & (EPOLLHUP | EPOLLERR)) != 0) {
    close_now();
  }
}

}  // namespace edge
