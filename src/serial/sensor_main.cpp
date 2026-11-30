// sensor_proc：串口采集进程
// 读 raw 串口 -> FrameParser -> 共享内存 SPSC 队列（阶段 2）
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "ipc/shm_ring.h"
#include "serial/frame_parser.h"
#include "serial/serial_port.h"

namespace {

volatile std::sig_atomic_t g_stop = 0;

void on_signal(int) { g_stop = 1; }

struct Options {
  std::string device;
  int baud = 115200;
  std::string shm = "edge-gateway";
  int stats_ms = 2000;
  bool verbose = false;
  bool no_shm = false;
};

void usage(const char* prog) {
  std::fprintf(stderr,
               "用法: %s --device <path> [--baud 115200] [--shm edge-gateway]\n"
               "      [--stats-ms 2000] [--verbose] [--no-shm]\n"
               "示例: %s --device /dev/pts/3 --verbose\n",
               prog, prog);
}

bool parse_args(int argc, char** argv, Options& opt) {
  for (int i = 1; i < argc; ++i) {
    const char* a = argv[i];
    const bool has_next = (i + 1 < argc);
    if (std::strcmp(a, "--device") == 0 && has_next) {
      opt.device = argv[++i];
    } else if (std::strcmp(a, "--baud") == 0 && has_next) {
      opt.baud = std::atoi(argv[++i]);
    } else if (std::strcmp(a, "--shm") == 0 && has_next) {
      opt.shm = argv[++i];
    } else if (std::strcmp(a, "--stats-ms") == 0 && has_next) {
      opt.stats_ms = std::atoi(argv[++i]);
    } else if (std::strcmp(a, "--verbose") == 0) {
      opt.verbose = true;
    } else if (std::strcmp(a, "--no-shm") == 0) {
      opt.no_shm = true;
    } else if (std::strcmp(a, "-h") == 0 || std::strcmp(a, "--help") == 0) {
      usage(argv[0]);
      std::exit(0);
    } else {
      std::fprintf(stderr, "未知参数: %s\n", a);
      usage(argv[0]);
      return false;
    }
  }
  if (opt.device.empty()) {
    usage(argv[0]);
    return false;
  }
  if (opt.stats_ms <= 0) opt.stats_ms = 2000;
  return true;
}

long long now_ms() {
  using namespace std::chrono;
  return static_cast<long long>(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

struct Counters {
  uint64_t frames = 0;
  uint64_t shm_put = 0;
  uint64_t shm_drop = 0;
};

void print_stats(const edge::FrameParser& parser, uint32_t last_seq, const Counters& win,
                 long long window_ms, bool shm_on) {
  const edge::ParseStats& s = parser.stats();
  const double fps = window_ms > 0 ? static_cast<double>(win.frames) * 1000.0 /
                                         static_cast<double>(window_ms)
                                   : 0.0;
  std::printf(
      "[stats] in=%lluB ok=%llu crc_err=%llu len_err=%llu ver_err=%llu resync=%lluB "
      "buf_ovf=%llu last_seq=%u fps=%.1f",
      static_cast<unsigned long long>(s.bytes_in),
      static_cast<unsigned long long>(s.frames_ok),
      static_cast<unsigned long long>(s.crc_err),
      static_cast<unsigned long long>(s.len_err),
      static_cast<unsigned long long>(s.ver_err),
      static_cast<unsigned long long>(s.resync_bytes),
      static_cast<unsigned long long>(s.buf_overflow), last_seq, fps);
  if (shm_on) {
    std::printf(" shm_put=%llu shm_drop=%llu", static_cast<unsigned long long>(win.shm_put),
                static_cast<unsigned long long>(win.shm_drop));
  }
  std::printf("\n");
  std::fflush(stdout);
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  if (!parse_args(argc, argv, opt)) return 1;

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);

  edge::SerialPort port;
  if (!port.open(opt.device, opt.baud)) {
    std::fprintf(stderr, "[sensor] 打开 %s 失败: %s\n", opt.device.c_str(),
                 port.last_error().c_str());
    return 1;
  }

  edge::ipc::ShmRing ring;
  const bool shm_on = !opt.no_shm;
  if (shm_on && !ring.create(opt.shm)) {
    std::fprintf(stderr, "[sensor] 共享内存创建失败: %s\n", ring.last_error().c_str());
    port.close();
    return 1;
  }
  std::fprintf(stderr, "[sensor] 已打开 %s（baud=%d），shm=%s%s\n", opt.device.c_str(), opt.baud,
               opt.shm.c_str(), shm_on ? "" : "（已禁用）");

  edge::FrameParser parser;
  uint8_t buf[4096];
  uint32_t last_seq = 0;
  Counters win;
  uint64_t io_errors = 0;
  long long window_start = now_ms();

  edge::FrameCallback on_frame = [&](const edge::Frame& f) {
    last_seq = f.seq;
    ++win.frames;
    if (opt.verbose) {
      std::printf("[frame] seq=%u type=%u len=%u\n", f.seq, f.type, f.payload_len);
    }
    if (!shm_on) return;
    // 心跳帧只表示链路存活，不是样本：不进队列（队列里没有 TYPE 字段，进去会被当成畸形载荷）
    if (f.type != edge::kTypeData) return;

    edge::ipc::Sample s;
    s.len = f.payload_len;
    s.seq = f.seq;
    s.ts_mono_ns = f.ts_mono_ns;
    if (s.len > 0) std::memcpy(s.payload, f.payload, s.len);
    if (ring.push(s)) {
      ++win.shm_put;
    } else {
      ++win.shm_drop;  // 队列满：丢新帧，不阻塞采集
    }
  };

  while (g_stop == 0) {
    const long n = port.read(buf, sizeof(buf), 200);
    if (n > 0) {
      parser.feed(buf, static_cast<size_t>(n), on_frame);
    } else if (n < 0) {
      if (errno == EIO) {
        std::fprintf(stderr, "[sensor] 链路断开（EIO），退出\n");
        break;
      }
      ++io_errors;
      if (io_errors <= 3) {
        std::fprintf(stderr, "[sensor] 读错误: %s\n", port.last_error().c_str());
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }

    const long long t = now_ms();
    if (t - window_start >= opt.stats_ms) {
      print_stats(parser, last_seq, win, t - window_start, shm_on);
      win = Counters{};
      window_start = t;
    }
  }

  const long long t = now_ms();
  print_stats(parser, last_seq, win, t - window_start, shm_on);
  std::printf("[sensor] 退出：io_errors=%llu", static_cast<unsigned long long>(io_errors));
  if (shm_on) {
    std::printf("，队列累计 dropped=%llu（write=%llu read=%llu）",
                static_cast<unsigned long long>(ring.dropped()),
                static_cast<unsigned long long>(ring.write_seq()),
                static_cast<unsigned long long>(ring.read_seq()));
  }
  std::printf("\n");

  port.close();
  if (shm_on) ring.destroy();
  return 0;
}
