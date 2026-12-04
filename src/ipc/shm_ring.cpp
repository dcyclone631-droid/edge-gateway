#include "ipc/shm_ring.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace edge::ipc {

namespace {

std::string errmsg(const char* what) {
  return std::string(what) + ": " + std::strerror(errno);
}

// 用 CLOCK_MONOTONIC：墙钟被 NTP 校正或手动回拨时，超时不该跟着变长变短。
// 配合 sem_clockwait 才成立——老的 sem_timedwait 固定按 CLOCK_REALTIME 计时。
timespec deadline_after_ms(int timeout_ms) {
  timespec ts{};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  ts.tv_sec += timeout_ms / 1000;
  ts.tv_nsec += static_cast<long>(timeout_ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec += 1;
    ts.tv_nsec -= 1000000000L;
  }
  return ts;
}

bool bad_base(const std::string& base) {
  return base.empty() || base.find('/') != std::string::npos || base.size() > 64;
}

}  // namespace

ShmRing::~ShmRing() { close(); }

void ShmRing::reset_members() {
  dev_ = 0;
  ino_ = 0;
  hdr_ = nullptr;
  slots_ = nullptr;
  map_ = nullptr;
  map_len_ = 0;
  sem_items_ = nullptr;
  sem_slots_ = nullptr;
}

bool ShmRing::fail(const std::string& msg) {
  last_error_ = msg;
  return false;
}

std::string ShmRing::shm_path(const std::string& base) { return "/dev/shm/" + base; }

int ShmRing::cleanup_stale(const std::string& base) {
  if (bad_base(base)) return 0;
  int n = 0;
  const std::string a = "/" + base;
  const std::string b = "/" + base + "-items";
  const std::string c = "/" + base + "-slots";
  if (::shm_unlink(a.c_str()) == 0) ++n;
  if (::sem_unlink(b.c_str()) == 0) ++n;
  if (::sem_unlink(c.c_str()) == 0) ++n;
  return n;
}

bool ShmRing::create(const std::string& base) {
  close();
  if (bad_base(base)) return fail("base 名非法（非空、不含 /、长度 ≤ 64）");

  // 崩溃残留会让 shm_open(O_EXCL) 失败、或让消费者挂到旧信号量上，先清一遍
  cleanup_stale(base);

  base_ = base;
  shm_name_ = "/" + base;
  items_name_ = "/" + base + "-items";
  slots_name_ = "/" + base + "-slots";

  const size_t total = kShmTotalBytes;
  const int fd = ::shm_open(shm_name_.c_str(), O_CREAT | O_EXCL | O_RDWR, 0660);
  if (fd < 0) return fail(errmsg("shm_open"));
  if (::ftruncate(fd, static_cast<off_t>(total)) != 0) {
    const int e = errno;
    ::close(fd);
    ::shm_unlink(shm_name_.c_str());
    errno = e;
    return fail(errmsg("ftruncate"));
  }
  void* p = ::mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  const int mmap_errno = errno;
  ::close(fd);
  if (p == MAP_FAILED) {
    ::shm_unlink(shm_name_.c_str());
    errno = mmap_errno;
    return fail(errmsg("mmap"));
  }

  map_ = p;
  map_len_ = total;
  hdr_ = static_cast<ShmHeader*>(p);
  // 共享内存里没有构造函数，字段逐个显式初始化
  hdr_->magic = kShmMagic;
  hdr_->version = kShmVersion;
  hdr_->capacity = kShmSlots;
  hdr_->slot_size = static_cast<uint32_t>(kShmSlotBytes);
  hdr_->dropped.store(0, std::memory_order_relaxed);
  hdr_->write_idx.store(0, std::memory_order_relaxed);
  hdr_->read_idx.store(0, std::memory_order_relaxed);
  slots_ = reinterpret_cast<Slot*>(static_cast<char*>(p) + sizeof(ShmHeader));

  sem_items_ = ::sem_open(items_name_.c_str(), O_CREAT | O_EXCL, 0660, 0);
  if (sem_items_ == SEM_FAILED) {
    sem_items_ = nullptr;
    const int e = errno;
    destroy();
    errno = e;
    return fail(errmsg("sem_open items"));
  }
  sem_slots_ = ::sem_open(slots_name_.c_str(), O_CREAT | O_EXCL, 0660, kShmSlots);
  if (sem_slots_ == SEM_FAILED) {
    sem_slots_ = nullptr;
    const int e = errno;
    destroy();
    errno = e;
    return fail(errmsg("sem_open slots"));
  }

  last_error_.clear();
  return true;
}

