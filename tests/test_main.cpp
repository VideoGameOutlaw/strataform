#include <chrono>
#include <cstdarg>
#include <exception>

#include "harness.hpp"

std::vector<TestCase>& test_cases() {
  static std::vector<TestCase> v;
  return v;
}
void note(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  printf("      ");
  vprintf(fmt, ap);
  printf("\n");
  va_end(ap);
}
uint64_t scale(uint64_t n) {
  static const double s = getenv("STRATA_SCALE") ? atof(getenv("STRATA_SCALE")) : 1.0;
  return std::max<uint64_t>(1, uint64_t(double(n) * s));
}

namespace strata {
TestPool::TestPool(int n, u32 blocks, Layout l, u64 seed) : layout(l) {
  for (int i = 0; i < n; i++) disks.push_back(std::make_shared<MemDisk>(blocks));
  layout.kdf_iters = 10;
  opt.passphrase = l.passphrase;
  opt.seed = seed;
  Pool::format(handles(), layout, seed);
  vol = std::make_unique<Volume>(handles(), opt);
}
void TestPool::reopen() {
  vol.reset();
  vol = std::make_unique<Volume>(handles(), opt);
}
void TestPool::crash() {
  vol->abandon();
  vol.reset();
  vol = std::make_unique<Volume>(handles(), opt);
}
void TestPool::put(const Bytes& path, const Bytes& data) {
  i64 fd = vol->open("main", path, kWrite | kCreate | kTrunc);
  CHECK_MSG(fd >= 0, err_text(fd));
  i64 r = vol->pwrite(fd, data, 0);
  CHECK_MSG(r == i64(data.size()), path + " " + err_text(r));
  CHECK_EQ(vol->close(fd), 0);
}
Bytes TestPool::get(const Bytes& path, const Bytes& ds) {
  i64 fd = vol->open(ds, path, kRead);
  CHECK_MSG(fd >= 0, path + " " + err_text(fd));
  Stat st;
  vol->fstat(fd, st);
  Bytes b(st.size, 0);
  i64 r = vol->pread(fd, b.data(), st.size, 0);
  vol->close(fd);
  CHECK_MSG(r == i64(st.size), path + " " + err_text(r));
  return b;
}
void TestPool::check() {
  auto r = vol->fsck(true);
  CHECK_MSG(r.clean(), r.problems.empty() ? "" : r.problems[0]);
}
Bytes noise(u64 seed, size_t n) {
  Rng rng(seed);
  Bytes b(n, 0);
  for (size_t i = 0; i < n; i += 8) {
    char t[8];
    store64(t, rng.next());
    memcpy(b.data() + i, t, std::min<size_t>(8, n - i));
  }
  return b;
}
Layout small_layout() {
  Layout l;
  l.log_blocks = 16;
  return l;
}
Layout mirror(int copies) {
  Layout l = small_layout();
  l.parity = copies - 1;
  l.max_data = 1;
  return l;
}
Layout parity(int p) {
  Layout l = small_layout();
  l.parity = p;
  return l;
}
}  // namespace strata

int main(int argc, char** argv) {
  int failed = 0, ran = 0;
  for (auto& t : test_cases()) {
    bool want = argc < 2;
    for (int i = 1; i < argc; i++) want |= std::string(t.name).find(argv[i]) != std::string::npos;
    if (!want) continue;
    ran++;
    auto t0 = std::chrono::steady_clock::now();
    std::string err;
    try {
      t.fn();
    } catch (const Failure& f) {
      err = f.what;
    } catch (const std::exception& e) {
      err = std::string("exception: ") + e.what();
    }
    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    printf("%s %-44s %7.2fs\n", err.empty() ? "ok  " : "FAIL", t.name, s);
    if (!err.empty()) printf("%s\n", err.c_str()), failed++;
    fflush(stdout);
  }
  printf("%d tests, %d failed\n", ran, failed);
  return failed || !ran;
}
