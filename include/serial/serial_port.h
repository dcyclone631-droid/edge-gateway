#pragma once
//
// 串口读取器（阶段 1 实现，本阶段冻结接口）
//
// 契约：
//   open()  ： O_RDWR | O_NOCTTY | O_NONBLOCK，cfmakeraw，8N1，保存原 termios 供还原
//   read()  ： 先 poll 等待可读（timeout_ms），再循环 read 直到 EAGAIN
//              返回值 > 0 实际字节；0 超时；-1 错误（errno 有效，EAGAIN 不算错误）
//   close() ： 还原 termios 后关闭，幂等
//
// 注意：
//   - PTY 对端关闭时 read() 可能返回 0 或 EIO，调用方需自行区分"正常 EOF"和"链路断开"
//   - 对 SIGPIPE 不负责，属于网络侧的处理范围
//
#include <cstddef>
#include <cstdint>
#include <string>

namespace edge {

class SerialPort {
 public:
  SerialPort() = default;
  ~SerialPort();

  SerialPort(const SerialPort&) = delete;
  SerialPort& operator=(const SerialPort&) = delete;

  bool open(const std::string& path, int baud = 115200);
  void close();
  bool is_open() const { return fd_ >= 0; }
  int fd() const { return fd_; }

  long read(uint8_t* buf, size_t n, int timeout_ms);
  long write(const uint8_t* buf, size_t n);

  const std::string& last_error() const { return last_error_; }
  static int baud_to_speed(int baud);

 private:
  int fd_ = -1;
  std::string last_error_;
  // 原 termios 存放在 cpp 内部（避免头文件泄漏 <termios.h>）
  struct SavedTermios;
  SavedTermios* saved_ = nullptr;
};

}  // namespace edge
