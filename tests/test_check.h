#pragma once
// 极简断言框架：不引入 gtest，VM 上零依赖即可跑
#include <cstdio>

namespace test {

inline int g_checks = 0;
inline int g_failures = 0;

inline void check(bool cond, const char* expr, const char* file, int line) {
  ++g_checks;
  if (!cond) {
    ++g_failures;
    std::fprintf(stderr, "  [FAIL] %s  @ %s:%d\n", expr, file, line);
  }
}

inline int report(const char* name) {
  if (g_failures == 0) {
    std::printf("%s: %d checks OK\n", name, g_checks);
    return 0;
  }
  std::printf("%s: %d/%d checks FAILED\n", name, g_failures, g_checks);
  return 1;
}

// 后续阶段才实现的用例：统一返回 77，CTest 中标记为 DISABLED
inline int skip(const char* name, const char* stage) {
  std::printf("%s: SKIP（%s 实现后启用）\n", name, stage);
  return 77;
}

}  // namespace test

#define CHECK(cond) ::test::check((cond), #cond, __FILE__, __LINE__)
#define CHECK_EQ(a, b) ::test::check((a) == (b), #a " == " #b, __FILE__, __LINE__)
