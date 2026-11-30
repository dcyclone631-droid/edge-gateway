// shm_dump：从共享内存队列消费帧，打印统计
// 阶段 2 联调与排查用；阶段 3 之后由 gateway_proc 取代
//
// 用法: shm_dump [--shm edge-gateway] [--count 0] [--idle-ms 2000] [--verbose]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ipc/shm_ring.h"

namespace {

void usage(const char* prog) {
  std::fprintf(stderr,
               "用法: %s [--shm edge-gateway] [--count 0] [--idle-ms 2000] [--verbose]\n"
               "  --count 0 表示一直读到连续 --idle-ms 没数据为止\n",
               prog);
}

long long now_ms() {
  using namespace std::chrono;
  return static_cast<long long>(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

}  // namespace

int main(int argc, char** argv) {
  std::string base = "edge-gateway";
  uint64_t want = 0;
  int idle_ms = 2000;
  bool verbose = false;

  for (int i = 1; i < argc; ++i) {
    const bool has_next = (i + 1 < argc);
    if (std::strcmp(argv[i], "--shm") == 0 && has_next) {
      base = argv[++i];
    } else if (std::strcmp(argv[i], "--count") == 0 && has_next) {
      want = std::strtoull(argv[++i], nullptr, 10);
    } else if (std::strcmp(argv[i], "--idle-ms") == 0 && has_next) {
      idle_ms = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--verbose") == 0) {
      verbose = true;
    } else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
      usage(argv[0]);
      return 0;
    } else {
      std::fprintf(stderr, "未知参数: %s\n", argv[i]);
      usage(argv[0]);
      return 1;
    }
  }

  edge::ipc::ShmRing ring;
  if (!ring.open(base)) {
    std::fprintf(stderr, "[dump] 挂载 %s 失败: %s\n", base.c_str(),
                 ring.last_error().c_str());
    return 1;
  }
  std::fprintf(stderr,
               "[dump] 已挂载 %s：capacity=%u write=%llu read=%llu dropped=%llu\n",
               base.c_str(), ring.capacity(),
               static_cast<unsigned long long>(ring.write_seq()),
               static_cast<unsigned long long>(ring.read_seq()),
               static_cast<unsigned long long>(ring.dropped()));

  const long long t0 = now_ms();
  uint64_t got = 0;
  uint64_t gaps = 0;
  uint64_t last_seq = 0;
  bool have_last = false;
  edge::ipc::Sample s;

  while (want == 0 || got < want) {
    if (!ring.pop(s, idle_ms)) break;  // 超时：认为生产者不写了
    ++got;
    if (have_last && s.seq != last_seq + 1) ++gaps;
    last_seq = s.seq;
    have_last = true;
    if (verbose) {
      std::printf("[dump] seq=%llu len=%u ts=%llu\n", static_cast<unsigned long long>(s.seq),
                  s.len, static_cast<unsigned long long>(s.ts_mono_ns));
    }
  }

  const long long dt = now_ms() - t0;
  const double fps = dt > 0 ? static_cast<double>(got) * 1000.0 / static_cast<double>(dt) : 0.0;
  std::printf(
      "[dump] got=%llu gaps=%llu dropped=%llu write=%llu read=%llu elapsed=%lldms fps=%.1f\n",
      static_cast<unsigned long long>(got), static_cast<unsigned long long>(gaps),
      static_cast<unsigned long long>(ring.dropped()),
      static_cast<unsigned long long>(ring.write_seq()),
      static_cast<unsigned long long>(ring.read_seq()), dt, fps);
  ring.close();
  return 0;
}
