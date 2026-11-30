#pragma once
//
// HTTP 响应构造
//
// 头与体分开保存：发送时可用 writev 一次写两个 iovec（阶段 4 起就是这么发的），
// 部分写由 Connection 的偏移逻辑接管。
//
#include <string>

namespace edge::http {

const char* status_text(int status);

struct Response {
  int status = 200;
  std::string body;
  std::string content_type = "application/json; charset=utf-8";
  bool keep_alive = true;

  // 状态行 + 头 + 空行
  std::string header_block() const;

  // 便捷构造：{"code":..,"data":..,"msg":..}
  static Response json(int status, std::string body, bool keep_alive = true);
  // 便捷构造错误响应：data=null
  static Response error(int status, int code, const char* msg);
};

}  // namespace edge::http
