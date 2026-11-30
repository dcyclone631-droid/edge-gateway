// 阶段 1 验收：半帧、粘包、坏 CRC、超长 LEN、垃圾字节、10 万帧
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

#include "common/crc16.h"
#include "common/protocol.h"
#include "serial/frame_parser.h"
#include "test_check.h"

using namespace edge;

namespace {

std::vector<uint8_t> bytes_of(size_t n, uint8_t start = 1) {
  std::vector<uint8_t> v(n);
  for (size_t i = 0; i < n; ++i) v[i] = static_cast<uint8_t>(start + i);
  return v;
}

// 按协议规范造帧；crc_flip 用于造坏 CRC
std::vector<uint8_t> make_frame(uint32_t seq, const std::vector<uint8_t>& payload,
                                uint8_t type = kTypeData, uint8_t ver = kVer,
                                bool crc_flip = false) {
  std::vector<uint8_t> f;
  f.reserve(frame_len(payload.size()));
  uint8_t tmp[4];
  f.push_back(kSofHi);
  f.push_back(kSofLo);
  f.push_back(ver);
  f.push_back(type);
  write_le16(tmp, static_cast<uint16_t>(payload.size()));
  f.push_back(tmp[0]);
  f.push_back(tmp[1]);
  write_le32(tmp, seq);
  f.insert(f.end(), tmp, tmp + 4);
  f.insert(f.end(), payload.begin(), payload.end());
  uint16_t crc = crc16_ccitt_false(f.data() + kOffVer, crc_span(payload.size()));
  if (crc_flip) crc ^= 0x0001;
  write_le16(tmp, crc);
  f.push_back(tmp[0]);
  f.push_back(tmp[1]);
  return f;
}

struct Collector {
  std::vector<Frame> frames;
  void operator()(const Frame& f) { frames.push_back(f); }
};

bool same_payload(const Frame& f, const std::vector<uint8_t>& p) {
  if (f.payload_len != p.size()) return false;
  for (size_t i = 0; i < p.size(); ++i) {
    if (f.payload[i] != p[i]) return false;
  }
  return true;
}

const std::vector<uint8_t> kPayload8 = bytes_of(8);

}  // namespace

