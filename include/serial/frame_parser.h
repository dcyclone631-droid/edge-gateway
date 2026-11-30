#pragma once
//
// 可续传帧解析器
//
// 契约：
//   1. feed() 可被任意切分调用（1 字节一次、多帧一次都一样），返回值是本轮解析出的帧数。
//   2. 回调只在解析成功（SOF/LEN/VER/CRC 全通过）时触发，不会把半帧交出去。
//   3. 内部缓冲上限 kRxBufferCap，超出则丢最老字节并计 buf_overflow，绝不无限增长。
//   4. 任意错误后只丢 1 字节重扫，保证坏帧后面紧跟的好帧仍能被找到。
//   5. 不做业务解析：payload 原样交给上层。
//   6. 回调内不要重入 feed()。
//
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "common/protocol.h"

namespace edge {

struct Frame {
  uint8_t  ver = 0;
  uint8_t  type = 0;
  uint32_t seq = 0;
  uint16_t payload_len = 0;
  uint64_t ts_mono_ns = 0;  // 单调时钟，解析成功时刻
  uint8_t  payload[kMaxPayload] = {};
};

// 统计口径与 docs/protocol.md 的异常处理表一一对应
struct ParseStats {
  uint64_t bytes_in = 0;       // 累计喂入字节
  uint64_t frames_ok = 0;      // 成功解析帧数
  uint64_t crc_err = 0;        // CRC 不符次数
  uint64_t len_err = 0;        // LEN 超上限次数
  uint64_t ver_err = 0;        // 版本不符次数（CRC 已通过）
  uint64_t resync_bytes = 0;   // 为重新同步丢弃的字节数（含垃圾字节）
  uint64_t buf_overflow = 0;   // 缓冲满触发的裁剪次数
};

using FrameCallback = std::function<void(const Frame&)>;

class FrameParser {
 public:
  explicit FrameParser(size_t rx_cap = kRxBufferCap);
  ~FrameParser() = default;

  FrameParser(const FrameParser&) = delete;
  FrameParser& operator=(const FrameParser&) = delete;

  // 返回本轮解析出的完整帧数量
  size_t feed(const uint8_t* data, size_t n, const FrameCallback& cb);

  const ParseStats& stats() const { return stats_; }
  size_t buffered() const { return buf_.size(); }
  size_t capacity() const { return cap_; }

  // 清空缓冲与统计
  void reset();

 private:
  void drop_front(size_t n);
  // 尝试从缓冲头部解出一帧；返回 true 表示有进展（可继续循环）
  bool scan_one(const FrameCallback& cb);

  std::vector<uint8_t> buf_;
  size_t cap_;
  ParseStats stats_;
};

}  // namespace edge
