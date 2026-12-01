// Threads: linearizable metadata, readers racing with commits, and a checker that can say no.
#include <atomic>
#include <chrono>
#include <thread>
#include <unordered_set>

#include "harness.hpp"

using namespace strata;

namespace {
struct Event {
  std::string cmd, result;
  u64 start, end;
};

// Wing and Gong's search with memoisation: is there an order of the events, consistent with
// real time, that the sequential specification explains?
bool linearizable(const std::vector<Event>& h, const Model& initial) {
  std::unordered_set<std::string> dead;
  std::function<bool(u64, const Model&)> go = [&](u64 done, const Model& m) {
    if (done == (1ull << h.size()) - 1) return true;
    std::string key = std::to_string(done) + "|" + m.dump();
    if (dead.count(key)) return false;
    u64 earliest = UINT64_MAX;
    for (size_t i = 0; i < h.size(); i++)
      if (!(done >> i & 1)) earliest = std::min(earliest, h[i].end);
    for (size_t i = 0; i < h.size(); i++) {
      if (done >> i & 1 || h[i].start > earliest) continue;
      Model next = m;
      if (next.exec(h[i].cmd) == h[i].result && go(done | 1ull << i, next)) return true;
    }
    dead.insert(key);
    return false;
  };
  return go(0, initial);
}

std::string metadata_command(Rng& r) {
  static const char* names[] = {"/a", "/b", "/d/a", "/d/b", "/d"};
  auto n = [&] { return std::string(names[r.below(5)]); };
  switch (r.below(10)) {
    case 0: return "create " + n();
    case 1: return "mkdir " + n();
    case 2: case 3: return "rename " + n() + " " + n() + " " + std::to_string(r.below(3));
    case 4: return "link " + n() + " " + n();
    case 5: return "unlink " + n();
    case 6: return "rmdir " + n();
    case 7: return "setx " + n() + " x v" + std::to_string(r.below(100));
    case 8: return "getx " + n() + " x";
    default: return "lstat " + n();
  }
}
}  // namespace

TEST(linearizability_checker_rejects_bad_histories) {
  Model m(32768);
  // Two overlapping creates of one name cannot both succeed.
  CHECK(!linearizable({{"create /a", "0", 1, 4}, {"create /a", "0", 2, 3}}, m));
  CHECK(linearizable({{"create /a", "0", 1, 4}, {"create /a", "EEXIST", 2, 3}}, m));
  // A read that starts after a create finished must see it.
  CHECK(!linearizable({{"create /a", "0", 1, 2}, {"lstat /a", "ENOENT", 3, 4}}, m));
  CHECK(linearizable({{"create /a", "0", 1, 4}, {"lstat /a", "ENOENT", 2, 3}}, m));
  // No moment exists when both names are missing during a rename.
  CHECK(!linearizable({{"create /a", "0", 1, 2}, {"rename /a /b 0", "0", 3, 10}, {"lstat /b", "ENOENT", 4, 5},
                       {"lstat /a", "ENOENT", 6, 7}, {"lstat /b", "ENOENT", 8, 9}}, m));
}

TEST(concurrent_metadata_is_linearizable) {
  u64 rounds = scale(250), overlaps = 0, events = 0;
  for (u64 round = 0; round < rounds; round++) {
    TestPool p(1, 1024, small_layout(), round + 1);
    std::atomic<u64> tick{0};
    std::vector<std::vector<Event>> per(4);
    std::atomic<int> ready{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; t++)
      ts.emplace_back([&, t] {
        Rng r(round * 10 + u64(t));
        Driver d(*p.vol);
        ready++;
        while (ready < 4) std::this_thread::yield();
        for (int i = 0; i < 6; i++) {
          Event e;
          e.cmd = metadata_command(r);
          e.start = tick++;
          e.result = d.exec(e.cmd);
          e.end = tick++;
          per[size_t(t)].push_back(e);
        }
      });
    for (auto& t : ts) t.join();
    std::vector<Event> h;
    for (auto& v : per) h.insert(h.end(), v.begin(), v.end());
    for (auto& a : h)
      for (auto& b : h) overlaps += &a < &b && a.start < b.end && b.start < a.end;
    events += h.size();
    if (!linearizable(h, Model(32768))) {
      std::string text;
      for (auto& e : h)
        text += std::to_string(e.start) + ".." + std::to_string(e.end) + " " + e.cmd + " -> " + e.result + "\n";
      FAIL("not linearizable:\n" + text);
    }
    auto r = p.vol->fsck(false);
    CHECK_MSG(r.clean(), r.problems.empty() ? "" : r.problems[0]);
  }
  note("%llu histories, %llu operations, %llu overlapping pairs", (unsigned long long)rounds,
       (unsigned long long)events, (unsigned long long)overlaps);
  CHECK(overlaps > rounds);
}

