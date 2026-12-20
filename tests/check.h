// @file_purpose Provides the minimal TEST/CHECK harness used by all unit tests.
#pragma once
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace testing {
struct Case { const char* name; std::function<void()> fn; };
inline std::vector<Case>& cases() { static std::vector<Case> c; return c; }
inline int& failures() { static int f = 0; return f; }
struct Reg { Reg(const char* n, std::function<void()> f) { cases().push_back({n, std::move(f)}); } };
}  // namespace testing

#define CHECK(c) do { if (!(c)) { std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++testing::failures(); } } while (0)
#define TEST(name) static void name(); static testing::Reg reg_##name(#name, name); static void name()
