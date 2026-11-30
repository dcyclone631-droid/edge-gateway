#pragma once
//
// 帧协议常量 —— 唯一来源（single source of truth）
//
// 规则：docs/protocol.md 中的数值必须与本文件逐字一致。
//       改任何一处必须同时改另一处，否则视为 bug。
//
// 线上布局（小端）：
//   偏移 0  SOF      2 B  0xAA 0x55
//   偏移 2  VER      1 B  0x01
//   偏移 3  TYPE     1 B  0x01 数据 / 0x02 心跳
//   偏移 4  LEN      2 B  PAYLOAD 字节数，0..512
//   偏移 6  SEQ      4 B  递增序号
//   偏移 10 PAYLOAD  LEN B 不透明字节
//   偏移 10+LEN CRC16 2 B  覆盖 VER..PAYLOAD
//
#include <cstddef>
#include <cstdint>

namespace edge {

// ---- 帧头与版本 ----
inline constexpr uint8_t kSofHi = 0xAA;
inline constexpr uint8_t kSofLo = 0x55;
inline constexpr uint8_t kVer   = 0x01;

inline constexpr uint8_t kTypeData      = 0x01;
inline constexpr uint8_t kTypeHeartbeat = 0x02;

// ---- 长度 ----
inline constexpr size_t kHeaderLen   = 10;   // SOF+VER+TYPE+LEN+SEQ
inline constexpr size_t kTrailerLen  = 2;    // CRC16
inline constexpr size_t kMaxPayload  = 512;
inline constexpr size_t kMaxFrameLen = kHeaderLen + kMaxPayload + kTrailerLen;  // 524
inline constexpr size_t kRxBufferCap = 1024;  // 解析器接收缓冲上限（含垃圾字节）

// ---- 字段偏移 ----
inline constexpr size_t kOffSof     = 0;
inline constexpr size_t kOffVer     = 2;
inline constexpr size_t kOffType    = 3;
inline constexpr size_t kOffLen     = 4;
inline constexpr size_t kOffSeq     = 6;
inline constexpr size_t kOffPayload = 10;

// ---- TYPE_DATA 的 PAYLOAD 布局（LEN 必须等于 8）----
// ax/ay/az: int16 LE，单位 milli-g（1 g = 1000）
// heart_rate: uint8，bpm
// spo2: uint8，百分比
inline constexpr size_t kDataPayloadLen = 8;
inline constexpr size_t kDataOffAx        = 0;
inline constexpr size_t kDataOffAy        = 2;
inline constexpr size_t kDataOffAz        = 4;
inline constexpr size_t kDataOffHeartRate = 6;
inline constexpr size_t kDataOffSpo2      = 7;

// ---- CRC16/CCITT-FALSE ----
inline constexpr uint16_t kCrcPoly = 0x1021;
inline constexpr uint16_t kCrcInit = 0xFFFF;
inline constexpr size_t   kCrcLen  = 2;

// 整帧长度
constexpr size_t frame_len(size_t payload_len) { return kHeaderLen + payload_len + kTrailerLen; }
// CRC 覆盖长度：VER..PAYLOAD = 1+1+2+4+len
constexpr size_t crc_span(size_t payload_len) { return 8 + payload_len; }

// ---- 小端逐字段读写（禁止 struct 整块 memcpy）----
inline uint16_t read_le16(const uint8_t* p) {
  return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                               static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t read_le32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) |
         (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}
inline void write_le16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v & 0xFF);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}
inline void write_le32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v & 0xFF);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
  p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
  p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

// SOF 判断（按字节比较，不参与端序）
inline bool sof_at(const uint8_t* p, size_t n) {
  return n >= 2 && p[0] == kSofHi && p[1] == kSofLo;
}

}  // namespace edge
