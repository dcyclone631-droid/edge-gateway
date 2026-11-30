#include "common/crc16.h"

namespace {

struct CrcTable {
  uint16_t v[256];
};

// 编译期生成 256 项查表，运行期只做查表，不做逐位循环
constexpr CrcTable make_crc_table() {
  CrcTable t{};
  for (int i = 0; i < 256; ++i) {
    uint16_t crc = static_cast<uint16_t>(static_cast<uint16_t>(i) << 8);
    for (int bit = 0; bit < 8; ++bit) {
      if ((crc & 0x8000u) != 0) {
        crc = static_cast<uint16_t>(static_cast<uint16_t>(crc << 1) ^ edge::kCrcPoly);
      } else {
        crc = static_cast<uint16_t>(crc << 1);
      }
    }
    t.v[i] = crc;
  }
  return t;
}

constexpr CrcTable kTable = make_crc_table();

}  // namespace

namespace edge {

uint16_t crc16_ccitt_false(const uint8_t* data, size_t len, uint16_t init) {
  uint16_t crc = init;
  for (size_t i = 0; i < len; ++i) {
    const uint16_t idx = static_cast<uint16_t>((crc >> 8) ^ data[i]);
    crc = static_cast<uint16_t>(static_cast<uint16_t>(crc << 8) ^ kTable.v[idx]);
  }
  return crc;
}

}  // namespace edge
