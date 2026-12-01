// A minimal test harness: registration, checks with context, and shared pool builders.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <type_traits>
#include <vector>

#include "spec.hpp"

struct TestCase {
  const char* name;
  void (*fn)();
};
std::vector<TestCase>& test_cases();
struct Register {
  Register(const char* n, void (*f)()) { test_cases().push_back({n, f}); }
};
#define TEST(name)                         \
  static void test_##name();               \
  static Register reg_##name(#name, test_##name); \
  static void test_##name()

struct Failure {
  std::string what;
};
#define FAIL(msg) throw Failure{std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": " + (msg)}
#define CHECK(cond) \
  do {              \
    if (!(cond)) FAIL("check failed: " #cond); \
  } while (0)
#define CHECK_MSG(cond, msg) \
  do {                       \
    if (!(cond)) FAIL(std::string("check failed: " #cond " ") + (msg)); \
  } while (0)
template <class A, class B>
void check_eq(const A& a, const B& b, const char* ea, const char* eb, const char* file, int line) {
  if (a == b) return;
  std::string sa, sb;
  if constexpr (std::is_arithmetic_v<A>) sa = std::to_string(a); else sa = std::string(a);
  if constexpr (std::is_arithmetic_v<B>) sb = std::to_string(b); else sb = std::string(b);
  throw Failure{std::string(file) + ":" + std::to_string(line) + ": " + ea + " == " + eb + "\n  left:  " + sa + "\n  right: " + sb};
}
#define CHECK_EQ(a, b) check_eq(a, b, #a, #b, __FILE__, __LINE__)

void note(const char* fmt, ...);  // measured facts, printed under the test's name
uint64_t scale(uint64_t n);     // multiplies workload sizes by STRATA_SCALE (default 1)

namespace strata {
struct TestPool {
  std::vector<std::shared_ptr<MemDisk>> disks;
  Layout layout;
  OpenOptions opt;
  std::unique_ptr<Volume> vol;
  TestPool(int n, u32 blocks, Layout l = {}, u64 seed = 1);
  void reopen();               // clean close, then mount
  void crash();                // drop memory state, then mount
  std::vector<DiskP> handles() const { return {disks.begin(), disks.end()}; }
  Volume* operator->() { return vol.get(); }
  void put(const Bytes& path, const Bytes& data);
  Bytes get(const Bytes& path, const Bytes& ds = "main");
  void check();                // fsck must be clean, with every block verified
};
Bytes noise(u64 seed, size_t n);  // incompressible bytes
Layout small_layout();
Layout mirror(int copies);
Layout parity(int p);
}  // namespace strata
