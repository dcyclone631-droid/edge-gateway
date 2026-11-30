// 阶段 0 验收用：CRC 与帧编解码的固定向量
// 任一条失败，说明协议实现与 docs/protocol.md 已经不一致，禁止继续往下写。
#include <cstdint>
#include <cstdio>

#include "common/crc16.h"
#include "common/protocol.h"
#include "test_check.h"

using namespace edge;

namespace {

// docs/protocol.md 的示例帧：LEN=8, SEQ=1, PAYLOAD=01..08, CRC=0xF260（小端 60 F2）
constexpr uint8_t kSampleFrame[] = {
    0xAA, 0x55,              // SOF
    0x01,                    // VER
    0x01,                    // TYPE
    0x08, 0x00,              // LEN = 8
    0x01, 0x00, 0x00, 0x00,  // SEQ = 1
    0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,  // PAYLOAD
    0x60, 0xF2               // CRC = 0xF260
};
constexpr size_t kSampleLen = sizeof(kSampleFrame);

// 心跳帧：LEN=0, SEQ=0x01020304, CRC=0x2B6E
constexpr uint8_t kHeartbeat[] = {0x01, 0x01, 0x00, 0x00, 0x04, 0x03, 0x02, 0x01};
constexpr size_t kHeartbeatLen = sizeof(kHeartbeat);

}  // namespace

int main() {
  // 1. 空串：init 值即结果
  CHECK_EQ(crc16_ccitt_false(nullptr, 0), 0xFFFF);

  // 2. 标准校验值
  const uint8_t check_str[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
  CHECK_EQ(crc16_ccitt_false(check_str, sizeof(check_str)), 0x29B1);

  // 3. 单字节边界
  const uint8_t zero = 0x00;
  CHECK_EQ(crc16_ccitt_false(&zero, 1), 0xE1F0);

  // 4. 示例帧：CRC 覆盖 VER..PAYLOAD（不含 SOF，不含 CRC）
  CHECK_EQ(crc16_ccitt_false(kSampleFrame + kOffVer, crc_span(8)), 0xF260);
  CHECK_EQ(read_le16(kSampleFrame + kOffPayload + 8), 0xF260);

  // 5. 反例：若把 SOF 算进覆盖范围，会得到 0xFB42 —— 用来发现范围写错
  CHECK_EQ(crc16_ccitt_false(kSampleFrame, kSampleLen - kCrcLen), 0xFB42);
  CHECK(crc16_ccitt_false(kSampleFrame, kSampleLen - kCrcLen) != 0xF260);

  // 6. 续算等价于一次性计算（解析器分两段收数据时依赖此性质）
  const uint16_t part1 = crc16_ccitt_false(kSampleFrame + kOffVer, 8);
  CHECK_EQ(crc16_extend(part1, kSampleFrame + kOffVer + 8, 8), 0xF260);

  // 7. LEN=0 合法：整帧 12 B
  CHECK_EQ(crc16_ccitt_false(kHeartbeat, kHeartbeatLen), 0x2B6E);
  CHECK_EQ(frame_len(0), static_cast<size_t>(12));

  // 8. 帧字段可正确解出（阶段 0 的"样例帧可被测试代码解析"要求）
  CHECK(sof_at(kSampleFrame, kSampleLen));
  CHECK_EQ(read_le16(kSampleFrame + kOffLen), static_cast<uint16_t>(8));
  CHECK_EQ(read_le32(kSampleFrame + kOffSeq), static_cast<uint32_t>(1));
  CHECK_EQ(kSampleFrame[kOffVer], kVer);
  CHECK_EQ(kSampleFrame[kOffType], kTypeData);
  CHECK_EQ(frame_len(8), kSampleLen);

  // 9. 小端读写往返
  uint8_t tmp[4] = {};
  write_le16(tmp, 0xBEEF);
  CHECK_EQ(tmp[0], static_cast<uint8_t>(0xEF));
  CHECK_EQ(tmp[1], static_cast<uint8_t>(0xBE));
  CHECK_EQ(read_le16(tmp), static_cast<uint16_t>(0xBEEF));
  write_le32(tmp, 0xDEADBEEFu);
  CHECK_EQ(read_le32(tmp), static_cast<uint32_t>(0xDEADBEEFu));

  // 10. 边界常量自洽
  CHECK_EQ(kMaxFrameLen, static_cast<size_t>(524));
  CHECK_EQ(crc_span(kMaxPayload), static_cast<size_t>(8 + 512));

  return test::report("test_crc16");
}
