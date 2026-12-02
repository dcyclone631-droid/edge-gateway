#pragma once
//
// 固定线程池（有界任务队列）
//
// 契约：
//   1. 线程数启动后固定，不伸缩；默认 min(4, hardware_concurrency)。
//   2. 任务队列有界：满时 submit() 立即返回 false，由调用方降级（网关回 503）。
//      **永不阻塞 Reactor，也永不无界堆积**——这是背压的第一道闸。
//   3. 任务体必须是纯内存工作，自带数据（值捕获）；不得引用调用方栈对象、
//      不得持有 socket fd、不得触碰 Reactor 独占的状态。
//      **需要跨线程共享的对象必须按值持有**（如 shared_ptr），不能靠捕获调用方的
//      this 去访问成员——stop 超时会 detach，那时调用方可能已经析构。
//   4. stop(timeout_ms) 停止收新任务 → 排空队列 → 限时 join。超时未退出的线程
//      直接 detach（worker 持有 shared_ptr 状态，析构安全），exited_clean() 报告 false。
//   5. 析构等价于 stop()，不要在 worker 里析构 pool。
//
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace edge::thread {

class ThreadPool {
 public:
  using Task = std::function<void()>;

  ThreadPool() = default;
  ~ThreadPool();

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  // min(4, hardware_concurrency)，且至少 1
  static size_t default_threads();

  // threads=0 用 default_threads()；max_queue=0 非法（必须有界）
  bool start(size_t threads, size_t max_queue);
  bool submit(Task task);
  void stop(int timeout_ms = 2000);

  bool started() const { return st_ != nullptr; }
  bool stopping() const;
  size_t thread_count() const;
  size_t queue_depth() const;
  size_t busy() const;          // 正在执行任务的线程数
  uint64_t executed() const;    // 已执行完的任务数
  uint64_t rejected() const;    // 因队列满/已停止被拒的任务数
  uint64_t failed() const;      // 任务体抛出异常的次数（已被兜底，不影响进程）
  size_t abandoned() const;     // stop 超时时仍未执行的任务数
  bool exited_clean() const { return clean_; }

 private:
  struct State;
  static void worker_loop(const std::shared_ptr<State>& st);

  std::shared_ptr<State> st_;
  std::vector<std::thread> workers_;
  bool clean_ = true;
};

}  // namespace edge::thread
