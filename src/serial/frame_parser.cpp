#include "serial/frame_parser.h"

#include <chrono>
#include <cstring>

#include "common/crc16.h"

namespace edge {

namespace {
uint64_t mono_now_ns() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}
}  // namespace

FrameParser::FrameParser(size_t rx_cap) : cap_(rx_cap) {
  if (cap_ < kMaxFrameLen) {
    // 缓冲必须至少装得下一整帧，否则永远解析不出来
    cap_ = kMaxFrameLen;
  }
  buf_.reserve(cap_);
}

void FrameParser::reset() {
  buf_.clear();
  stats_ = ParseStats{};
}

void FrameParser::drop_front(size_t n) {
  if (n == 0) return;
  if (n >= buf_.size()) {
    buf_.clear();
    return;
  }
  buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(n));
}

bool FrameParser::scan_one(const FrameCallback& cb) {
  // 1. 定位 SOF；找不到就丢掉除最后 1 字节外的全部（尾部可能是半个 SOF）
  size_t i = 0;
  while (i + 1 < buf_.size() && !(buf_[i] == kSofHi && buf_[i + 1] == kSofLo)) {
    ++i;
  }
  if (i > 0) {
    drop_front(i);
    stats_.resync_bytes += i;
  }
  if (buf_.size() < 2) return false;
  if (!(buf_[0] == kSofHi && buf_[1] == kSofLo)) {
    // 只剩 1 字节且不是 SOF 首字节，等下一批数据
    return false;
  }

  // 2. 固定头长度不足，等更多数据
  if (buf_.size() < kHeaderLen) return false;

  // 3. LEN 上限
  const uint16_t len = read_le16(&buf_[kOffLen]);
  if (len > kMaxPayload) {
    drop_front(1);
    stats_.resync_bytes += 1;
    stats_.len_err += 1;
    return true;
  }

  // 4. 整帧是否到齐
  const size_t total = frame_len(len);
  if (buf_.size() < total) return false;

  // 5. CRC（覆盖 VER..PAYLOAD）
  const uint16_t crc_calc = crc16_ccitt_false(&buf_[kOffVer], crc_span(len));
  const uint16_t crc_recv = read_le16(&buf_[kOffPayload + len]);
  if (crc_calc != crc_recv) {
    drop_front(1);  // 只丢 1 字节，坏帧内部可能嵌着真帧头
    stats_.resync_bytes += 1;
    stats_.crc_err += 1;
    return true;
  }

  // 6. 版本
  const uint8_t ver = buf_[kOffVer];
  if (ver != kVer) {
    drop_front(total);  // 结构合法，整帧消费，不计入 resync
    stats_.ver_err += 1;
    return true;
  }

  // 7. 交付
  Frame f;
  f.ver = ver;
  f.type = buf_[kOffType];
  f.seq = read_le32(&buf_[kOffSeq]);
  f.payload_len = len;
  f.ts_mono_ns = mono_now_ns();
  if (len > 0) {
    std::memcpy(f.payload, &buf_[kOffPayload], len);
  }
  drop_front(total);
  stats_.frames_ok += 1;
  cb(f);
  return true;
}

size_t FrameParser::feed(const uint8_t* data, size_t n, const FrameCallback& cb) {
  if (n == 0 || data == nullptr) return 0;

  stats_.bytes_in += n;
  const uint64_t before = stats_.frames_ok;

  // 关键：按缓冲剩余空间分片喂入，每片喂完立刻解析。
  // 若像早期版本那样一次性 append(n) 再解析，当 n > cap_ 时会把尚未解析的
  // 完整帧当成"溢出"裁掉（4096 B 的 read 对 1024 B 缓冲，实测丢 3.5%）。
  size_t off = 0;
  while (off < n) {
    const size_t room = cap_ - buf_.size();
    if (room == 0) {
      // 缓冲全满仍无法成帧：这是真垃圾，丢 1 字节腾空间
      drop_front(1);
      stats_.resync_bytes += 1;
      stats_.buf_overflow += 1;
      continue;
    }
    size_t take = n - off;
    if (take > room) take = room;
    buf_.insert(buf_.end(), data + off, data + off + take);
    off += take;
    while (scan_one(cb)) {
      // scan_one 内部已推进缓冲
    }
  }
  return static_cast<size_t>(stats_.frames_ok - before);
}

}  // namespace edge
