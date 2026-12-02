#include "http/http_parser.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace edge::http {

namespace {

std::string to_lower(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

bool is_token_char(char c) {
  if (std::isalnum(static_cast<unsigned char>(c)) != 0) return true;
  switch (c) {
    case '!': case '#': case '$': case '%': case '&': case '\'':
    case '*': case '+': case '-': case '.': case '^': case '_':
    case '`': case '|': case '~':
      return true;
    default:
      return false;
  }
}

bool all_token(const std::string& s) {
  if (s.empty()) return false;
  for (char c : s) {
    if (!is_token_char(c)) return false;
  }
  return true;
}

std::string trim(const std::string& s) {
  size_t b = 0;
  size_t e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
  return s.substr(b, e - b);
}

}  // namespace

std::string Request::header(const std::string& lower_key) const {
  for (const auto& kv : headers) {
    if (kv.first == lower_key) return kv.second;
  }
  return {};
}

bool Request::has_header(const std::string& lower_key) const {
  for (const auto& kv : headers) {
    if (kv.first == lower_key) return true;
  }
  return false;
}

std::string Request::path() const {
  const size_t q = target.find('?');
  return q == std::string::npos ? target : target.substr(0, q);
}

std::string Request::query() const {
  const size_t q = target.find('?');
  return q == std::string::npos ? std::string() : target.substr(q + 1);
}

void Parser::reset() {
  state_ = State::RequestLine;
  req_ = Request{};
  header_bytes_ = 0;
  error_status_ = 0;
  error_code_ = 0;
  error_msg_ = "";
}

Parser::Result Parser::fail(int status, int code, const char* msg) {
  state_ = State::Failed;
  error_status_ = status;
  error_code_ = code;
  error_msg_ = msg;
  return Result::Error;
}

bool Parser::parse_request_line(const std::string& line) {
  if (line.size() < 14) return false;               // "GET / HTTP/1.1"
  const size_t sp1 = line.find(' ');
  if (sp1 == std::string::npos || sp1 == 0) return false;
  const size_t sp2 = line.find(' ', sp1 + 1);
  if (sp2 == std::string::npos) return false;

  const std::string method = line.substr(0, sp1);
  const std::string target = line.substr(sp1 + 1, sp2 - sp1 - 1);
  const std::string version = line.substr(sp2 + 1);

  if (!all_token(method)) return false;
  if (target.empty() || target.size() > 2048) return false;
  if (version != "HTTP/1.1" && version != "HTTP/1.0") return false;

  req_.method = method;
  req_.target = target;
  req_.version = version;
  req_.keep_alive = (version == "HTTP/1.1");  // 1.0 需显式 keep-alive
  return true;
}

bool Parser::parse_header_line(const std::string& line) {
  if (line.empty()) return false;
  if (line[0] == ' ' || line[0] == '\t') return false;  // obs-fold 不支持
  const size_t colon = line.find(':');
  if (colon == std::string::npos || colon == 0) return false;

  const std::string key = to_lower(trim(line.substr(0, colon)));
  const std::string value = trim(line.substr(colon + 1));
  if (!all_token(key)) return false;

  // RFC 7230 §3.3.2：Content-Length 出现多次即为不合法（即使数值相同）——不同实现
  // 取第一个 / 取最后一个 / 相加，口径不一就是请求走私的土壤。一律拒绝。
  if (key == "content-length") {
    if (value.empty()) return false;                                    // "Content-Length:" 空值
    if (value.find_first_not_of("0123456789") != std::string::npos) return false;  // 非数字 / 负号 / 尾随字符
    if (req_.has_header("content-length")) return false;                 // 重复（含相同值）
    errno = 0;
    const unsigned long long v = std::strtoull(value.c_str(), nullptr, 10);
    if (errno == ERANGE) return false;                                   // 超出 uint64，不截断
    req_.content_length = static_cast<size_t>(v);   // 超过 kMaxBodyBytes 交给下面报 413
  }
  // 同上：Transfer-Encoding 出现多次一律拒绝。原先靠 header() 取第一个，攻击者把
  // "identity" 放在前面、真编码放后面就能绕过第 173 行的检查。
  if (key == "transfer-encoding" && req_.has_header("transfer-encoding")) return false;
  req_.headers.emplace_back(key, value);
  return true;
}

Parser::Result Parser::feed(std::string& buf) {
  for (;;) {
    if (state_ == State::Failed) return Result::Error;
    if (state_ == State::Complete) return Result::Complete;

    if (state_ == State::RequestLine) {
      const size_t p = buf.find("\r\n");
      if (p == std::string::npos) {
        if (header_bytes_ + buf.size() > kMaxHeaderBytes) {
          return fail(431, 1006, "header too large");
        }
        return Result::NeedMore;
      }
      if (header_bytes_ + p + 2 > kMaxHeaderBytes) return fail(431, 1006, "header too large");
      if (!parse_request_line(buf.substr(0, p))) return fail(400, 1002, "bad request line");
      header_bytes_ += p + 2;
      buf.erase(0, p + 2);
      state_ = State::Headers;
      continue;
    }

    if (state_ == State::Headers) {
      const size_t p = buf.find("\r\n");
      if (p == std::string::npos) {
        if (header_bytes_ + buf.size() > kMaxHeaderBytes) {
          return fail(431, 1006, "header too large");
        }
        return Result::NeedMore;
      }
      if (header_bytes_ + p + 2 > kMaxHeaderBytes) return fail(431, 1006, "header too large");

      if (p == 0) {  // 空行：头结束
        buf.erase(0, 2);
        header_bytes_ += 2;

        const std::string te = req_.header("transfer-encoding");
        if (!te.empty() && to_lower(te) != "identity") {
          return fail(400, 1008, "transfer-encoding not supported");
        }
        const std::string conn = to_lower(req_.header("connection"));
        if (conn == "close") req_.keep_alive = false;
        else if (conn == "keep-alive") req_.keep_alive = true;

        if (req_.content_length > kMaxBodyBytes) return fail(413, 1005, "body too large");
        state_ = req_.content_length > 0 ? State::Body : State::Complete;
        continue;
      }

      if (!parse_header_line(buf.substr(0, p))) return fail(400, 1002, "bad header");
      header_bytes_ += p + 2;
      buf.erase(0, p + 2);
      continue;
    }

    if (state_ == State::Body) {
      const size_t remain = req_.content_length - req_.body.size();
      const size_t take = std::min(remain, buf.size());
      if (take > 0) {
        req_.body.append(buf, 0, take);
        buf.erase(0, take);
      }
      if (req_.body.size() == req_.content_length) {
        state_ = State::Complete;
        return Result::Complete;
      }
      return Result::NeedMore;
    }

    return Result::NeedMore;
  }
}

}  // namespace edge::http