bool ShmRing::open(const std::string& base) {
  close();
  if (bad_base(base)) return fail("base 名非法（非空、不含 /、长度 ≤ 64）");

  base_ = base;
  shm_name_ = "/" + base;
  items_name_ = "/" + base + "-items";
  slots_name_ = "/" + base + "-slots";

  const int fd = ::shm_open(shm_name_.c_str(), O_RDWR, 0);
  if (fd < 0) return fail(errmsg("shm_open(attach)"));

  struct stat st{};
  // create() 先 shm_open(O_CREAT) 再 ftruncate；消费者可能正好卡在中间，看到 size==0。
  // 尺寸校验因此也要退避重试，不能一读到 0 就判「版本不同」——那样会绕过下面的 attach 重试。
  bool sized = false;
  for (int attempt = 0; attempt < 20; ++attempt) {
    if (::fstat(fd, &st) != 0) {
      const int e = errno;
      ::close(fd);
      errno = e;
      return fail(errmsg("fstat"));
    }
    if (static_cast<size_t>(st.st_size) >= kShmTotalBytes) {
      sized = true;
      break;
    }
    ::usleep(10000);
  }
  if (!sized) {
    ::close(fd);
    return fail("共享内存尺寸不符（对端版本不同？或 create 侧还没 ftruncate）");
  }

  void* p = ::mmap(nullptr, kShmTotalBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  const int mmap_errno = errno;
  ::close(fd);
  if (p == MAP_FAILED) {
    errno = mmap_errno;
    return fail(errmsg("mmap"));
  }

  map_ = p;
  map_len_ = kShmTotalBytes;
  hdr_ = static_cast<ShmHeader*>(p);
  slots_ = reinterpret_cast<Slot*>(static_cast<char*>(p) + sizeof(ShmHeader));

  // create() 的顺序是「建 shm → 写 header → 建信号量」。消费端如果卡在中间挂上来，
  // 会看到 magic 还是 0，或者信号量还没建出来。退避重试 200 ms，把启动快慢和真故障分开。
  auto try_attach = [&]() -> bool {
    if (hdr_->magic != kShmMagic || hdr_->version != kShmVersion ||
        hdr_->capacity != kShmSlots || hdr_->slot_size != kShmSlotBytes) {
      return false;
    }
    sem_t* items = ::sem_open(items_name_.c_str(), 0);
    if (items == SEM_FAILED) return false;
    sem_t* slots = ::sem_open(slots_name_.c_str(), 0);
    if (slots == SEM_FAILED) {
      ::sem_close(items);
      return false;
    }
    sem_items_ = items;
    sem_slots_ = slots;
    return true;
  };

  bool attached = false;
  for (int attempt = 0; attempt < 20 && !attached; ++attempt) {
    attached = try_attach();
    if (!attached) ::usleep(10000);
  }
  if (!attached) {
    reset_members();
    ::munmap(p, kShmTotalBytes);
    return fail("队列未就绪（等 200 ms 后 magic 仍不匹配或信号量缺失）");
  }

  // 记住此刻的身份，之后用于发现「同名对象被换掉」。用上面 fstat 的结果即可——
  // 那就是本次打开的这份 shm 的 dev/ino，不必再 stat 一次。
  dev_ = static_cast<unsigned long long>(st.st_dev);
  ino_ = static_cast<unsigned long long>(st.st_ino);

  last_error_.clear();
  return true;
}

bool ShmRing::instance_changed() const {
  if (hdr_ == nullptr || base_.empty() || ino_ == 0) return false;
  struct stat st {};
  if (::stat(shm_path(base_).c_str(), &st) != 0) return false;  // 已 unlink：映射仍可用
  return static_cast<unsigned long long>(st.st_dev) != dev_ ||
         static_cast<unsigned long long>(st.st_ino) != ino_;
}

void ShmRing::close() {
  if (sem_items_ != nullptr) {
    ::sem_close(sem_items_);
    sem_items_ = nullptr;
  }
  if (sem_slots_ != nullptr) {
    ::sem_close(sem_slots_);
    sem_slots_ = nullptr;
  }
  if (map_ != nullptr) {
    ::munmap(map_, map_len_);
  }
  reset_members();
}

void ShmRing::destroy() {
  const std::string shm = shm_name_;
  const std::string it = items_name_;
  const std::string sl = slots_name_;
  close();
  if (!shm.empty()) ::shm_unlink(shm.c_str());
  if (!it.empty()) ::sem_unlink(it.c_str());
  if (!sl.empty()) ::sem_unlink(sl.c_str());
}

bool ShmRing::push(const Sample& s) {
  if (!valid() || sem_slots_ == nullptr) return false;
  if (s.len > edge::kMaxPayload) return false;

  int rc;
  do {
    rc = ::sem_trywait(sem_slots_);
  } while (rc != 0 && errno == EINTR);

  if (rc != 0) {
    // 队列满：丢新帧，绝不阻塞采集
    if (errno == EAGAIN) {
      hdr_->dropped.fetch_add(1, std::memory_order_relaxed);
    }
    return false;
  }

  const uint64_t w = hdr_->write_idx.load(std::memory_order_relaxed);
  Slot* slot = slot_at(w);
  slot->len = s.len;
  slot->flags = 0;
  slot->seq = s.seq;
  slot->ts_mono_ns = s.ts_mono_ns;
  if (s.len > 0) std::memcpy(slot->payload, s.payload, s.len);

  // release：保证槽位内容先于索引对消费者可见
  hdr_->write_idx.store(w + 1, std::memory_order_release);
  ::sem_post(sem_items_);
  return true;
}

bool ShmRing::pop(Sample& out, int timeout_ms) {
  if (!valid() || sem_items_ == nullptr) return false;

  int rc;
  if (timeout_ms < 0) {
    do {
      rc = ::sem_wait(sem_items_);
    } while (rc != 0 && errno == EINTR);
  } else {
    timespec ts = deadline_after_ms(timeout_ms);
    do {
      rc = ::sem_clockwait(sem_items_, CLOCK_MONOTONIC, &ts);
    } while (rc != 0 && errno == EINTR);
  }
  if (rc != 0) return false;  // 超时

  // read_idx 只有消费者自己写，这里的 acquire 并不与生产者的 release 配对
  // （生产者 release 的是 write_idx）。槽位内容的可见性靠 sem_wait/sem_post 那一对
  // 内核操作保证；保留 acquire 只是把读序钉死，代价可以忽略。
  const uint64_t r = hdr_->read_idx.load(std::memory_order_acquire);
  const Slot* slot = slot_at(r);
  out.len = slot->len > edge::kMaxPayload ? 0 : slot->len;
  out.seq = slot->seq;
  out.ts_mono_ns = slot->ts_mono_ns;
  if (out.len > 0) std::memcpy(out.payload, slot->payload, out.len);

  hdr_->read_idx.store(r + 1, std::memory_order_release);
  ::sem_post(sem_slots_);
  return true;
}

uint64_t ShmRing::dropped() const {
  return hdr_ ? hdr_->dropped.load(std::memory_order_relaxed) : 0;
}

uint64_t ShmRing::write_seq() const {
  return hdr_ ? hdr_->write_idx.load(std::memory_order_acquire) : 0;
}

uint64_t ShmRing::read_seq() const {
  return hdr_ ? hdr_->read_idx.load(std::memory_order_acquire) : 0;
}

uint64_t ShmRing::pending() const { return write_seq() - read_seq(); }

uint32_t ShmRing::capacity() const { return hdr_ ? hdr_->capacity : 0; }

}  // namespace edge::ipc
