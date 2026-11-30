// 阶段 6 验收：writev 与 two-send 必须产生完全相同的字节流
//   差别只允许出现在系统调用/拷贝次数上，不能出现在语义上（含部分写、多响应连续发送）
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>
#include <string>

#include "http/http_response.h"
#include "net/connection.h"
#include "net/event_loop.h"
#include "test_check.h"

using namespace edge;

namespace {

std::string pull(int fd) {
  std::string out;
  char buf[8192];
  for (;;) {
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    out.append(buf, static_cast<size_t>(n));
  }
  return out;
}

// 发一个响应（头+体两个 iovec），并把对端读干净
std::string send_one(Connection& conn, int peer, const http::Response& resp, size_t sndbuf = 0) {
  if (sndbuf > 0) ::setsockopt(conn.fd(), SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
  const std::string head = resp.header_block();
  iovec iov[2];
  iov[0].iov_base = const_cast<char*>(head.data());
  iov[0].iov_len = head.size();
  iov[1].iov_base = const_cast<char*>(resp.body.data());
  iov[1].iov_len = resp.body.size();
  conn.send_iovec(iov, 2);

  std::string got;
  int guard = 0;
  while (conn.pending_out() > 0 && guard++ < 100000) {
    got += pull(peer);
    if (conn.pending_out() > 0) conn.on_event(EPOLLOUT);
  }
  got += pull(peer);
  return got;
}

struct Pair {
  EventLoop loop;
  int sv[2] = {-1, -1};
  Pair() {
    loop.init(8);
    ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv);
  }
  ~Pair() {
    if (sv[1] >= 0) ::close(sv[1]);
  }
};

}  // namespace

int main() {
  const http::Response small = http::Response::json(200, "{\"code\":0,\"data\":{}}", true);

  // ---------- 1. 两种模式产出逐字节相同 ----------
  {
    Pair a;
    Connection ca(a.loop, a.sv[0], 1);
    ca.set_send_mode(Connection::SendMode::Writev);
    CHECK_EQ(ca.send_mode(), Connection::SendMode::Writev);
    const std::string via_writev = send_one(ca, a.sv[1], small);

    Pair b;
    Connection cb(b.loop, b.sv[0], 2);
    cb.set_send_mode(Connection::SendMode::TwoSend);
    CHECK_EQ(cb.send_mode(), Connection::SendMode::TwoSend);
    const std::string via_two = send_one(cb, b.sv[1], small);

    CHECK(!via_writev.empty());
    CHECK(via_writev == via_two);  // 语义必须完全一致
    CHECK(via_writev.rfind("HTTP/1.1 200 OK\r\n", 0) == 0);
    CHECK(via_writev.find("Content-Length: " + std::to_string(small.body.size())) !=
          std::string::npos);
    ca.close_now();
    cb.close_now();
  }

  // ---------- 2. two-send + 小 sndbuf：必然部分写，字节仍完整有序 ----------
  {
    Pair p;
    Connection c(p.loop, p.sv[0], 3);
    c.set_send_mode(Connection::SendMode::TwoSend);
    const std::string body(1 << 20, 'z');
    const http::Response big = http::Response::json(200, body, true);
    const std::string head = big.header_block();

    const std::string got = send_one(c, p.sv[1], big, 4096);
    CHECK_EQ(got.size(), head.size() + body.size());
    CHECK(got.rfind(head, 0) == 0);                    // 头在最前
    CHECK(got.compare(head.size(), 4, "zzzz") == 0);   // 体紧跟头
    CHECK_EQ(c.pending_out(), static_cast<size_t>(0));
    CHECK_EQ(c.state(), Connection::State::Reading);
    c.close_now();
  }

  // ---------- 3. two-send 连续 10 个响应：顺序与边界都不能乱 ----------
  {
    Pair p;
    Connection c(p.loop, p.sv[0], 4);
    c.set_send_mode(Connection::SendMode::TwoSend);
    int rcvbuf = 4096;
    ::setsockopt(p.sv[1], SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    std::string want;
    for (int i = 0; i < 10; ++i) {
      const http::Response r =
          http::Response::json(200, "{\"i\":" + std::to_string(i) + "}", i != 9);
      want += r.header_block() + r.body;
      const std::string head = r.header_block();
      iovec iov[2];
      iov[0].iov_base = const_cast<char*>(head.data());
      iov[0].iov_len = head.size();
      iov[1].iov_base = const_cast<char*>(r.body.data());
      iov[1].iov_len = r.body.size();
      c.send_iovec(iov, 2);
    }

    std::string got;
    int guard = 0;
    while (c.pending_out() > 0 && guard++ < 100000) {
      got += pull(p.sv[1]);
      if (c.pending_out() > 0) c.on_event(EPOLLOUT);
    }
    got += pull(p.sv[1]);

    CHECK_EQ(got.size(), want.size());
    CHECK(got == want);
    // 最后一个响应必须是 Connection: close（第 10 个 keep_alive=false）
    CHECK(got.find("Connection: close\r\n\r\n") != std::string::npos);
    c.close_now();
  }

  // ---------- 4. 中途切换模式：字节流连续，不重不漏 ----------
  {
    Pair p;
    Connection c(p.loop, p.sv[0], 5);
    std::string want;
    for (int i = 0; i < 4; ++i) {
      c.set_send_mode(i < 2 ? Connection::SendMode::Writev : Connection::SendMode::TwoSend);
      const http::Response r = http::Response::json(200, "{\"i\":" + std::to_string(i) + "}", true);
      want += r.header_block() + r.body;
      const std::string head = r.header_block();
      iovec iov[2];
      iov[0].iov_base = const_cast<char*>(head.data());
      iov[0].iov_len = head.size();
      iov[1].iov_base = const_cast<char*>(r.body.data());
      iov[1].iov_len = r.body.size();
      c.send_iovec(iov, 2);
    }
    const std::string got = pull(p.sv[1]);
    CHECK(got == want);
    c.close_now();
  }

  // ---------- 5. two-send 下对端提前断开：不崩，返回 false 或静默丢弃 ----------
  {
    Pair p;
    Connection c(p.loop, p.sv[0], 6);
    c.set_send_mode(Connection::SendMode::TwoSend);
    ::close(p.sv[1]);
    p.sv[1] = -1;
    const http::Response r = http::Response::json(200, std::string(8192, 'q'), true);
    const std::string head = r.header_block();
    iovec iov[2];
    iov[0].iov_base = const_cast<char*>(head.data());
    iov[0].iov_len = head.size();
    iov[1].iov_base = const_cast<char*>(r.body.data());
    iov[1].iov_len = r.body.size();
    (void)c.send_iovec(iov, 2);  // 结果不定（可能进内核缓冲），只要求不崩
    if (c.pending_out() > 0) c.on_event(EPOLLOUT);
    CHECK(true);
    c.close_now();
  }

  return test::report("test_send_modes");
}