// One descriptor shared by a transaction and by plain readers and writers: no deadlock, and
// appends from both sides all arrive.
TEST(shared_descriptor_with_transactions) {
  TestPool p(1, 4096);
  i64 fd = p->open("main", "/log", kRead | kWrite | kCreate | kAppend);
  std::vector<std::thread> ts;
  int n = int(scale(200));
  ts.emplace_back([&] {
    for (int i = 0; i < n; i++) p->transact([&] { return p->write(fd, "tt") == 2; });
  });
  ts.emplace_back([&] {
    for (int i = 0; i < n; i++) p->write(fd, "w");
  });
  ts.emplace_back([&] {
    char b[8];
    for (int i = 0; i < n; i++) p->read(fd, b, 8), p->seek(fd, 0, 0);
  });
  for (auto& t : ts) t.join();
  Stat st;
  p->fstat(fd, st);
  CHECK_EQ(st.size, u64(3 * n));
  p->close(fd);
  p.check();
}

// Readers do device I/O without the lock. Writers, commits, snapshots and frees go on around
// them; a torn or stale read would show as a record that mixes two generations.
TEST(readers_race_with_commits) {
  for (bool redundant : {false, true}) {
    Layout l = redundant ? mirror(2) : small_layout();
    l.record = 8192;
    TestPool p(redundant ? 2 : 1, 4096, l);
    p.vol.reset();
    p.opt.arc_bytes = 1 << 14;  // nearly no cache: reads hit the devices
    p.opt.prefetch = true;
    p.vol = std::make_unique<Volume>(p.handles(), p.opt);
    auto body = [](u64 gen) {
      Bytes b;
      while (b.size() < 8192) b += noise(gen, 64);
      return b;
    };
    for (int f = 0; f < 4; f++) p.put("/f" + std::to_string(f), body(0));
    std::atomic<bool> stop{false};
    std::atomic<u64> reads{0}, bad{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 2; t++)
      ts.emplace_back([&, t] {
        Rng r(u64(t) + 50);
        Bytes buf(8192, 0);
        while (!stop) {
          i64 fd = p->open("main", "/f" + std::to_string(r.below(4)), kRead);
          if (fd < 0 || p->pread(fd, buf.data(), 8192, 0) != 8192) bad++;
          p->close(fd);
          for (size_t i = 64; i < 8192; i += 64)
            if (buf.compare(i, 64, buf, 0, 64) != 0) {
              bad++;
              break;
            }
          reads++;
        }
      });
    ts.emplace_back([&] {
      Rng r(1);
      for (u64 gen = 1; gen <= scale(300); gen++) {
        i64 fd = p->open("main", "/f" + std::to_string(r.below(4)), kWrite);
        p->pwrite(fd, body(gen), 0);
        if (gen % 3 == 0) p->fsync(fd);
        p->close(fd);
        if (gen % 5 == 0) p->sync();
        std::this_thread::yield();
        if (gen % 40 == 0) p->transact([&] { p->unlink("main", "/f0"); return false; });
      }
      stop = true;
    });
    ts.emplace_back([&] {
      for (int i = 0; !stop; i++) {
        Bytes n = "s" + std::to_string(i);
        p->snapshot("main", n);
        if (i % 4 == 0) p->scrub();
        p->destroy("main@" + n);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    });
    for (auto& t : ts) t.join();
    CHECK_EQ(bad.load(), 0u);
    p.check();
    note("%s: %llu reads", redundant ? "mirror" : "single", (unsigned long long)reads.load());
  }
}
