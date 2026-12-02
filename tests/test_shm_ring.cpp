// 阶段 2 验收：SPSC 环形队列
//   基本往返 / 队列满不阻塞 / pop 超时 / 跨进程 100 万帧 / 残留清理 / 二次挂载
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <thread>
#include <cstdio>
#include <cstring>

#include "ipc/shm_ring.h"
#include "test_check.h"

using namespace edge;
using namespace edge::ipc;

namespace {

bool shm_exists(const std::string& base) {
  struct stat st{};
  return ::stat(ShmRing::shm_path(base).c_str(), &st) == 0;
}

void fill_seq(Sample& s, uint64_t seq, uint32_t len = 8) {
  s.len = len;
  s.seq = seq;
  s.ts_mono_ns = seq * 1000;
  if (len >= 8) std::memcpy(s.payload, &seq, 8);
}

bool payload_matches(const Sample& s, uint64_t seq) {
  if (s.len != 8) return false;
  uint64_t v = 0;
  std::memcpy(&v, s.payload, 8);
  return v == seq;
}

long long ms_since(std::chrono::steady_clock::time_point t0) {
  return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count());
}

}  // namespace

int main() {
  // ---------- 1. 基本往返 ----------
  {
    ShmRing r;
    CHECK(r.create("t-basic"));
    CHECK(r.valid());
    CHECK_EQ(r.capacity(), kShmSlots);

    Sample s;
    fill_seq(s, 42);
    CHECK(r.push(s));
    CHECK_EQ(r.write_seq(), static_cast<uint64_t>(1));

    Sample o;
    CHECK(r.pop(o, 100));
    CHECK_EQ(o.seq, static_cast<uint64_t>(42));
    CHECK(payload_matches(o, 42));
    CHECK_EQ(r.read_seq(), static_cast<uint64_t>(1));
    CHECK_EQ(r.pending(), static_cast<uint64_t>(0));

    r.destroy();
    CHECK(!shm_exists("t-basic"));
  }

  // ---------- 2. 队列满：丢新帧、计数精确、不阻塞 ----------
  {
    ShmRing r;
    CHECK(r.create("t-full"));
    Sample s;
    fill_seq(s, 1);

    const auto t0 = std::chrono::steady_clock::now();
    uint64_t accepted = 0;
    for (uint32_t i = 0; i < kShmSlots + 10; ++i) {
      if (r.push(s)) ++accepted;
    }
    const long long dt = ms_since(t0);

    CHECK_EQ(accepted, static_cast<uint64_t>(kShmSlots));
    CHECK_EQ(r.dropped(), static_cast<uint64_t>(10));
    CHECK_EQ(r.pending(), static_cast<uint64_t>(kShmSlots));
    CHECK(dt < 200);  // 满队列下 push 必须常数时间、绝不阻塞
    std::printf("  满队列 %u 次 push 耗时 %lld ms，dropped=%llu\n", kShmSlots + 10, dt,
                static_cast<unsigned long long>(r.dropped()));
    r.destroy();
  }

  // ---------- 3. pop 超时 ----------
  {
    ShmRing r;
    CHECK(r.create("t-timeout"));
    Sample o;
    const auto t0 = std::chrono::steady_clock::now();
    const bool got = r.pop(o, 50);
    const long long dt = ms_since(t0);
    CHECK(!got);
    CHECK(dt >= 40);
    CHECK(dt < 1000);
    r.destroy();
  }

  // ---------- 4. 跨进程：1 个生产者写 100 万帧，1 个消费者读 ----------
  {
    constexpr uint64_t kN = 1000000;
    ShmRing ring;
    CHECK(ring.create("t-mp"));

    int pfd[2] = {-1, -1};
    CHECK(::pipe(pfd) == 0);

    const pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0) {
      // 子进程：生产者
      ::close(pfd[0]);
      ShmRing w;
      if (!w.open("t-mp")) ::_exit(3);
      Sample s;
      uint64_t sent = 0;
      uint64_t retries = 0;
      for (uint64_t i = 1; i <= kN; ++i) {
        fill_seq(s, i);
        // 队列满就重试（这是测试用的"慢生产者"；真实采集进程采用丢新帧策略）
        while (!w.push(s)) {
          ++retries;
          std::this_thread::yield();
        }
        ++sent;
      }
      const uint64_t out[2] = {sent, retries};
      const ssize_t n = ::write(pfd[1], out, sizeof(out));
      (void)n;
      w.close();
      ::_exit(0);
    }

    ::close(pfd[1]);
    uint64_t got = 0;
    uint64_t bad_payload = 0;
    uint64_t order_violation = 0;
    uint64_t last = 0;
    bool have_last = false;
    Sample o;
    const auto t0 = std::chrono::steady_clock::now();
    while (got < kN) {
      if (!ring.pop(o, 1000)) break;  // 生产者已结束且队列空
      ++got;
      if (!payload_matches(o, o.seq)) ++bad_payload;
      if (have_last && o.seq <= last) ++order_violation;
      last = o.seq;
      have_last = true;
    }
    const long long dt = ms_since(t0);

    uint64_t child[2] = {0, 0};
    const ssize_t rd = ::read(pfd[0], child, sizeof(child));
    int status = 0;
    ::waitpid(pid, &status, 0);
    ::close(pfd[0]);

    CHECK_EQ(rd, static_cast<ssize_t>(sizeof(child)));
    CHECK_EQ(bad_payload, static_cast<uint64_t>(0));
    CHECK_EQ(order_violation, static_cast<uint64_t>(0));
    CHECK_EQ(got, kN);                     // 背压重试下，100 万帧必须全部送达
    CHECK_EQ(child[0], kN);                // 生产者入队数
    CHECK_EQ(child[1], ring.dropped());    // 满队列时的重试次数与队列 dropped 计数一致
    CHECK_EQ(ring.read_seq(), kN);
    CHECK_EQ(ring.write_seq(), kN);
    CHECK_EQ(ring.pending(), static_cast<uint64_t>(0));
    std::printf("  100 万帧跨进程：got=%llu 背压重试=%llu 耗时 %lld ms（%.0f 帧/秒）\n",
                static_cast<unsigned long long>(got),
                static_cast<unsigned long long>(child[1]), dt,
                dt > 0 ? static_cast<double>(got) * 1000.0 / static_cast<double>(dt) : 0.0);

    ring.destroy();
    CHECK(!shm_exists("t-mp"));
  }

  // ---------- 5. 崩溃残留清理 ----------
  {
    {
      ShmRing r;
      CHECK(r.create("t-stale"));
      Sample s;
      fill_seq(s, 1);
      CHECK(r.push(s));
      r.close();  // 故意不 destroy，模拟崩溃
    }
    CHECK(shm_exists("t-stale"));
    CHECK_EQ(ShmRing::cleanup_stale("t-stale"), 3);  // shm + 2 个信号量
    CHECK(!shm_exists("t-stale"));
  }

  // ---------- 6. 二次挂载（消费者视角）----------
  {
    ShmRing producer;
    CHECK(producer.create("t-att"));
    Sample s;
    fill_seq(s, 7);
    CHECK(producer.push(s));

    ShmRing consumer;
    CHECK(consumer.open("t-att"));
    CHECK_EQ(consumer.capacity(), kShmSlots);
    Sample o;
    CHECK(consumer.pop(o, 200));
    CHECK_EQ(o.seq, static_cast<uint64_t>(7));
    consumer.close();

    producer.destroy();
    CHECK(!shm_exists("t-att"));
  }

  // ---------- 7. 挂载不存在的队列应失败而不是崩溃 ----------
  {
    ShmRing r;
    CHECK(!r.open("t-not-exist"));
    CHECK(!r.valid());
    CHECK(!r.last_error().empty());
  }

  // ---------- 8. 生产者重启：消费者能发现同名对象被换掉 ----------
  // 这是「生产者重启后消费者静默读旧映射」的检测手段：inode 变了就说明换了实例。
  {
    const std::string base = "t-instance";
    ShmRing::cleanup_stale(base);

    ShmRing prod1;
    CHECK(prod1.create(base));
    Sample s{};
    fill_seq(s, 7);
    CHECK(prod1.push(s));

    ShmRing consumer;
    CHECK(consumer.open(base));
    CHECK(!consumer.instance_changed());  // 刚挂上，身份一致

    Sample o{};
    CHECK(consumer.pop(o, 0));
    CHECK(payload_matches(o, 7));

    // 生产者退出（destroy 会 unlink），此时对象消失但消费者的映射仍有效。
    // 契约要求这里判 false：继续读旧映射是既定行为，不该被当成「实例更换」。
    prod1.destroy();
    CHECK(!consumer.instance_changed());

    // 生产者重启：重建同名对象，inode 必然改变
    ShmRing prod2;
    CHECK(prod2.create(base));
    CHECK(consumer.instance_changed());

    // 检测到之后消费者的旧映射依然可安全访问（不崩），只是拿不到新数据
    Sample o2{};
    CHECK(!consumer.pop(o2, 0));
    CHECK_EQ(consumer.pending(), static_cast<uint64_t>(0));

    fill_seq(s, 8);
    CHECK(prod2.push(s));
    CHECK_EQ(prod2.pending(), static_cast<uint64_t>(1));

    consumer.close();
    prod2.destroy();
    ShmRing::cleanup_stale(base);
  }

  return test::report("test_shm_ring");
}
