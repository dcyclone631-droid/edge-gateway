#pragma once
//
// 一个 TCP 连接（ET 模式）
//
// 契约：
//   1. 读必须循环到 EAGAIN，否则 ET 下连接永久沉默。
//   2. 写采用「输出缓冲 + 已发送偏移」；写不完就注册 EPOLLOUT，发完立刻取消，
//      否则 ET 会因持续可写而忙循环。
//   3. close_now() 是幂等的：摘 epoll、关 fd、回调 on_closed 交给拥有者延迟销毁。
//   4. 本类不做 HTTP 解析，只负责 I/O 与生命周期；解析交给上层（on_data 回调）。
//   5. 对端半关闭（读到 EOF / EPOLLRDHUP）不等于可以立刻丢连接：先把同批读到的数据交给
//      on_data，等响应写完再关。构造时会进程级忽略 SIGPIPE（writev 没有 MSG_NOSIGNAL）。
//
#include <sys/uio.h>

#include <cstdint>
#include <functional>
#include <string>

#include "net/event_loop.h"

namespace edge {

class Connection {
 public:
  enum class State { Reading, Writing, Closing, Closed };

  // 阶段 6 对照实验：把「头+体」怎么交给内核做成可切换的
  //   Writev  —— 一次 writev（1 个系统调用、0 次用户态拷贝）
  //   TwoSend —— 先 send 头、再 send 体（2 个系统调用、2 次用户态拷贝）
  // 两者产生的字节流必须完全一致，差别只在系统调用/拷贝次数。
  enum class SendMode { Writev, TwoSend };

  Connection(EventLoop& loop, int fd, uint64_t id);
  ~Connection();

  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  int fd() const { return fd_; }
  uint64_t id() const { return id_; }
  State state() const { return state_; }
  bool closed() const { return state_ == State::Closed; }
  long long idle_ms() const;

  void set_send_mode(SendMode m) { send_mode_ = m; }
  SendMode send_mode() const { return send_mode_; }

  void on_event(uint32_t events);

  // 追加到输出缓冲并尽力发送；返回 false 表示连接已不可用
  bool send(const void* data, size_t n);
  // 首次发送走 writev（头+体一次系统调用）；已有积压或部分写时退化为缓冲追加。
  // SendMode::TwoSend 时退化成「先 send 头、再 send 体」，仅用于阶段 6 的对照实验。
  bool send_iovec(const iovec* iov, int cnt);
  bool send(const std::string& s) { return send(s.data(), s.size()); }
  size_t pending_out() const { return out_buf_.size() - sent_; }

  void close_now();

  static constexpr size_t kReadChunk = 8192;
  static constexpr size_t kMaxInBuf = 64 * 1024;  // 阶段 4 会细分 header/body 限制

  std::string in_buf;                        // 上层解析用（消费后自行 erase）
  std::function<void(Connection&)> on_data;  // 读到新数据后
  std::function<void(uint64_t)> on_closed;   // 需要销毁对象时

 private:
  bool do_read();   // true = 仍可用
  bool do_write();  // true = 仍可用
  void update_interest();
  bool fail(const char* why);
  static long long now_ms();

  EventLoop& loop_;
  int fd_ = -1;
  uint64_t id_ = 0;
  State state_ = State::Reading;
  SendMode send_mode_ = SendMode::Writev;
  std::string out_buf_;
  size_t sent_ = 0;
  bool peer_eof_ = false;  // 对端已半关闭：还能写，不能再读
  long long last_active_ = 0;
};

}  // namespace edge
