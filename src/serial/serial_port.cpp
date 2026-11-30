#include "serial/serial_port.h"

#include <cerrno>
#include <cstring>

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>
#define EDGE_HAS_POSIX 1
#else
#define EDGE_HAS_POSIX 0
#endif

namespace edge {

#if EDGE_HAS_POSIX
struct SerialPort::SavedTermios {
  termios t{};
};
#else
struct SerialPort::SavedTermios {
  int unused = 0;
};
#endif

SerialPort::~SerialPort() { close(); }

int SerialPort::baud_to_speed(int baud) {
#if EDGE_HAS_POSIX
  switch (baud) {
    case 9600:   return B9600;
    case 19200:  return B19200;
    case 38400:  return B38400;
    case 57600:  return B57600;
    case 115200: return B115200;
    case 230400: return B230400;
    default:     return -1;
  }
#else
  (void)baud;
  return -1;
#endif
}

bool SerialPort::open(const std::string& path, int baud) {
  close();

#if !EDGE_HAS_POSIX
  (void)path;
  (void)baud;
  last_error_ = "非 POSIX 平台不支持串口";
  errno = ENOSYS;
  return false;
#else
  const int speed = baud_to_speed(baud);
  if (speed < 0) {
    last_error_ = "不支持的波特率: " + std::to_string(baud);
    errno = EINVAL;
    return false;
  }

  const int fd = ::open(path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
  if (fd < 0) {
    last_error_ = path + ": " + std::strerror(errno);
    return false;
  }

  termios t{};
  if (tcgetattr(fd, &t) != 0) {
    last_error_ = std::string("tcgetattr: ") + std::strerror(errno);
    ::close(fd);
    return false;
  }

  // 保存原设置，close() 时还原，避免把终端留在 raw 状态
  saved_ = new SavedTermios{t};

  cfmakeraw(&t);
  cfsetispeed(&t, static_cast<speed_t>(speed));
  cfsetospeed(&t, static_cast<speed_t>(speed));

  t.c_cflag |= static_cast<tcflag_t>(CLOCAL | CREAD);
  t.c_cflag &= static_cast<tcflag_t>(~(CSIZE | PARENB | CSTOPB));
  t.c_cflag |= CS8;
  // 非阻塞语义：cfmakeraw 会把 VMIN 设成 1，必须显式改回 0/0
  t.c_cc[VMIN] = 0;
  t.c_cc[VTIME] = 0;

  if (tcsetattr(fd, TCSANOW, &t) != 0) {
    last_error_ = std::string("tcsetattr: ") + std::strerror(errno);
    delete saved_;
    saved_ = nullptr;
    ::close(fd);
    return false;
  }

  fd_ = fd;
  last_error_.clear();
  return true;
#endif
}

void SerialPort::close() {
#if EDGE_HAS_POSIX
  if (fd_ >= 0) {
    if (saved_ != nullptr) {
      tcsetattr(fd_, TCSANOW, &saved_->t);  // 还原原始终端设置
    }
    ::close(fd_);
    fd_ = -1;
  }
#endif
  if (saved_ != nullptr) {
    delete saved_;
    saved_ = nullptr;
  }
  fd_ = -1;
}

long SerialPort::read(uint8_t* buf, size_t n, int timeout_ms) {
#if !EDGE_HAS_POSIX
  (void)buf;
  (void)n;
  (void)timeout_ms;
  errno = ENOSYS;
  return -1;
#else
  if (fd_ < 0) {
    errno = EBADF;
    return -1;
  }

  pollfd p{};
  p.fd = fd_;
  p.events = POLLIN;

  int pr = 0;
  do {
    pr = ::poll(&p, 1, timeout_ms);
  } while (pr < 0 && errno == EINTR);

  if (pr == 0) return 0;  // 超时
  if (pr < 0) {
    last_error_ = std::string("poll: ") + std::strerror(errno);
    return -1;
  }
  if ((p.revents & POLLNVAL) != 0) {
    errno = EBADF;
    last_error_ = "poll: POLLNVAL";
    return -1;
  }

  ssize_t r = 0;
  do {
    r = ::read(fd_, buf, n);
  } while (r < 0 && errno == EINTR);

  if (r > 0) return static_cast<long>(r);

  if (r < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;  // 本轮无数据
    last_error_ = std::string("read: ") + std::strerror(errno);
    return -1;
  }

  // r == 0：normal EOF 与「对端消失」必须区分开。
  // PTY/USB 串口拔掉或对端关闭时，read 返回 0 且 poll 报 POLLHUP/POLLERR，
  // 若当成超时返回 0，采集进程会空转（100% CPU 且永不退出）。
  if ((p.revents & (POLLHUP | POLLERR)) != 0) {
    errno = EIO;
    last_error_ = "对端已关闭（POLLHUP/POLLERR）";
    return -1;
  }
  return 0;  // 正常 EOF
#endif
}

long SerialPort::write(const uint8_t* buf, size_t n) {
#if !EDGE_HAS_POSIX
  (void)buf;
  (void)n;
  errno = ENOSYS;
  return -1;
#else
  if (fd_ < 0) {
    errno = EBADF;
    return -1;
  }
  size_t done = 0;
  while (done < n) {
    const ssize_t w = ::write(fd_, buf + done, n - done);
    if (w < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;  // 非阻塞写满
      last_error_ = std::string("write: ") + std::strerror(errno);
      return -1;
    }
    done += static_cast<size_t>(w);
  }
  return static_cast<long>(done);
#endif
}

}  // namespace edge
