#pragma once
//
// 共享内存布局（阶段 2；布局在此冻结）
//
// 约束：
//   - 只放 POD / 定长数组，禁止 std::string、虚函数对象、STL 容器
//   - 跨进程用 std::atomic，必须 lock-free
//   - 容量取 2 的幂，索引用掩码取模
//   - create 时按 magic/version 校验，不匹配直接 unlink 重建
//
// 命名（base 由 --shm 传入，默认 edge-gateway）：
//   /dev/shm/<base>           共享内存
//   /dev/shm/sem.<base>-items 已填充槽位数（消费者等它）
//   /dev/shm/sem.<base>-slots 空闲槽位数（生产者等它）
//
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "common/protocol.h"

namespace edge::ipc {

inline constexpr uint32_t kShmMagic    = 0x45444757u;  // 'EDGW'
inline constexpr uint32_t kShmVersion  = 1u;
inline constexpr uint32_t kShmSlots    = 1024u;        // 必须是 2 的幂
inline constexpr uint32_t kShmSlotMask = kShmSlots - 1u;

struct Slot {
  uint32_t len;         // payload 实际长度，0..kMaxPayload
  uint32_t flags;       // 预留
  uint64_t seq;         // 帧序号
  uint64_t ts_mono_ns;  // 采集侧单调时钟
  uint8_t  payload[edge::kMaxPayload];
};

// 队列里流动的业务数据（与队列元数据解耦，上层可直接用）
struct Sample {
  uint32_t len = 0;
  uint64_t seq = 0;
  uint64_t ts_mono_ns = 0;
  uint8_t  payload[edge::kMaxPayload] = {};
};

struct ShmHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t capacity;
  uint32_t slot_size;
  alignas(64) std::atomic<uint64_t> dropped;    // 队列满丢弃的帧数
  alignas(64) std::atomic<uint64_t> write_idx;  // 生产者推进（松弛读、release 写）
  alignas(64) std::atomic<uint64_t> read_idx;   // 消费者推进（acquire 读、release 写）
};

inline constexpr size_t kShmHeaderBytes = sizeof(ShmHeader);
inline constexpr size_t kShmSlotBytes   = sizeof(Slot);
inline constexpr size_t kShmTotalBytes  = kShmHeaderBytes + kShmSlotBytes * kShmSlots;

static_assert(std::atomic<uint64_t>::is_always_lock_free, "共享内存需要 64 位原子无锁");
static_assert((kShmSlots & kShmSlotMask) == 0, "slot 数必须是 2 的幂");
static_assert(kShmSlotBytes >= edge::kMaxPayload, "slot 必须能放下最大 payload");
static_assert(kShmTotalBytes < (1u << 24), "共享内存别超过 16 MB");

}  // namespace edge::ipc
