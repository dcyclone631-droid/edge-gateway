// 阶段 5 验收：固定线程池（有界队列 / 拒绝 / 限时停止）+ 完成队列（eventfd）
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "test_check.h"
#include "thread/completion_queue.h"
#include "thread/thread_pool.h"

using namespace edge::thread;

namespace {

bool wait_until(const std::function<bool()>& pred, int timeout_ms = 3000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return pred();
}

long long elapsed_ms(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                              t0)
      .count();
}

}  // namespace

int main() {
  // ---------- 1. 默认线程数 = min(4, hardware_concurrency) ----------
  {
    const unsigned hw = std::thread::hardware_concurrency();
    const size_t expect = (hw == 0) ? 1 : std::min<size_t>(4, static_cast<size_t>(hw));
    CHECK_EQ(ThreadPool::default_threads(), expect);
    CHECK(ThreadPool::default_threads() >= 1);
  }

  // ---------- 2. start 参数校验：队列必须是有界的，且只能 start 一次 ----------
  {
    ThreadPool pool;
    CHECK(!pool.start(2, 0));   // 无界队列是禁止的
    CHECK(pool.start(2, 8));
    CHECK(!pool.start(2, 8));   // 重复 start
    CHECK_EQ(pool.thread_count(), size_t(2));
    pool.stop(1000);
    CHECK(pool.exited_clean());
  }

  // ---------- 3. 单线程 FIFO：200 个任务按提交顺序执行 ----------
  {
    ThreadPool pool;
    CHECK(pool.start(1, 256));
    std::mutex mu;
    std::vector<int> order;
    order.reserve(200);
    for (int i = 0; i < 200; ++i) {
      CHECK(pool.submit([&mu, &order, i] {
        std::lock_guard<std::mutex> lk(mu);
        order.push_back(i);
      }));
    }
    CHECK(wait_until([&] { return pool.executed() == 200; }));
    CHECK_EQ(order.size(), static_cast<size_t>(200));
    bool ordered = true;
    for (size_t i = 0; i < order.size(); ++i) {
      if (order[i] != static_cast<int>(i)) ordered = false;
    }
    CHECK(ordered);
    CHECK_EQ(pool.rejected(), static_cast<uint64_t>(0));
    pool.stop(2000);
    CHECK(pool.exited_clean());
    CHECK_EQ(pool.abandoned(), static_cast<size_t>(0));
  }

  // ---------- 4. 有界队列：满则 submit 立即返回 false，不堆积 ----------
  {
    ThreadPool pool;
    CHECK(pool.start(1, 4));
    std::mutex mu;
    std::condition_variable cv;
    bool gate = false;
    CHECK(pool.submit([&mu, &cv, &gate] {
      std::unique_lock<std::mutex> lk(mu);
      cv.wait(lk, [&gate] { return gate; });
    }));
    CHECK(wait_until([&] { return pool.busy() == 1; }));  // worker 已被占住

    int accepted = 0;
    for (int i = 0; i < 4; ++i) accepted += pool.submit([] {}) ? 1 : 0;
    CHECK_EQ(accepted, 4);           // 4 个槽全满
    CHECK(!pool.submit([] {}));      // 第 5 个必须拒绝
    CHECK_EQ(pool.rejected(), static_cast<uint64_t>(1));
    CHECK_EQ(pool.queue_depth(), static_cast<size_t>(4));

    {
      std::lock_guard<std::mutex> lk(mu);
      gate = true;
    }
    cv.notify_all();
    pool.stop(2000);
    CHECK(pool.exited_clean());
    CHECK_EQ(pool.executed(), static_cast<uint64_t>(5));  // 阻塞任务 + 4 个排空
  }

  // ---------- 5. stop 限时：长任务超时则 detach，不无限等 ----------
  {
    ThreadPool pool;
    CHECK(pool.start(1, 8));
    auto gate = std::make_shared<std::atomic<bool>>(false);
    CHECK(pool.submit([gate] {
      while (!gate->load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }));
    CHECK(wait_until([&] { return pool.busy() == 1; }));

    const auto t0 = std::chrono::steady_clock::now();
    pool.stop(60);
    const long long ms = elapsed_ms(t0);
    CHECK(!pool.exited_clean());  // 线程没在时限内退出
    CHECK(ms >= 50);              // 确实等到了时限
    CHECK(ms < 1000);             // 但没有无限等
    gate->store(true);            // 放行被 detach 的线程
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  // ---------- 6. 停止后不再收任务 ----------
  {
    ThreadPool pool;
    CHECK(pool.start(1, 4));
    pool.stop(500);
    CHECK(pool.stopping());
    CHECK(!pool.submit([] {}));
    CHECK_EQ(pool.rejected(), static_cast<uint64_t>(1));
  }

  // ---------- 7. 完成队列：push 写 eventfd，drain 取空 ----------
  {
    CompletionQueue<int> q(4);
    CHECK(q.valid());
    CHECK(q.event_fd() >= 0);

    CHECK(q.try_push(1));
    uint64_t v = 0;
    CHECK(::read(q.event_fd(), &v, sizeof(v)) == static_cast<ssize_t>(sizeof(v)));
    CHECK_EQ(v, static_cast<uint64_t>(1));  // 一次 push 一次唤醒
    q.consume_event();                      // 读到 EAGAIN 不阻塞

    std::vector<int> out;
    CHECK_EQ(q.drain(out), static_cast<size_t>(1));
    CHECK_EQ(out.size(), static_cast<size_t>(1));
    CHECK_EQ(out[0], 1);

    out.clear();
    CHECK_EQ(q.drain(out), static_cast<size_t>(0));  // 空队列
  }

  // ---------- 8. 完成队列有界：try_push 满则失败并计数 ----------
  {
    CompletionQueue<int> q(2);
    CHECK(q.try_push(1));
    CHECK(q.try_push(2));
    CHECK(!q.try_push(3));  // 满
    CHECK_EQ(q.dropped(), static_cast<uint64_t>(1));
    std::vector<int> out;
    CHECK_EQ(q.drain(out), static_cast<size_t>(2));
    CHECK(q.try_push(3));  // 腾出空间后可用
  }

  // ---------- 9. push 阻塞而不是丢结果（有界背压） ----------
  {
    CompletionQueue<int> q(1);
    CHECK(q.try_push(1));
    std::atomic<bool> returned{false};
    std::thread producer([&] {
      q.push(2);
      returned.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(!returned.load());  // 生产者被挡住

    std::vector<int> out;
    CHECK_EQ(q.drain(out), static_cast<size_t>(1));
    CHECK(wait_until([&] { return returned.load(); }));
    producer.join();

    out.clear();
    CHECK_EQ(q.drain(out), static_cast<size_t>(1));  // 被挡的那条最终入队
    CHECK_EQ(out[0], 2);
  }

  // ---------- 10. close 唤醒阻塞的生产者，且此后 push 一律失败 ----------
  {
    CompletionQueue<int> q(1);
    CHECK(q.try_push(1));
    std::atomic<bool> push_result{true};
    std::thread producer([&] { push_result.store(q.push(2)); });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    q.close();
    producer.join();
    CHECK(!push_result.load());  // 关闭后结果丢弃，而不是卡住

    std::vector<int> out;
    CHECK_EQ(q.drain(out), static_cast<size_t>(1));  // 关闭前入队的仍在
    CHECK(!q.try_push(3));
  }

  // ---------- 11. 任务抛异常不会杀掉 worker，也不影响后续任务 ----------
  // 从线程入口逸出的异常会触发 std::terminate()：一个请求的失败变成整进程退出。
  {
    ThreadPool pool;
    CHECK(pool.start(2, 16));

    std::atomic<int> ran{0};
    // 先抛一个
    CHECK(pool.submit([&] {
      ++ran;
      throw std::runtime_error("boom");
    }));
    // 再跑正常的，确认池子还活着
    for (int i = 0; i < 4; ++i) {
      CHECK(pool.submit([&] { ++ran; }));
    }

    const bool done = wait_until([&] { return ran.load() >= 5; });
    CHECK(done);

    pool.stop(2000);
    CHECK(pool.exited_clean());
    CHECK_EQ(pool.failed(), static_cast<uint64_t>(1));      // 抛异常的记在 failed
    CHECK_EQ(pool.executed(), static_cast<uint64_t>(4));    // 正常完成的记在 executed
    CHECK_EQ(pool.busy(), static_cast<size_t>(0));          // 异常路径也要把 busy 减回去
  }

  // ---------- 12. stop 超时后，队列里没跑的任务一次都不能再执行 ----------
  // detach 的 worker 还在跑；只置 stop 不清队列，它会把剩余任务接着跑完，
  // 而那些任务捕获的对象在 stop() 返回之后可能已经析构。
  {
    ThreadPool pool;
    CHECK(pool.start(1, 8));
    auto gate = std::make_shared<std::atomic<bool>>(false);
    auto ran = std::make_shared<std::atomic<int>>(0);

    CHECK(pool.submit([gate] {
      while (!gate->load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }));
    CHECK(wait_until([&] { return pool.busy() == 1; }));
    CHECK(pool.submit([ran] { ++(*ran); }));
    CHECK(pool.submit([ran] { ++(*ran); }));
    CHECK_EQ(pool.queue_depth(), static_cast<size_t>(2));

    pool.stop(60);
    CHECK(!pool.exited_clean());
    CHECK_EQ(pool.abandoned(), static_cast<size_t>(2));
    CHECK_EQ(pool.queue_depth(), static_cast<size_t>(0));  // 队列已清空

    gate->store(true);  // 放行被 detach 的线程
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    CHECK_EQ(ran->load(), 0);  // 被放弃的任务一次都没跑
  }

  return test::report("test_thread_pool");
}
