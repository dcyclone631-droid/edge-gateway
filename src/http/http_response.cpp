#include "http/http_response.h"

#include <cstdio>

namespace edge::http {

const char* status_text(int status) {
  switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default:  return "Unknown";
  }
}

std::string Response::header_block() const {
  char line[128];
  std::string h;
  h.reserve(256);
  std::snprintf(line, sizeof(line), "HTTP/1.1 %d %s\r\n", status, status_text(status));
  h += line;
  h += "Server: edge-gateway/0.1\r\n";
  h += "Content-Type: ";
  h += content_type;
  h += "\r\nContent-Length: ";
  h += std::to_string(body.size());
  h += keep_alive ? "\r\nConnection: keep-alive\r\n\r\n" : "\r\nConnection: close\r\n\r\n";
  return h;
}

Response Response::json(int status, std::string body, bool keep_alive) {
  Response r;
  r.status = status;
  r.body = std::move(body);
  r.keep_alive = keep_alive;
  return r;
}

Response Response::error(int status, int code, const char* msg) {
  char buf[256];
  std::snprintf(buf, sizeof(buf), "{\"code\":%d,\"data\":null,\"msg\":\"%s\"}", code, msg);
  return json(status, buf, false);  // 错误响应一律关闭连接
}

}  // namespace edge::http
