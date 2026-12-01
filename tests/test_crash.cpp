// Crash consistency: every simulated power failure must leave a state the specification allows.
#include "crash.hpp"
#include "harness.hpp"

using namespace strata;

namespace {
CrashReport campaign(const char* label, CrashOptions o, u64 first, u64 runs, size_t length) {
  CrashReport total;
  for (u64 s = 0; s < runs; s++) {
    o.seed = first + s;
    auto cmds = random_workload(first + s, length);
    auto r = crash_test(cmds, o);
    total.add(r);
    if (!r.failures.empty()) {
      std::string text;
      for (auto& c : minimise_crash(cmds, o)) text += c + "\n";
      FAIL(std::string(label) + " seed " + std::to_string(o.seed) + ": " + r.failures[0] + "\nminimised to:\n" + text);
    }
  }
  note("%s: %llu states (%llu torn, %llu nested), %llu epochs, %llu of them exhaustive", label,
       (unsigned long long)total.states, (unsigned long long)total.torn, (unsigned long long)total.nested,
       (unsigned long long)total.epochs, (unsigned long long)total.exhaustive);
  return total;
}
CrashOptions base_options() {
  CrashOptions o;
  o.layout = small_layout();
  o.layout.record = 4096;
  return o;
}
}  // namespace

TEST(crash_random_single) { campaign("single device", base_options(), 100, scale(10), 40); }
TEST(crash_random_large_records) {
  auto o = base_options();
  o.layout.record = 32768;
  campaign("32K records", o, 200, scale(6), 40);
}
TEST(crash_random_mirror) {
  auto o = base_options();
  o.layout = mirror(2);
  o.devices = 2;
  campaign("2-way mirror", o, 300, scale(5), 30);
}
TEST(crash_random_parity) {
  auto o = base_options();
  o.layout = parity(1);
  o.layout.record = 8192;
  o.devices = 3;
  campaign("single parity on 3", o, 400, scale(5), 30);
}
TEST(crash_random_encrypted) {
  auto o = base_options();
  o.layout.passphrase = "k";
  campaign("encrypted", o, 500, scale(4), 30);
}
TEST(crash_random_dedup) {
  auto o = base_options();
  o.layout.dedup = true;
  campaign("dedup", o, 600, scale(4), 30);
}
// A tiny log forces fsync to fall back to full commits in the middle of workloads.
TEST(crash_random_tiny_log) {
  auto o = base_options();
  o.layout.log_blocks = 4;
  campaign("4-block log", o, 700, scale(5), 40);
}

// Power failures while data is being moved: defragmentation, trim and device removal.
TEST(crash_during_maintenance) {
  CrashReport total;
  for (u64 s = 1; s <= scale(4); s++) {
    auto o = base_options();
    o.devices = 2;
    o.seed = s;
    o.random_states = 60;
    std::vector<std::string> cmds = {"create /a", "create /b", "write /a 0 40000 1", "snap one", "write /b 0 30000 2"};
    for (u64 i = 0; i < 6; i++) {
      cmds.push_back("write /a " + std::to_string((i * 13 + s) % 9 * 4096) + " 5000 " + std::to_string(i + 3));
      cmds.push_back("sync");
    }
    for (const char* c : {"reflink /b /a", "defrag", "trim", "write /b 8192 9000 7", "removedev 0", "write /a 0 100 9", "fsync", "trim"})
      cmds.push_back(c);
    auto r = crash_test(cmds, o);
    total.add(r);
    if (!r.failures.empty()) FAIL("seed " + std::to_string(s) + ": " + r.failures[0]);
  }
  note("%llu states, %llu epochs", (unsigned long long)total.states, (unsigned long long)total.epochs);
}

// Bounded model checking: every sequence of three commands from a small alphabet, each followed
// by fsync, with every subset of in-flight blocks.
TEST(crash_exhaustive_small_configurations) {
  const std::vector<std::string> alphabet = {"write /a 0 5000 3", "rename /a /b 0", "unlink /b", "trunc /a 10",
                                             "link /a /b",        "snap s",         "fsync",     "rename /b /a 2"};
  auto o = base_options();
  o.layout.compress = false;
  o.max_bits = 10;
  o.tears = false;
  o.nested_every = 0;
  o.blocks = 256;
  CrashReport total;
  u64 runs = 0, seen = 0, stride = scale(8) < 8 ? 8 : 1;  // reduced under sanitizers
  for (auto& a : alphabet)
    for (auto& b : alphabet)
      for (auto& c : alphabet) {
        if (seen++ % stride) continue;
        auto r = crash_test({"create /a", "write /a 0 900 1", "sync", a, b, c, "fsync"}, o);
        total.add(r);
        runs++;
        if (!r.failures.empty()) FAIL(a + "; " + b + "; " + c + ": " + r.failures[0]);
      }
  note("%llu sequences, %llu states, %llu of %llu epochs exhaustive", (unsigned long long)runs,
       (unsigned long long)total.states, (unsigned long long)total.exhaustive, (unsigned long long)total.epochs);
}

// Each deliberate defect must be caught. A crash tester that misses one is not testing.
TEST(crash_planted_bugs_are_found) {
  struct {
    Bug bug;
    const char* name;
  } bugs[] = {
      {Bug::kNoFlushBeforeUber, "no flush before the uberblock"},
      {Bug::kNoLogFlush, "no flush after a log record"},
      {Bug::kSkipChecksum, "checksums not verified"},
      {Bug::kReuseFreed, "freed blocks reused at once"},
      {Bug::kReorderLog, "log records reordered"},
      {Bug::kTornTransaction, "transaction split over log records"},
      {Bug::kInPlaceUber, "uberblock overwritten in place"},
      {Bug::kSkipLogReplay, "log never replayed"},
  };
  for (auto& b : bugs) {
    auto o = base_options();
    o.bug = b.bug;
    CrashReport total;
    size_t shortest = 0;
    for (u64 s = 1; s <= 60 && total.failures.empty(); s++) {
      o.seed = s;
      auto cmds = random_workload(9000 + s, 40);
      total.add(crash_test(cmds, o));
      if (!total.failures.empty()) shortest = minimise_crash(cmds, o).size();
    }
    if (total.failures.empty()) FAIL(std::string("not detected: ") + b.name + " after " + std::to_string(total.states) + " states");
    note("%-36s found after %6llu states, %zu commands: %.60s", b.name, (unsigned long long)total.states, shortest,
         total.failures[0].c_str());
  }
}
