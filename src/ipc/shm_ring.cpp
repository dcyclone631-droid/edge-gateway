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

timespec deadline_after_ms(int timeout_ms) {
  timespec ts{};
  ::clock_gettime(CLOCK_REALTIME, &ts);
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
  if (::fstat(fd, &st) != 0) {
    const int e = errno;
    ::close(fd);
    errno = e;
    return fail(errmsg("fstat"));
  }
  if (static_cast<size_t>(st.st_size) < kShmTotalBytes) {
    ::close(fd);
    return fail("共享内存尺寸不符（对端版本不同？）");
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
  if (hdr_->magic != kShmMagic || hdr_->version != kShmVersion ||
      hdr_->capacity != kShmSlots || hdr_->slot_size != kShmSlotBytes) {
    reset_members();
    ::munmap(p, kShmTotalBytes);
    return fail("magic/version/capacity 不匹配，队列不可用");
  }
  slots_ = reinterpret_cast<Slot*>(static_cast<char*>(p) + sizeof(ShmHeader));

  sem_items_ = ::sem_open(items_name_.c_str(), 0);
  if (sem_items_ == SEM_FAILED) {
    sem_items_ = nullptr;
    reset_members();
    ::munmap(p, kShmTotalBytes);
    return fail(errmsg("sem_open items（生产者没起来？）"));
  }
  sem_slots_ = ::sem_open(slots_name_.c_str(), 0);
  if (sem_slots_ == SEM_FAILED) {
    sem_slots_ = nullptr;
    ::sem_close(sem_items_);
    sem_items_ = nullptr;
    reset_members();
    ::munmap(p, kShmTotalBytes);
    return fail(errmsg("sem_open slots"));
  }

  last_error_.clear();
  return true;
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
      rc = ::sem_timedwait(sem_items_, &ts);
    } while (rc != 0 && errno == EINTR);
  }
  if (rc != 0) return false;  // 超时

  // acquire：与生产者的 release 配对，确保读到完整槽位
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
