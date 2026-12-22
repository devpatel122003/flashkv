#pragma once
// Assertions that stay active in optimized builds (assert() vanishes under
// NDEBUG, which RelWithDebInfo defines).
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
inline std::atomic<int> g_checks{0};
#define CHECK(cond)                                                            \
  do {                                                                         \
    ++g_checks;                                                                \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__,    \
                   #cond);                                                     \
      std::abort();                                                            \
    }                                                                          \
  } while (0)
#define CHECK_EQ(a, b)                                                         \
  do {                                                                         \
    ++g_checks;                                                                \
    auto _va = (a);                                                            \
    auto _vb = (b);                                                            \
    if (!(_va == _vb)) {                                                       \
      std::fprintf(stderr,                                                     \
                   "%s:%d: CHECK_EQ failed: %s == %s\n  left:  %s\n"           \
                   "  right: %s\n",                                            \
                   __FILE__, __LINE__, #a, #b, std::string(_va).c_str(),       \
                   std::string(_vb).c_str());                                  \
      std::abort();                                                            \
    }                                                                          \
  } while (0)
#define DONE(name) std::printf("%s: %d checks passed\n", name, g_checks.load())