int main() {
  // ---------- 1. 单帧一次到达 ----------
  {
    FrameParser p;
    Collector c;
    const auto f = make_frame(1, kPayload8);
    const size_t got = p.feed(f.data(), f.size(), std::ref(c));
    CHECK_EQ(got, static_cast<size_t>(1));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(1));
    CHECK(same_payload(c.frames[0], kPayload8));
    CHECK_EQ(c.frames[0].seq, static_cast<uint32_t>(1));
    CHECK_EQ(p.stats().frames_ok, static_cast<uint64_t>(1));
    CHECK_EQ(p.stats().crc_err, static_cast<uint64_t>(0));
    CHECK_EQ(p.buffered(), static_cast<size_t>(0));
  }

  // ---------- 2. 任意两段切分 ----------
  {
    const auto f = make_frame(7, kPayload8);
    bool all_ok = true;
    for (size_t cut = 1; cut < f.size(); ++cut) {
      FrameParser p;
      Collector c;
      p.feed(f.data(), cut, std::ref(c));
      p.feed(f.data() + cut, f.size() - cut, std::ref(c));
      if (c.frames.size() != 1 || !same_payload(c.frames[0], kPayload8) ||
          c.frames[0].seq != 7) {
        all_ok = false;
        std::fprintf(stderr, "  切分点 %zu 失败\n", cut);
      }
    }
    CHECK(all_ok);
  }

  // ---------- 3. 逐字节喂入 ----------
  {
    FrameParser p;
    Collector c;
    const auto f = make_frame(9, kPayload8);
    for (uint8_t b : f) p.feed(&b, 1, std::ref(c));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(1));
    CHECK(same_payload(c.frames[0], kPayload8));
    CHECK_EQ(p.stats().resync_bytes, static_cast<uint64_t>(0));
  }

  // ---------- 4. 粘包：三帧一次到达 ----------
  {
    FrameParser p;
    Collector c;
    std::vector<uint8_t> blob;
    for (uint32_t s = 1; s <= 3; ++s) {
      const auto f = make_frame(s, kPayload8);
      blob.insert(blob.end(), f.begin(), f.end());
    }
    const size_t got = p.feed(blob.data(), blob.size(), std::ref(c));
    CHECK_EQ(got, static_cast<size_t>(3));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(3));
    CHECK_EQ(c.frames[0].seq, static_cast<uint32_t>(1));
    CHECK_EQ(c.frames[1].seq, static_cast<uint32_t>(2));
    CHECK_EQ(c.frames[2].seq, static_cast<uint32_t>(3));
  }

  // ---------- 5. 坏 CRC：拒绝并计数，紧随其后的好帧仍能解析 ----------
  {
    FrameParser p;
    Collector c;
    const auto bad = make_frame(11, kPayload8, kTypeData, kVer, true);
    const auto good = make_frame(12, kPayload8);
    p.feed(bad.data(), bad.size(), std::ref(c));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(0));
    CHECK_EQ(p.stats().crc_err, static_cast<uint64_t>(1));
    p.feed(good.data(), good.size(), std::ref(c));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(1));
    CHECK_EQ(c.frames[0].seq, static_cast<uint32_t>(12));
  }

  // ---------- 6. 超长 LEN：拒绝且不分配巨量内存 ----------
  {
    FrameParser p;
    Collector c;
    std::vector<uint8_t> bogus = {kSofHi, kSofLo, kVer, kTypeData, 0xFF, 0xFF, 1, 0, 0, 0};
    p.feed(bogus.data(), bogus.size(), std::ref(c));
    CHECK_EQ(p.stats().len_err, static_cast<uint64_t>(1));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(0));
    CHECK(p.buffered() <= p.capacity());

    const auto good = make_frame(13, kPayload8);
    p.feed(good.data(), good.size(), std::ref(c));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(1));
  }

  // ---------- 7. 帧间随机垃圾字节（含孤立 0xAA）----------
  {
    FrameParser p;
    Collector c;
    const auto good = make_frame(21, kPayload8);
    std::vector<uint8_t> noise = {0x00, 0xAA, 0x13, 0xAA, 0xAA, 0x37, 0x55, 0xAA};
    std::vector<uint8_t> blob = noise;
    blob.insert(blob.end(), good.begin(), good.end());

    p.feed(blob.data(), blob.size(), std::ref(c));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(1));
    CHECK_EQ(c.frames[0].seq, static_cast<uint32_t>(21));
    CHECK(p.stats().resync_bytes >= noise.size());
  }

  // ---------- 8. 版本不符：CRC 通过也不交付 ----------
  {
    FrameParser p;
    Collector c;
    const auto f = make_frame(31, kPayload8, kTypeData, 0x02);
    p.feed(f.data(), f.size(), std::ref(c));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(0));
    CHECK_EQ(p.stats().ver_err, static_cast<uint64_t>(1));
    CHECK_EQ(p.stats().crc_err, static_cast<uint64_t>(0));

    const auto good = make_frame(32, kPayload8);
    p.feed(good.data(), good.size(), std::ref(c));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(1));
  }

  // ---------- 9. LEN=0 心跳帧 ----------
  {
    FrameParser p;
    Collector c;
    const auto f = make_frame(41, {}, kTypeHeartbeat);
    CHECK_EQ(f.size(), static_cast<size_t>(12));
    p.feed(f.data(), f.size(), std::ref(c));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(1));
    CHECK_EQ(c.frames[0].payload_len, static_cast<uint16_t>(0));
    CHECK_EQ(c.frames[0].type, kTypeHeartbeat);
  }

  // ---------- 10. 最大 payload 512 ----------
  {
    FrameParser p;
    Collector c;
    const auto big = bytes_of(kMaxPayload, 0x10);
    const auto f = make_frame(51, big);
    CHECK_EQ(f.size(), kMaxFrameLen);
    p.feed(f.data(), f.size(), std::ref(c));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(1));
    CHECK(same_payload(c.frames[0], big));
  }

  // ---------- 11. 纯垃圾灌入：缓冲受限，不无限增长 ----------
  {
    FrameParser p;
    Collector c;
    std::vector<uint8_t> junk(50000, 0x3C);
    p.feed(junk.data(), junk.size(), std::ref(c));
    CHECK(p.buffered() <= p.capacity());
    CHECK_EQ(c.frames.size(), static_cast<size_t>(0));

    // 灌完垃圾后仍能重新同步
    const auto good = make_frame(61, kPayload8);
    p.feed(good.data(), good.size(), std::ref(c));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(1));
  }

  // ---------- 11b. 缓冲下限保护：cap 被抬到 kMaxFrameLen，buf_overflow 不得误报 ----------
  // 构造函数 clamp：cap < kMaxFrameLen 时抬到 524。因此「缓冲满导致裁剪」在当前实现下
  // 不可达（任何合法帧都装得下），这个计数器是契约兜底，实测应为 0。
  // 这条用例守两件事：clamp 真的生效；计数不因为病态流乱涨。
  {
    FrameParser p(64);
    Collector c;
    CHECK_EQ(p.capacity(), static_cast<size_t>(kMaxFrameLen));  // 64 被抬到 524

    // 病态流：头声明 LEN=512（需 524 B 才成帧），后面全是 0x00，永远等不到合法 CRC
    std::vector<uint8_t> head{kSofHi, kSofLo, kVer, kTypeData};
    uint8_t tmp[4];
    write_le16(tmp, static_cast<uint16_t>(kMaxPayload));
    head.push_back(tmp[0]);
    head.push_back(tmp[1]);
    write_le32(tmp, 7);
    head.insert(head.end(), tmp, tmp + 4);
    p.feed(head.data(), head.size(), std::ref(c));

    std::vector<uint8_t> filler(2000, 0x00);
    p.feed(filler.data(), filler.size(), std::ref(c));

    CHECK_EQ(c.frames.size(), static_cast<size_t>(0));        // 一帧也解析不出
    CHECK_EQ(p.stats().buf_overflow, static_cast<uint64_t>(0));  // 兜底计数不误报
    CHECK(p.stats().resync_bytes > 0);                        // 但确实在丢字节重扫
    CHECK(p.buffered() <= p.capacity());                      // 绝不超上限
  }

  // ---------- 12. 半个 SOF 跨批到达 ----------
  {
    FrameParser p;
    Collector c;
    const auto f = make_frame(71, kPayload8);
    p.feed(f.data(), 1, std::ref(c));  // 只给 0xAA
    CHECK_EQ(c.frames.size(), static_cast<size_t>(0));
    p.feed(f.data() + 1, f.size() - 1, std::ref(c));
    CHECK_EQ(c.frames.size(), static_cast<size_t>(1));
    CHECK_EQ(c.frames[0].seq, static_cast<uint32_t>(71));
  }

  // ---------- 13. 10 万帧、随机分块 ----------
  {
    constexpr uint32_t kN = 100000;
    std::vector<uint8_t> stream;
    stream.reserve(static_cast<size_t>(kN) * 22);
    for (uint32_t s = 1; s <= kN; ++s) {
      // 帧长在 12..524 之间变化，覆盖 LEN 边界
      const size_t plen = (s % 7 == 0) ? 512 : (s % 5 == 0 ? 0 : 8);
      const auto f = make_frame(s, bytes_of(plen, static_cast<uint8_t>(s & 0xFF)));
      stream.insert(stream.end(), f.begin(), f.end());
    }

    FrameParser p;
    uint64_t count = 0;
    uint32_t expect_seq = 1;
    bool seq_ok = true;
    auto cb = [&](const Frame& f) {
      ++count;
      if (f.seq != expect_seq) seq_ok = false;
      ++expect_seq;
    };

    std::mt19937 rng(12345);
    std::uniform_int_distribution<size_t> dist(1, 97);
    size_t off = 0;
    while (off < stream.size()) {
      const size_t n = std::min(dist(rng), stream.size() - off);
      p.feed(stream.data() + off, n, cb);
      off += n;
    }

    CHECK_EQ(count, static_cast<uint64_t>(kN));
    CHECK(seq_ok);
    CHECK_EQ(p.stats().crc_err, static_cast<uint64_t>(0));
    CHECK_EQ(p.stats().len_err, static_cast<uint64_t>(0));
    CHECK_EQ(p.stats().bytes_in, static_cast<uint64_t>(stream.size()));
    CHECK(p.buffered() <= p.capacity());
    std::printf("  10 万帧：ok=%llu bytes_in=%llu buffered=%zu/%zu\n",
                static_cast<unsigned long long>(p.stats().frames_ok),
                static_cast<unsigned long long>(p.stats().bytes_in), p.buffered(), p.capacity());
  }

  // ---------- 14. 单批数据远大于解析缓冲（回归：曾把未解析帧当溢出裁掉）----------
  {
    constexpr uint32_t kN = 5000;
    std::vector<uint8_t> stream;
    stream.reserve(static_cast<size_t>(kN) * 20);
    for (uint32_t s = 1; s <= kN; ++s) {
      const auto f = make_frame(s, kPayload8);
      stream.insert(stream.end(), f.begin(), f.end());
    }
    CHECK(stream.size() > 4096);

    FrameParser p;  // 默认 cap = 1024，远小于 stream
    uint64_t count = 0;
    uint32_t expect = 1;
    bool seq_ok = true;
    p.feed(stream.data(), stream.size(), [&](const Frame& f) {
      ++count;
      if (f.seq != expect) seq_ok = false;
      ++expect;
    });
    CHECK_EQ(count, static_cast<uint64_t>(kN));
    CHECK(seq_ok);
    CHECK_EQ(p.stats().resync_bytes, static_cast<uint64_t>(0));
    CHECK_EQ(p.stats().buf_overflow, static_cast<uint64_t>(0));

    // 同样的数据按 4096 字节切批（与 sensor_proc 的 read 缓冲一致）
    FrameParser p2;
    uint64_t count2 = 0;
    for (size_t off = 0; off < stream.size(); off += 4096) {
      const size_t n = std::min<size_t>(4096, stream.size() - off);
      p2.feed(stream.data() + off, n, [&](const Frame&) { ++count2; });
    }
    CHECK_EQ(count2, static_cast<uint64_t>(kN));
    CHECK_EQ(p2.stats().resync_bytes, static_cast<uint64_t>(0));
  }

  // ---------- 15. reset 清空状态 ----------
  {
    FrameParser p;
    Collector c;
    const auto f = make_frame(81, kPayload8);
    p.feed(f.data(), f.size(), std::ref(c));
    p.reset();
    CHECK_EQ(p.buffered(), static_cast<size_t>(0));
    CHECK_EQ(p.stats().frames_ok, static_cast<uint64_t>(0));
  }

  return test::report("test_frame_parser");
}
