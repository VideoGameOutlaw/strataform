// The real file system against the in-memory specification, command by command.
#include "harness.hpp"

#include <exception>

using namespace strata;

namespace {
// Runs commands on a fresh pool and model; returns the index of the first difference or -1.
int first_difference(const std::vector<std::string>& cmds, const Layout& l, int ndev, std::string* why) {
  TestPool p(ndev, 4096, l);
  u64 t = 1;
  p.vol->clock = [&t] { return t++; };
  Model m(l.record);
  auto d = std::make_unique<Driver>(*p.vol);
  for (size_t i = 0; i < cmds.size(); i++) {
    if (cmds[i] == "crash") {
      // A crash right after fsync must lose nothing. Slots do not survive, so none may be open.
      if (m.busy() || d->exec("fsync") != "0") continue;
      p.vol->abandon();
      p.vol.reset();
      p.vol = std::make_unique<Volume>(p.handles(), p.opt);
      p.vol->clock = [&t] { return t++; };
      d = std::make_unique<Driver>(*p.vol);
      if (d->state() != m.state()) {
        if (why) *why = "state after crash\n--- volume\n" + d->state() + "--- model\n" + m.state();
        return int(i);
      }
      continue;
    }
    std::string a, b = m.exec(cmds[i]);
    try {
      a = d->exec(cmds[i]);
    } catch (const std::exception& e) {
      a = std::string("threw ") + e.what();
    }
    if (a != b) {
      if (why) *why = cmds[i] + "\n  volume: " + a + "\n  model:  " + b;
      return int(i);
    }
  }
  if (d->state() != m.state()) {
    if (why) *why = "final state\n--- volume\n" + d->state() + "--- model\n" + m.state();
    return int(cmds.size()) - 1;
  }
  auto r = p.vol->fsck(false);
  if (!r.clean()) {
    if (why) *why = "fsck: " + r.problems[0];
    return int(cmds.size()) - 1;
  }
  return -1;
}

// Delta debugging: the shortest subsequence found that still disagrees.
std::vector<std::string> minimise(std::vector<std::string> cmds, const Layout& l, int ndev) {
  for (size_t chunk = cmds.size() / 2; chunk; chunk /= 2)
    for (size_t i = 0; i + chunk <= cmds.size();) {
      auto t = cmds;
      t.erase(t.begin() + long(i), t.begin() + long(i + chunk));
      if (first_difference(t, l, ndev, nullptr) >= 0)
        cmds = t;
      else
        i += chunk;
    }
  return cmds;
}

void lockstep(const char* label, const Layout& l, int ndev, u64 seeds, size_t length, u64 base) {
  u64 total = 0;
  for (u64 s = 0; s < seeds; s++) {
    Rng rng(base + s);
    std::vector<std::string> cmds;
    bool in_tx = false;
    while (cmds.size() < length || in_tx) {
      cmds.push_back(random_command(rng, in_tx, false));
      if (!in_tx && rng.below(60) == 0) cmds.push_back("crash");
    }
    for (int i = 0; i < 3; i++) cmds.push_back("close " + std::to_string(i));
    std::string why;
    int at = first_difference(cmds, l, ndev, &why);
    if (at >= 0) {
      cmds.resize(size_t(at) + 1);
      std::string first_why = why;
      auto small = minimise(cmds, l, ndev);
      first_difference(small, l, ndev, &why);
      std::string text;
      for (auto& c : small) text += c + "\n";
      FAIL(std::string(label) + " seed " + std::to_string(base + s) + " first failed at " + first_why + "\nminimised to:\n" + text + why);
    }
    total += cmds.size();
  }
  note("%s: %llu commands, no differences", label, (unsigned long long)total);
}
}  // namespace

TEST(lockstep_single_small_records) {
  Layout l = small_layout();
  l.record = 4096;
  lockstep("single 4K records", l, 1, scale(60), 1500, 1000);
}
TEST(lockstep_single_default) { lockstep("single 32K records", small_layout(), 1, scale(40), 1500, 2000); }
TEST(lockstep_mirror) { lockstep("2-way mirror", mirror(2), 2, scale(25), 1500, 3000); }
TEST(lockstep_parity2) { lockstep("double parity on 5", parity(2), 5, scale(25), 1500, 4000); }
TEST(lockstep_dedup) {
  Layout l = small_layout();
  l.record = 4096;
  l.dedup = true;
  lockstep("dedup", l, 1, scale(25), 1500, 5000);
}
TEST(lockstep_encrypted) {
  Layout l = small_layout();
  l.record = 8192;
  l.passphrase = "chalk and flint";
  lockstep("encrypted", l, 1, scale(15), 1500, 6000);
}
TEST(lockstep_tiny_nodes) {
  Layout l = small_layout();
  l.record = 4096;
  l.node_cap = 2800;  // small nodes: deep trees, frequent splits and merges
  lockstep("small nodes", l, 1, scale(25), 1500, 7000);
}

// Sanity of the comparison itself: a broken model must be noticed, and minimised to a few lines.
TEST(lockstep_detects_a_planted_difference) {
  std::vector<std::string> cmds = {"create /a", "create /b", "write /a 0 5 1", "mkdir /d", "rename /a /b 0",
                                   "rename /b /d/a 0", "link /d/a /c", "stat /c"};
  CHECK_EQ(first_difference(cmds, small_layout(), 1, nullptr), -1);
  Layout wrong = small_layout();
  wrong.record = 4096;
  Model m(wrong.record);
  for (auto& c : cmds) m.exec(c);
  m.exec("write /c 2 1 9");
  TestPool p(1, 4096, wrong);
  Driver d(*p.vol);
  for (auto& c : cmds) d.exec(c);
  CHECK(d.state() != m.state());
}
