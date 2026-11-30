#pragma once
//
// HTTP/1.1 子集增量解析器
//
// 支持：GET、Content-Length 请求体、keep-alive
// 上限：请求头 8 KiB、请求体 64 KiB
// 拒绝：非法请求行、非法请求头、重复冲突的 Content-Length、Transfer-Encoding、超限
//
// 用法（与 Connection::in_buf 配合，天然支持任意分段）：
//   HttpParser p;
//   for (;;) {
//     auto r = p.feed(conn.in_buf);   // 会就地消费 buf 的前缀
//     if (r == Result::NeedMore) break;
//     if (r == Result::Error)   { 用 p.error_status() 回错误并关闭 }
//     handle(p.request()); p.reset();
//   }
//
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace edge::http {

struct Request {
  std::string method;
  std::string target;   // 原始 request-target（含 query）
  std::string version;  // HTTP/1.1
  std::vector<std::pair<std::string, std::string>> headers;  // key 已转小写
  std::string body;
  size_t content_length = 0;
  bool keep_alive = true;

  std::string header(const std::string& lower_key) const;
  std::string path() const;   // target 去 query
  std::string query() const;  // '?' 之后，无则空
  bool has_header(const std::string& lower_key) const;
};

class Parser {
 public:
  enum class Result { NeedMore, Complete, Error };

  static constexpr size_t kMaxHeaderBytes = 8 * 1024;
  static constexpr size_t kMaxBodyBytes = 64 * 1024;

  // 就地消费 buf 的前缀；返回 Complete 时 request() 有效，之后必须 reset()
  Result feed(std::string& buf);

  const Request& request() const { return req_; }
  int error_status() const { return error_status_; }
  int error_code() const { return error_code_; }
  const char* error_msg() const { return error_msg_; }

  void reset();

 private:
  enum class State { RequestLine, Headers, Body, Complete, Failed };

  Result fail(int status, int code, const char* msg);
  bool parse_request_line(const std::string& line);
  bool parse_header_line(const std::string& line);

  State state_ = State::RequestLine;
  Request req_;
  size_t header_bytes_ = 0;
  int error_status_ = 0;
  int error_code_ = 0;
  const char* error_msg_ = "";
};

}  // namespace edge::http
