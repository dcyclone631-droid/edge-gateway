#pragma once
//
// 跨进程 SPSC（单生产者-单消费者）环形队列
//
// 契约：
//   1. 只允许一个生产者进程 + 一个消费者进程。多生产者会破坏索引推进。
//   2. push 永不阻塞：队列满时丢弃**新帧**并 dropped++，因为采集进程不能被背压拖死。
//   3. pop 支持超时（sem_timedwait），超时返回 false 且 errno 无关。
//   4. 数据可见性靠 write_idx 的 release/acquire；信号量只做计数，不替代内存序。
//   5. create() 会先清掉同名残留（崩溃后重启不会卡在旧信号量上）。
//   6. destroy() 由生产者调用（shm_unlink + sem_unlink）；消费者只 close()。
//
#include <semaphore.h>

#include <cstdint>
#include <string>

#include "ipc/shm_layout.h"

namespace edge::ipc {

class ShmRing {
 public:
  ShmRing() = default;
  ~ShmRing();

  ShmRing(const ShmRing&) = delete;
  ShmRing& operator=(const ShmRing&) = delete;

  // 生产者：创建并初始化（清残留 -> shm_open O_EXCL -> ftruncate -> mmap -> 两个信号量）
  bool create(const std::string& base);
  // 消费者：挂到已有队列（校验 magic/version/capacity）
  bool open(const std::string& base);

  void close();    // munmap + sem_close，不动文件
  void destroy();  // close + unlink 共享内存与信号量

  bool push(const Sample& s);
  bool pop(Sample& out, int timeout_ms = 1000);

  bool valid() const { return hdr_ != nullptr; }
  uint64_t dropped() const;
  uint64_t write_seq() const;
  uint64_t read_seq() const;
  uint64_t pending() const;  // 已写入未读走
  uint32_t capacity() const;

  const std::string& last_error() const { return last_error_; }
  const std::string& base() const { return base_; }

  // 同名对象是否已被替换。生产者重启时会先 unlink 再 O_EXCL 新建，inode 随之改变；
  // 消费者手里的映射仍然有效、但永远收不到新数据（表现是 /api/latest 静默停更）。
  // open() 时记下 dev/ino，之后比对即可发现。
  // stat 失败（对象已被 unlink、尚未重建）返回 false——此时继续读旧映射是既定行为，
  // 见 docs/protocol.md 的消费者契约。
  bool instance_changed() const;

  // 清掉某个 base 的残留（共享内存 + 两个信号量），返回实际清理个数
  static int cleanup_stale(const std::string& base);
  static std::string shm_path(const std::string& base);  // /dev/shm/<base>

 private:
  Slot* slot_at(uint64_t idx) {
    return slots_ + static_cast<size_t>(idx & kShmSlotMask);
  }
  void reset_members();
  bool fail(const std::string& msg);

  ShmHeader* hdr_ = nullptr;
  unsigned long long dev_ = 0;  // open() 时记下的设备号与 inode，用于识别实例更换
  unsigned long long ino_ = 0;
  Slot* slots_ = nullptr;
  void* map_ = nullptr;
  size_t map_len_ = 0;
  sem_t* sem_items_ = nullptr;
  sem_t* sem_slots_ = nullptr;
  std::string base_;
  std::string shm_name_;
  std::string items_name_;
  std::string slots_name_;
  std::string last_error_;
};

}  // namespace edge::ipc
