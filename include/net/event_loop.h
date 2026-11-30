#pragma once
//
// epoll 封装（ET 模式）
//
// 契约：
//   1. 所有 fd 必须以非阻塞方式注册，回调里读写都要循环到 EAGAIN。
//   2. epoll_event.data 里编码 (gen << 32 | fd)：fd 被关闭复用后，旧事件因 gen
//      不匹配被丢弃，避免「旧事件投到新连接」。
//   3. 回调里禁止直接销毁拥有者对象；请标记关闭 + 交给延迟关闭队列。
//   4. del() 会同时摘掉回调，因此同一批事件里后续的该 fd 事件会被安全跳过。
//
#include <sys/epoll.h>

#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace edge {

class EventLoop {
 public:
  using Handler = std::function<void(uint32_t events)>;

  EventLoop() = default;
  ~EventLoop();

  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;

  bool init(int max_events = 1024);
  int epfd() const { return epfd_; }

  bool add(int fd, uint32_t events, Handler h);
  bool mod(int fd, uint32_t events);
  bool del(int fd);

  void run();
  void stop() { running_ = false; }
  bool running() const { return running_; }

  // 每轮 epoll_wait 之后调用（用于打印统计、检查退出条件）
  void set_iteration_hook(std::function<void()> hook) { iteration_hook_ = std::move(hook); }

  size_t size() const { return entries_.size(); }

 private:
  struct Entry {
    Handler handler;
    uint32_t gen = 0;
  };

  static uint64_t encode(int fd, uint32_t gen) {
    return (static_cast<uint64_t>(gen) << 32) | static_cast<uint32_t>(fd);
  }

  int epfd_ = -1;
  bool running_ = false;
  uint32_t next_gen_ = 1;
  std::vector<epoll_event> events_;
  std::unordered_map<int, Entry> entries_;
  std::function<void()> iteration_hook_;
};

}  // namespace edge
