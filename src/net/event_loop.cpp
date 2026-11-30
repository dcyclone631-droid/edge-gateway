#include "net/event_loop.h"

#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace edge {

EventLoop::~EventLoop() {
  if (epfd_ >= 0) {
    ::close(epfd_);
    epfd_ = -1;
  }
}

bool EventLoop::init(int max_events) {
  epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
  if (epfd_ < 0) {
    std::fprintf(stderr, "[loop] epoll_create1: %s\n", std::strerror(errno));
    return false;
  }
  events_.resize(static_cast<size_t>(max_events > 0 ? max_events : 1024));
  return true;
}

bool EventLoop::add(int fd, uint32_t events, Handler h) {
  if (epfd_ < 0 || fd < 0) return false;
  const uint32_t gen = next_gen_++;
  epoll_event ev{};
  ev.events = events;
  ev.data.u64 = encode(fd, gen);
  if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
    std::fprintf(stderr, "[loop] epoll_ctl ADD fd=%d: %s\n", fd, std::strerror(errno));
    return false;
  }
  entries_[fd] = Entry{std::move(h), gen};
  return true;
}

bool EventLoop::mod(int fd, uint32_t events) {
  auto it = entries_.find(fd);
  if (it == entries_.end()) return false;
  epoll_event ev{};
  ev.events = events;
  ev.data.u64 = encode(fd, it->second.gen);
  if (::epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev) != 0) {
    return false;
  }
  return true;
}

bool EventLoop::del(int fd) {
  if (epfd_ < 0 || fd < 0) return false;
  ::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
  return entries_.erase(fd) > 0;
}

void EventLoop::run() {
  running_ = true;
  while (running_) {
    const int n = ::epoll_wait(epfd_, events_.data(), static_cast<int>(events_.size()), 100);
    if (n < 0) {
      if (errno == EINTR) continue;  // 信号由 signalfd 处理，这里只是被打断
      std::fprintf(stderr, "[loop] epoll_wait: %s\n", std::strerror(errno));
      break;
    }
    for (int i = 0; i < n; ++i) {
      const uint64_t key = events_[i].data.u64;
      const int fd = static_cast<int>(key & 0xFFFFFFFFu);
      const uint32_t gen = static_cast<uint32_t>(key >> 32);
      auto it = entries_.find(fd);
      if (it == entries_.end()) continue;      // 已关闭
      if (it->second.gen != gen) continue;     // fd 已复用，旧事件丢弃
      // 拷贝一份 handler，避免回调里 del() 让 it 失效
      const Handler h = it->second.handler;
      if (h) h(events_[i].events);
    }
    if (iteration_hook_) iteration_hook_();
  }
}

}  // namespace edge
