#include "thread/thread_pool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>

namespace edge::thread {

// 注意：这里**只允许一个 condition_variable**。
// 本 VM 的 g++11/libtsan 对「两个 condvar 共用一个 mutex」会误报
// "double lock of a mutex"（30 行最小用例即可复现），所以退出同步用原子计数 + 轮询，
// 而不是第二个 condvar。轮询只在 stop() 里发生，1 ms 一次，代价可忽略。
struct ThreadPool::State {
  std::mutex mu;
  std::condition_variable cv_task;  // worker 等任务
  std::deque<Task> q;
  size_t threads = 0;
  size_t max_queue = 0;
  size_t busy = 0;       // 正在跑任务的 worker 数
  size_t abandoned = 0;  // stop 超时后仍留在队列里的任务数
  bool stop = false;
  uint64_t executed = 0;
  uint64_t rejected = 0;
  uint64_t failed = 0;   // 任务体抛出异常并被兜住的次数
  std::atomic<size_t> live{0};  // 还活着的 worker 数（worker 退出时递减，stop 轮询它）
};

size_t ThreadPool::default_threads() {
  const unsigned hw = std::thread::hardware_concurrency();
  if (hw == 0) return 1;
  return std::min<size_t>(4, static_cast<size_t>(hw));
}

ThreadPool::~ThreadPool() { stop(); }

bool ThreadPool::start(size_t threads, size_t max_queue) {
  if (st_ != nullptr) return false;  // 只允许 start 一次
  if (max_queue == 0) return false;  // 有界是硬要求
  if (threads == 0) threads = default_threads();

  auto st = std::make_shared<State>();
  st->threads = threads;
  st->max_queue = max_queue;
  st->live.store(threads, std::memory_order_release);  // 先记满，worker 退出时递减
  st_ = st;

  workers_.reserve(threads);
  try {
    for (size_t i = 0; i < threads; ++i) {
      workers_.emplace_back([st] { worker_loop(st); });
    }
  } catch (...) {
    // 线程创建失败：把已建的收掉，避免半成品状态
    {
      std::lock_guard<std::mutex> lk(st->mu);
      st->stop = true;
      st->live.store(workers_.size(), std::memory_order_release);
    }
    st->cv_task.notify_all();
    for (auto& w : workers_) {
      if (w.joinable()) w.join();
    }
    workers_.clear();
    st_ = nullptr;
    return false;
  }
  return true;
}

void ThreadPool::worker_loop(const std::shared_ptr<State>& st) {
  for (;;) {
    Task task;
    {
      std::unique_lock<std::mutex> lk(st->mu);
      st->cv_task.wait(lk, [&] { return st->stop || !st->q.empty(); });
      if (st->q.empty()) {  // stop && 队列已排空
        st->live.fetch_sub(1, std::memory_order_acq_rel);
        return;
      }
      task = std::move(st->q.front());
      st->q.pop_front();
      ++st->busy;
    }

    // 任务体没有任何约定说它不会抛。异常从线程入口逸出就是 std::terminate()，
    // 整个网关直接没了——一个请求的 500 变成全进程退出，代价完全不对等。
    // 这里兜底捕获并计数；真正的业务级处理在任务自己内部（网关会在那里回 500）。
    bool ok = true;
    try {
      task();
    } catch (...) {
      ok = false;
    }
    task = nullptr;  // 及时释放任务里捕获的对象

    {
      std::lock_guard<std::mutex> lk(st->mu);
      --st->busy;
      if (ok) {
        ++st->executed;
      } else {
        ++st->failed;
      }
    }
  }
}

bool ThreadPool::submit(Task task) {
  const std::shared_ptr<State> st = st_;
  if (st == nullptr || !task) return false;

  {
    std::lock_guard<std::mutex> lk(st->mu);
    if (st->stop || st->q.size() >= st->max_queue) {
      ++st->rejected;  // 满了或已停止：立刻拒绝，绝不等待
      return false;
    }
    st->q.push_back(std::move(task));
  }
  st->cv_task.notify_one();
  return true;
}

void ThreadPool::stop(int timeout_ms) {
  const std::shared_ptr<State> st = st_;
  if (st == nullptr || workers_.empty()) return;  // 没起过 / 已经停过

  {
    std::lock_guard<std::mutex> lk(st->mu);
    st->stop = true;
  }
  st->cv_task.notify_all();  // 队列非空时 worker 会继续排空，空了就退出

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0);
  bool clean = false;
  for (;;) {
    if (st->live.load(std::memory_order_acquire) == 0) {
      clean = true;
      break;
    }
    if (std::chrono::steady_clock::now() >= deadline) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (!clean) {
    std::lock_guard<std::mutex> lk(st->mu);
    st->abandoned = st->q.size();
    // 队列必须一起清空：worker 的退出条件是 stop && q.empty()，只置 stop 不清队列，
    // 被 detach 的线程会继续把剩余任务跑完，而那时调用方的对象可能已经析构（UAF）。
    st->q.clear();
    st->cv_task.notify_all();  // 唤醒还堵在 cv 上的 worker，让它们看到空队列后退出
  }

  for (auto& w : workers_) {
    if (!w.joinable()) continue;
    if (clean) {
      w.join();
    } else {
      w.detach();  // 线程还活着；State 由 shared_ptr 续命，析构安全
    }
  }
  workers_.clear();
  clean_ = clean;
}

bool ThreadPool::stopping() const {
  const std::shared_ptr<State> st = st_;
  if (st == nullptr) return true;
  std::lock_guard<std::mutex> lk(st->mu);
  return st->stop;
}

size_t ThreadPool::thread_count() const {
  const std::shared_ptr<State> st = st_;
  if (st == nullptr) return 0;
  std::lock_guard<std::mutex> lk(st->mu);
  return st->threads;
}

size_t ThreadPool::queue_depth() const {
  const std::shared_ptr<State> st = st_;
  if (st == nullptr) return 0;
  std::lock_guard<std::mutex> lk(st->mu);
  return st->q.size();
}

size_t ThreadPool::busy() const {
  const std::shared_ptr<State> st = st_;
  if (st == nullptr) return 0;
  std::lock_guard<std::mutex> lk(st->mu);
  return st->busy;
}

uint64_t ThreadPool::executed() const {
  const std::shared_ptr<State> st = st_;
  if (st == nullptr) return 0;
  std::lock_guard<std::mutex> lk(st->mu);
  return st->executed;
}

uint64_t ThreadPool::failed() const {
  const std::shared_ptr<State> st = st_;
  if (st == nullptr) return 0;
  std::lock_guard<std::mutex> lk(st->mu);
  return st->failed;
}

uint64_t ThreadPool::rejected() const {
  const std::shared_ptr<State> st = st_;
  if (st == nullptr) return 0;
  std::lock_guard<std::mutex> lk(st->mu);
  return st->rejected;
}

size_t ThreadPool::abandoned() const {
  const std::shared_ptr<State> st = st_;
  if (st == nullptr) return 0;
  std::lock_guard<std::mutex> lk(st->mu);
  return st->abandoned;
}

}  // namespace edge::thread
