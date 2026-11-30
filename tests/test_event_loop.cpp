// 阶段 3 单测：EventLoop 的 ET 分发 / gen 防护 / stop；Connection 的读循环、部分写偏移
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <string>

#include "net/connection.h"
#include "net/event_loop.h"
#include "test_check.h"

using namespace edge;

namespace {

void make_pair(int sv[2]) {
  CHECK(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);
}

// 把 sv[1] 里可读的数据全取出来
std::string drain_peer(int fd) {
  std::string out;
  char buf[4096];
  for (;;) {
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    out.append(buf, static_cast<size_t>(n));
  }
  return out;
}

}  // namespace

int main() {
  // ---------- 1. ET 分发：一次写入可被完整读到 ----------
  {
    int sv[2];
    make_pair(sv);
    EventLoop loop;
    CHECK(loop.init(64));

    std::string got;
    CHECK(loop.add(sv[0], EPOLLIN | EPOLLET, [&](uint32_t) {
      char b[256];
      for (;;) {
        const ssize_t n = ::read(sv[0], b, sizeof(b));
        if (n <= 0) break;
        got.append(b, static_cast<size_t>(n));
        if (got.size() >= 32768) loop.stop();  // 在回调里 stop 也是合法的
      }
    }));

    const std::string payload(32768, 'x');
    CHECK(::write(sv[1], payload.data(), payload.size()) ==
          static_cast<ssize_t>(payload.size()));

    loop.set_iteration_hook([&] {
      if (got.size() >= payload.size()) loop.stop();
    });
    loop.run();
    CHECK_EQ(got.size(), payload.size());
    CHECK(got == payload);

    ::close(sv[0]);
    ::close(sv[1]);
    CHECK_EQ(loop.size(), static_cast<size_t>(1));  // 测试里未 del，属预期
  }

  // ---------- 2. 同 fd 重新注册：旧事件不能投到新 handler ----------
  {
    int sv[2];
    make_pair(sv);
    EventLoop loop;
    CHECK(loop.init(64));

    int old_calls = 0;
    int new_calls = 0;
    CHECK(loop.add(sv[0], EPOLLIN | EPOLLET, [&](uint32_t) {
      ++old_calls;
      loop.stop();
    }));
    CHECK(loop.del(sv[0]));  // 摘掉旧 handler，fd 号在下一次 add 时复用
    CHECK(loop.add(sv[0], EPOLLIN | EPOLLET, [&](uint32_t) {
      ++new_calls;
      char b[64];
      while (::read(sv[0], b, sizeof(b)) > 0) {
      }
      loop.stop();
    }));

    CHECK(::write(sv[1], "abc", 3) == 3);
    loop.run();
    CHECK_EQ(old_calls, 0);
    CHECK_EQ(new_calls, 1);

    ::close(sv[0]);
    ::close(sv[1]);
  }

  // ---------- 3. Connection：读循环 + on_data 回调 ----------
  {
    int sv[2];
    make_pair(sv);
    EventLoop loop;
    CHECK(loop.init(64));

    Connection conn(loop, sv[0], 100);
    int data_calls = 0;
    std::string received;
    conn.on_data = [&](Connection& c) {
      ++data_calls;
      received = c.in_buf;
    };
    conn.on_closed = [&](uint64_t) { loop.stop(); };
    CHECK(loop.add(sv[0], EPOLLIN | EPOLLET | EPOLLRDHUP,
                   [&](uint32_t ev) { conn.on_event(ev); }));

    CHECK(::write(sv[1], "GET / HTTP/1.1\r\n\r\n", 18) == 18);
    loop.set_iteration_hook([&] {
      if (data_calls > 0) loop.stop();
    });
    loop.run();
    CHECK_EQ(data_calls, 1);
    CHECK_EQ(received.size(), static_cast<size_t>(18));
    CHECK(!conn.closed());

    loop.del(sv[0]);
    conn.close_now();
    CHECK(conn.closed());
    ::close(sv[1]);
  }

  // ---------- 4. 部分写：偏移正确、发完清除输出缓冲 ----------
  {
    int sv[2];
    make_pair(sv);
    int sndbuf = 4096;
    ::setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    EventLoop loop;
    CHECK(loop.init(64));
    Connection conn(loop, sv[0], 200);

    const size_t total = 1024 * 1024;
    std::string big(total, 'z');
    conn.send(big.data(), big.size());
    CHECK(conn.pending_out() > 0);  // 对端没读，必然部分写
    CHECK_EQ(conn.state(), Connection::State::Writing);

    std::string received;
    int guard = 0;
    while (conn.pending_out() > 0 && guard++ < 10000) {
      received += drain_peer(sv[1]);
      if (conn.pending_out() > 0) conn.on_event(EPOLLOUT);
    }
    received += drain_peer(sv[1]);

    CHECK_EQ(conn.pending_out(), static_cast<size_t>(0));
    CHECK_EQ(received.size(), total);
    CHECK_EQ(conn.state(), Connection::State::Reading);

    conn.close_now();
    ::close(sv[1]);
  }

  // ---------- 5. 空闲判定 ----------
  {
    int sv[2];
    make_pair(sv);
    EventLoop loop;
    CHECK(loop.init(8));
    Connection conn(loop, sv[0], 300);
    CHECK(conn.idle_ms() < 200);
    ::usleep(60 * 1000);
    CHECK(conn.idle_ms() >= 50);
    conn.close_now();
    ::close(sv[1]);
  }

  return test::report("test_event_loop");
}
