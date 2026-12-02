// 阶段 4 验收：HTTP/1.1 子集增量解析 + 路由
#include <cstdio>
#include <string>

#include "http/http_parser.h"
#include "http/http_response.h"
#include "http/router.h"
#include "test_check.h"

using namespace edge::http;

namespace {

// 逐字节喂给解析器，返回最终结果
Parser::Result feed_bytewise(Parser& p, const std::string& s) {
  std::string buf;
  Parser::Result last = Parser::Result::NeedMore;
  for (char c : s) {
    buf.push_back(c);
    last = p.feed(buf);
    if (last != Parser::Result::NeedMore) break;
  }
  return last;
}

}  // namespace

int main() {
  // ---------- 1. 一次到齐 ----------
  {
    Parser p;
    std::string buf =
        "GET /api/latest?x=1 HTTP/1.1\r\nHost: a\r\nContent-Type: text/plain\r\n\r\n";
    CHECK(p.feed(buf) == Parser::Result::Complete);
    CHECK_EQ(p.request().method, std::string("GET"));
    CHECK_EQ(p.request().path(), std::string("/api/latest"));
    CHECK_EQ(p.request().query(), std::string("x=1"));
    CHECK(p.request().keep_alive);
    CHECK_EQ(p.request().header("content-type"), std::string("text/plain"));
    CHECK_EQ(p.request().header("nope"), std::string(""));
    CHECK_EQ(buf.size(), static_cast<size_t>(0));  // 全部消费
  }

  // ---------- 2. 逐字节分段 ----------
  {
    Parser p;
    const std::string raw = "GET /health HTTP/1.1\r\nHost: h\r\n\r\n";
    CHECK(feed_bytewise(p, raw) == Parser::Result::Complete);
    CHECK_EQ(p.request().path(), std::string("/health"));
  }

  // ---------- 3. 两个请求粘在一起：reset 后继续解析第二个 ----------
  {
    Parser p;
    std::string buf = "GET /health HTTP/1.1\r\n\r\nGET /api/stats HTTP/1.1\r\n\r\n";
    CHECK(p.feed(buf) == Parser::Result::Complete);
    CHECK_EQ(p.request().path(), std::string("/health"));
    p.reset();
    CHECK(p.feed(buf) == Parser::Result::Complete);
    CHECK_EQ(p.request().path(), std::string("/api/stats"));
    CHECK_EQ(buf.size(), static_cast<size_t>(0));
  }

  // ---------- 4. 带 Content-Length 的请求体 ----------
  {
    Parser p;
    std::string buf = "GET /x HTTP/1.1\r\nContent-Length: 5\r\n\r\nhelloGARBAGE";
    CHECK(p.feed(buf) == Parser::Result::Complete);
    CHECK_EQ(p.request().body, std::string("hello"));
    CHECK_EQ(p.request().content_length, static_cast<size_t>(5));
    CHECK_EQ(buf, std::string("GARBAGE"));  // 多余字节留给下一个请求
  }

  // ---------- 5. 请求头超限 → 431 ----------
  {
    Parser p;
    std::string buf = "GET / HTTP/1.1\r\n";
    buf.append(Parser::kMaxHeaderBytes + 10, 'a');  // 没有 CRLF，持续增长
    const auto r = p.feed(buf);
    CHECK(r == Parser::Result::Error);
    CHECK_EQ(p.error_status(), 431);
    CHECK_EQ(p.error_code(), 1006);
  }

  // ---------- 6. 请求体超限 → 413 ----------
  {
    Parser p;
    std::string buf = "GET / HTTP/1.1\r\nContent-Length: 70000\r\n\r\n";
    const auto r = p.feed(buf);
    CHECK(r == Parser::Result::Error);
    CHECK_EQ(p.error_status(), 413);
    CHECK_EQ(p.error_code(), 1005);
  }

  // ---------- 7. 非法请求行 ----------
  {
    Parser p;
    std::string buf = "GET\r\n\r\n";
    CHECK(p.feed(buf) == Parser::Result::Error);
    CHECK_EQ(p.error_status(), 400);
    CHECK_EQ(p.error_code(), 1002);

    Parser p2;
    std::string buf2 = "GET / HTTP/2.0\r\n\r\n";
    CHECK(p2.feed(buf2) == Parser::Result::Error);
    CHECK_EQ(p2.error_status(), 400);
  }

  // ---------- 8. 非 GET 方法：解析通过，交路由返回 405 ----------
  {
    Parser p;
    std::string buf = "POST /health HTTP/1.1\r\nContent-Length: 0\r\n\r\n";
    CHECK(p.feed(buf) == Parser::Result::Complete);
    CHECK_EQ(p.request().method, std::string("POST"));

    Snapshot snap;  // 阶段 5 起路由是纯函数：只吃 Request + Snapshot
    const Response resp = route(p.request(), snap);
    CHECK_EQ(resp.status, 405);
    CHECK(resp.body.find("1003") != std::string::npos);
    CHECK(!resp.keep_alive);  // 错误响应一律关闭连接
  }

  // ---------- 9. Transfer-Encoding 拒绝 ----------
  {
    Parser p;
    std::string buf = "GET / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
    CHECK(p.feed(buf) == Parser::Result::Error);
    CHECK_EQ(p.error_code(), 1008);
  }

  // ---------- 10. Connection: close 与 HTTP/1.0 默认不保持 ----------
  {
    Parser p;
    std::string buf = "GET / HTTP/1.1\r\nConnection: close\r\n\r\n";
    CHECK(p.feed(buf) == Parser::Result::Complete);
    CHECK(!p.request().keep_alive);

    Parser p2;
    std::string buf2 = "GET / HTTP/1.0\r\n\r\n";
    CHECK(p2.feed(buf2) == Parser::Result::Complete);
    CHECK(!p2.request().keep_alive);

    Parser p3;
    std::string buf3 = "GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n";
    CHECK(p3.feed(buf3) == Parser::Result::Complete);
    CHECK(p3.request().keep_alive);
  }

  // ---------- 11. 非法请求头 ----------
  {
    Parser p;
    std::string buf = "GET / HTTP/1.1\r\nBadHeaderNoColon\r\n\r\n";
    CHECK(p.feed(buf) == Parser::Result::Error);
    CHECK_EQ(p.error_status(), 400);
  }

  // ---------- 12. 路由：三个接口 + 404 ----------
  {
    Snapshot snap;
    snap.uptime_s = 1;
    snap.stats.requests = 3;

    Parser p;
    std::string req = "GET /health HTTP/1.1\r\n\r\n";
    CHECK(p.feed(req) == Parser::Result::Complete);
    Response r = route(p.request(), snap);
    CHECK_EQ(r.status, 200);
    CHECK(r.body.find("\"code\":0") != std::string::npos);
    CHECK(r.keep_alive);

    Parser p2;
    std::string req2 = "GET /api/latest HTTP/1.1\r\n\r\n";
    CHECK(p2.feed(req2) == Parser::Result::Complete);
    Response r2 = route(p2.request(), snap);
    CHECK_EQ(r2.status, 503);
    CHECK(r2.body.find("1001") != std::string::npos);

    snap.latest.has = true;
    snap.latest.seq = 1;
    Parser p3;
    std::string req3 = "GET /api/latest HTTP/1.1\r\n\r\n";
    CHECK(p3.feed(req3) == Parser::Result::Complete);
    Response r3 = route(p3.request(), snap);
    CHECK_EQ(r3.status, 200);
    CHECK(r3.body.find("\"seq\":1") != std::string::npos);

    Parser p4;
    std::string req4 = "GET /nope HTTP/1.1\r\n\r\n";
    CHECK(p4.feed(req4) == Parser::Result::Complete);
    Response r4 = route(p4.request(), snap);
    CHECK_EQ(r4.status, 404);
    CHECK(r4.body.find("1004") != std::string::npos);
  }

  // ---------- 13. 响应头正确性 ----------
  {
    const Response r = Response::json(200, "{\"a\":1}", true);
    const std::string head = r.header_block();
    CHECK(head.rfind("HTTP/1.1 200 OK\r\n", 0) == 0);
    CHECK(head.find("Content-Length: 7\r\n") != std::string::npos);
    CHECK(head.find("Connection: keep-alive\r\n") != std::string::npos);
    CHECK(head.size() >= 4 && head.substr(head.size() - 4) == "\r\n\r\n");
  }

  // ---------- 14. 头字段的边界与重复项 ----------
  // RFC 7230 §3.3.2：Content-Length 重复、Transfer-Encoding 重复都必须拒绝——不同实现
  // 对「取第一个还是最后一个」口径不一，这正是请求走私的成因。
  {
    auto expect_bad = [](const char* raw, int want_code) {
      Parser p;
      std::string buf = raw;
      const Parser::Result r = p.feed(buf);
      CHECK(r == Parser::Result::Error);
      CHECK_EQ(p.error_code(), want_code);
    };

    expect_bad("GET / HTTP/1.1\r\nContent-Length:\r\n\r\n", 1002);                    // 空值
    expect_bad("GET / HTTP/1.1\r\nContent-Length: abc\r\n\r\n", 1002);                 // 非数字
    expect_bad("GET / HTTP/1.1\r\nContent-Length: -1\r\n\r\n", 1002);                  // 负号
    expect_bad("GET / HTTP/1.1\r\nContent-Length: 12x\r\n\r\n", 1002);                 // 尾随字符
    expect_bad("GET / HTTP/1.1\r\nContent-Length: 99999999999999999999\r\n\r\n", 1002);  // 超 uint64
    expect_bad("GET / HTTP/1.1\r\nContent-Length: 10\r\nContent-Length: 10\r\n\r\n", 1002);  // 重复且相同
    expect_bad("GET / HTTP/1.1\r\nContent-Length: 10\r\nContent-Length: 11\r\n\r\n", 1002);  // 重复且冲突

    // TE 重复：identity 在前时，旧实现取第一个就放行，后面的 chunked 被忽略
    expect_bad("GET / HTTP/1.1\r\nTransfer-Encoding: identity\r\nTransfer-Encoding: chunked\r\n\r\n", 1002);
    expect_bad("GET / HTTP/1.1\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: identity\r\n\r\n", 1002);

    // 正向对照：单个 identity 合法，单个 chunked 报「不支持」而不是「头非法」
    {
      Parser p;
      std::string s = "GET / HTTP/1.1\r\nTransfer-Encoding: identity\r\n\r\n";
      CHECK(p.feed(s) == Parser::Result::Complete);
    }
    {
      Parser p;
      std::string s = "GET / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
      CHECK(p.feed(s) == Parser::Result::Error);
      CHECK_EQ(p.error_code(), 1008);
    }
    // 正常 CL 与 body 仍然工作
    {
      Parser p;
      std::string s = "GET / HTTP/1.1\r\nContent-Length: 3\r\n\r\nabc";
      CHECK(p.feed(s) == Parser::Result::Complete);
      CHECK_EQ(p.request().content_length, static_cast<size_t>(3));
      CHECK_EQ(p.request().body.size(), static_cast<size_t>(3));
    }
  }

  return test::report("test_http_parser");
}
