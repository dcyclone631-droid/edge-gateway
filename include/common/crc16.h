#pragma once
//
// CRC-16/CCITT-FALSE
//   poly   = 0x1021
//   init   = 0xFFFF
//   refin  = false
//   refout = false
//   xorout = 0x0000
//   校验值： "123456789" -> 0x29B1
//
// 支持续算：把上一段的结果当 init 传入，等价于一次性计算拼接后的数据。
//
#include <cstddef>
#include <cstdint>

#include "common/protocol.h"

namespace edge {

uint16_t crc16_ccitt_false(const uint8_t* data, size_t len, uint16_t init = kCrcInit);

inline uint16_t crc16_extend(uint16_t crc, const uint8_t* data, size_t len) {
  return crc16_ccitt_false(data, len, crc);
}

}  // namespace edge
