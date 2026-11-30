#pragma once
//
// 完成队列（工作线程 → Reactor 的单向邮箱，eventfd 唤醒）
//
// 契约：
//   1. 有界：push() 在满时**阻塞**工作线程，而不是丢结果或无限增长。
//      上限 = 任务队列上限 + 线程数即可覆盖「最多可能的在途任务」，正常永不触发。
//   2. push 成功后写 eventfd；Reactor 侧先 consume_event() 再 drain()，避免丢唤醒。
//   3. drain() 整体换出队列，处理期间不持锁——Reactor 处理完成项时允许 worker 继续 push。
//   4. close() 之后 push 立即返回 false（关闭期 worker 不阻塞、结果直接丢弃）。
//   5. push 的返回值必须检查：返回 false 表示结果被丢弃（关闭中），不是错误。
//
#include <sys/eventfd.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

namespace edge::thread {

template <class T>
class CompletionQueue {
 public:
  explicit CompletionQueue(size_t capacity = 4096) : cap_(capacity == 0 ? 1 : capacity) {
    efd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  }

  ~CompletionQueue() {
    if (efd_ >= 0) {
      ::close(efd_);
      efd_ = -1;
    }
  }

  CompletionQueue(const CompletionQueue&) = delete;
  CompletionQueue& operator=(const CompletionQueue&) = delete;

  bool valid() const { return efd_ >= 0; }
  int event_fd() const { return efd_; }
  size_t capacity() const { return cap_; }

  // 满则等待消费者取走；已关闭则返回 false
  bool push(T v) {
    {
      std::unique_lock<std::mutex> lk(mu_);
      not_full_.wait(lk, [&] { return closed_ || q_.size() < cap_; });
      if (closed_) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
      q_.push_back(std::move(v));
    }
    pushed_.fetch_add(1, std::memory_order_relaxed);
    wake();
    return true;
  }

  // 满则立即失败（测试与降级路径用）
  bool try_push(T v) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (closed_ || q_.size() >= cap_) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
      q_.push_back(std::move(v));
    }
    pushed_.fetch_add(1, std::memory_order_relaxed);
    wake();
    return true;
  }

  // 整体取空，追加到 out；返回本次取出条数
  size_t drain(std::vector<T>& out) {
    std::deque<T> tmp;
    {
      std::lock_guard<std::mutex> lk(mu_);
      tmp.swap(q_);
    }
    if (tmp.empty()) return 0;
    not_full_.notify_all();
    const size_t n = tmp.size();
    out.reserve(out.size() + n);
    for (auto& v : tmp) out.push_back(std::move(v));
    return n;
  }

  // Reactor 侧：把 eventfd 计数读干净（ET 下必须读到 EAGAIN）
  void consume_event() {
    if (efd_ < 0) return;
    uint64_t v = 0;
    while (::read(efd_, &v, sizeof(v)) == static_cast<ssize_t>(sizeof(v))) {
      v = 0;
    }
  }

  void close() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      closed_ = true;
    }
    not_full_.notify_all();
  }

  bool closed() const {
    std::lock_guard<std::mutex> lk(mu_);
    return closed_;
  }

  size_t size() const {
    std::lock_guard<std::mutex> lk(mu_);
    return q_.size();
  }

  uint64_t pushed() const { return pushed_.load(std::memory_order_relaxed); }
  uint64_t dropped() const { return dropped_.load(std::memory_order_relaxed); }

 private:
  void wake() {
    if (efd_ < 0) return;
    const uint64_t one = 1;
    // EAGAIN = 计数已饱和，必然已有一份待处理唤醒，无需处理
    const ssize_t n = ::write(efd_, &one, sizeof(one));
    (void)n;
  }

  mutable std::mutex mu_;
  std::condition_variable not_full_;
  std::deque<T> q_;
  const size_t cap_;
  bool closed_ = false;
  int efd_ = -1;
  std::atomic<uint64_t> pushed_{0};
  std::atomic<uint64_t> dropped_{0};
};

}  // namespace edge::thread
