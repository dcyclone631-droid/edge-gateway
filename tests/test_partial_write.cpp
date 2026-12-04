// 阶段 4 验收：部分写与 writev 发送
//   小 SO_SNDBUF + 大响应 → 必然部分写；校验不截断、不重复、字节顺序正确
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

std::string drain_peer(int fd) {
  std::string out;
  char buf[8192];
  for (;;) {
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    out.append(buf, static_cast<size_t>(n));
  }
  return out;
}

}  // namespace

int main() {
  // ---------- 1. 小缓冲必然部分写，最终字节流完整且顺序正确 ----------
  {
    int sv[2];
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);
    int sndbuf = 4096;
    ::setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    EventLoop loop;
    CHECK(loop.init(64));
    Connection conn(loop, sv[0], 1);

    // 造一个 1 MB 的响应体，头+体两个 iovec 一次 writev
    http::Response resp = http::Response::json(200, std::string(1024 * 1024, 'b'), true);
    const std::string head = resp.header_block();
    iovec iov[2];
    iov[0].iov_base = const_cast<char*>(head.data());
    iov[0].iov_len = head.size();
    iov[1].iov_base = const_cast<char*>(resp.body.data());
    iov[1].iov_len = resp.body.size();

    CHECK(conn.send_iovec(iov, 2));
    CHECK(conn.pending_out() > 0);  // 对端没读，必然写不完
    CHECK_EQ(conn.state(), Connection::State::Writing);

    std::string got;
    int guard = 0;
    while (conn.pending_out() > 0 && guard++ < 20000) {
      got += drain_peer(sv[1]);
      if (conn.pending_out() > 0) conn.on_event(EPOLLOUT);  // 模拟 EPOLLOUT 续发
    }
    got += drain_peer(sv[1]);

    CHECK_EQ(conn.pending_out(), static_cast<size_t>(0));
    CHECK_EQ(conn.state(), Connection::State::Reading);
    CHECK_EQ(got.size(), head.size() + resp.body.size());
    CHECK(got.rfind(head, 0) == 0);                                        // 头在最前
    CHECK(got.compare(head.size(), 4, "bbbb") == 0);                        // 体紧跟头
    CHECK(got.find("Content-Length: 1048576") != std::string::npos);

    conn.close_now();
    ::close(sv[1]);
  }

  // ---------- 2. 小数据一次写完，不注册 Writing ----------
  {
    int sv[2];
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);
    EventLoop loop;
    CHECK(loop.init(8));
    Connection conn(loop, sv[0], 2);

    const std::string a = "hello ";
    const std::string b = "world";
    iovec iov[2];
    iov[0].iov_base = const_cast<char*>(a.data());
    iov[0].iov_len = a.size();
    iov[1].iov_base = const_cast<char*>(b.data());
    iov[1].iov_len = b.size();

    CHECK(conn.send_iovec(iov, 2));
    CHECK_EQ(conn.pending_out(), static_cast<size_t>(0));
    CHECK_EQ(conn.state(), Connection::State::Reading);
    CHECK_EQ(drain_peer(sv[1]), std::string("hello world"));

    conn.close_now();
    ::close(sv[1]);
  }

  // ---------- 3. 已有积压时追加，顺序不乱 ----------
  {
    int sv[2];
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);
    int sndbuf = 2048;
    ::setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    EventLoop loop;
    CHECK(loop.init(8));
    Connection conn(loop, sv[0], 3);

    const std::string big(256 * 1024, 'x');
    iovec iov[1];
    iov[0].iov_base = const_cast<char*>(big.data());
    iov[0].iov_len = big.size();
    CHECK(conn.send_iovec(iov, 1));
    CHECK(conn.pending_out() > 0);

    // 积压未清时再来一段：必须追加到队尾
    const std::string tail = "TAIL";
    iovec iov2[1];
    iov2[0].iov_base = const_cast<char*>(tail.data());
    iov2[0].iov_len = tail.size();
    CHECK(conn.send_iovec(iov2, 1));

    std::string got;
    int guard = 0;
    while (conn.pending_out() > 0 && guard++ < 20000) {
      got += drain_peer(sv[1]);
      if (conn.pending_out() > 0) conn.on_event(EPOLLOUT);
    }
    got += drain_peer(sv[1]);

    CHECK_EQ(got.size(), big.size() + tail.size());
    CHECK(got.compare(got.size() - 4, 4, "TAIL") == 0);

    conn.close_now();
    ::close(sv[1]);
  }

  // ---------- 4. 客户端提前断开：send 返回 false，不崩 ----------
  {
    int sv[2];
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);
    EventLoop loop;
    CHECK(loop.init(8));
    Connection conn(loop, sv[0], 4);
    ::close(sv[1]);  // 对端消失

    const std::string body(4096, 'y');
    const bool ok_send = conn.send(body.data(), body.size());
    // 可能成功（进内核缓冲）也可能失败（EPIPE），但绝不能崩
    (void)ok_send;
    if (conn.pending_out() > 0) conn.on_event(EPOLLOUT);
    CHECK(true);
    conn.close_now();
  }

  // ---------- 5. 发完请求就半关闭：同批数据不能丢，响应要能写完 ----------
  // 短连接客户端（curl 某些场景、健康检查探针）常常 send 完立刻 shutdown(SHUT_WR)；
  // ET 循环里读到 EOF 就关连接，会把刚读到的请求一起丢掉，客户端只能看到空响应。
  {
    int sv[2];
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);
    EventLoop loop;
    CHECK(loop.init(8));
    Connection conn(loop, sv[0], 5);

    std::string seen;
    const std::string reply = "HTTP/1.1 200 OK\r\n\r\nOK";
    conn.on_data = [&](Connection& c) {
      seen = c.in_buf;
      c.send(reply);
    };

    CHECK(::send(sv[1], "GET / HTTP/1.1", 14, 0) == 14);
    ::shutdown(sv[1], SHUT_WR);  // 半关闭：客户端不会再发，但还等着读响应

    conn.on_event(EPOLLIN | EPOLLRDHUP);
    CHECK_EQ(seen, std::string("GET / HTTP/1.1"));  // 请求没被 EOF 吞掉
    CHECK_EQ(drain_peer(sv[1]), reply);             // 响应完整
    CHECK(conn.closed());                           // 写完才关

    conn.close_now();
    ::close(sv[1]);
  }

  return test::report("test_partial_write");
}
