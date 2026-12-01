#include "crash.hpp"

#include <algorithm>
#include <exception>
#include <utility>

namespace strata {

namespace {

using Images = std::vector<std::shared_ptr<MemDisk>>;

Images copy(const Images& src) {
  Images out;
  for (auto& d : src) out.push_back(std::make_shared<MemDisk>(*d));
  return out;
}
std::vector<DiskP> handles(const Images& d) { return {d.begin(), d.end()}; }

void land(Images& img, const DiskEvent& e) { img[size_t(e.dev)]->data[e.block] = e.data; }

// The block as it might look if power failed while it was being written: a mix of old and new
// 512-byte sectors, or the new content with one bit wrong.
void apply_torn(Images& img, const DiskEvent& e, Rng& rng) {
  auto& slot = img[size_t(e.dev)]->data[e.block];
  Bytes mix = slot ? *slot : Bytes(kBlock, 0);
  if (rng.below(4) == 0) {
    mix = *e.data;
    mix[rng.below(kBlock)] ^= char(1 << rng.below(8));
  } else {
    u64 mask = 1 + rng.below(254);  // neither all old nor all new
    for (u32 s = 0; s < 8; s++)
      if (mask >> s & 1) mix.replace(s * 512, 512, e.data->substr(s * 512, 512));
  }
  slot = std::make_shared<const Bytes>(std::move(mix));
}

struct Checker {
  const CrashOptions& opt;
  const std::vector<Bytes>& states;
  CrashReport& rep;
  Rng rng;

  OpenOptions open_options(u64 seed) const {
    OpenOptions o;
    o.passphrase = opt.layout.passphrase;
    o.bug = opt.bug;
    o.seed = seed;
    o.arc_bytes = 1 << 20;
    return o;
  }

  // Mounts `img` and checks it. Returns an empty string or what is wrong.
  std::string verify(const Images& img, size_t lo, size_t hi) {
    try {
      Volume v(handles(img), open_options(rng.next() | 1));
      Driver d(v);
      Bytes s = d.state();
      auto fs = v.fsck(true);
      v.abandon();
      if (!fs.clean()) return "fsck: " + fs.problems[0];
      for (size_t i = hi + 1; i-- > lo;)
        if (states[i] == s) return "";
      for (size_t i = 0; i < states.size(); i++)
        if (states[i] == s)
          return "recovered to state " + std::to_string(i) + ", allowed " + std::to_string(lo) + ".." +
                 std::to_string(hi);
      return "recovered state matches no prefix of the workload (allowed " + std::to_string(lo) + ".." +
             std::to_string(hi) + ")";
    } catch (const std::exception& e) {
      return std::string("mount failed: ") + e.what();
    }
  }

  void check(const Images& img, size_t lo, size_t hi, const std::string& how) {
    rep.states++;
    bool nest = opt.nested_every && rep.states % u64(opt.nested_every) == 0;
    Images work = copy(img);
    if (!nest) {
      report(verify(work, lo, hi), how);
      return;
    }
    // Crash again while recovering, at a random point with a random subset in flight.
    auto trace = std::make_shared<DiskTrace>();
    std::vector<DiskP> rec;
    for (size_t i = 0; i < work.size(); i++)
      rec.push_back(std::make_shared<RecordingDisk>(*work[i], trace, int(i)));
    try {
      Volume v(rec, open_options(rng.next() | 1));
      v.abandon();
    } catch (const std::exception& e) {
      report(std::string("mount failed: ") + e.what(), how);
      return;
    }
    for (int round = 0; round < 3; round++) {
      Images twice = copy(img);
      size_t stop = rng.below(trace->events.size() + 1), start = 0;
      for (size_t i = 0; i < stop; i++)
        if (trace->events[i].kind == DiskEvent::kFlush) start = i;
      for (size_t i = 0; i < stop; i++)
        if (trace->events[i].kind == DiskEvent::kWrite && (i < start || rng.below(2)))
          land(twice, trace->events[i]);
      rep.nested++;
      report(verify(twice, lo, hi), how + ", then a crash during recovery");
    }
  }

  void report(const std::string& bad, const std::string& how) {
    if (!bad.empty() && rep.failures.size() < opt.stop_after) rep.failures.push_back(how + ": " + bad);
  }
  bool done() const { return rep.failures.size() >= opt.stop_after; }

  void epoch(const Images& durable, const std::vector<DiskEvent>& fly, size_t lo, size_t hi, size_t index) {
    size_t n = fly.size();
    rep.epochs++;
    rep.blocks_in_flight += n;
    auto with = [&](auto chosen, const std::string& how) {
      if (done()) return;
      Images img = copy(durable);
      for (size_t i = 0; i < n; i++)
        if (chosen(i)) land(img, fly[i]);
      check(img, lo, hi, "epoch " + std::to_string(index) + " (" + std::to_string(n) + " in flight), " + how);
    };
    if (n <= size_t(opt.max_bits)) {
      rep.exhaustive++;
      for (u64 m = 0; m < 1ull << n; m++)
        with([&](size_t i) { return m >> i & 1; }, "subset " + std::to_string(m));
    } else {
      for (size_t k = 0; k <= n; k++)
        with([&](size_t i) { return i < k; }, "first " + std::to_string(k));
      for (size_t k = 0; k < n; k++) {
        with([&](size_t i) { return i != k; }, "all but " + std::to_string(k));
        with([&](size_t i) { return i == k; }, "only " + std::to_string(k));
      }
      for (int r = 0; r < opt.random_states; r++) {
        std::vector<bool> pick(n);
        for (size_t i = 0; i < n; i++) pick[i] = rng.below(2);
        with([&](size_t i) { return bool(pick[i]); }, "random subset");
      }
    }
    if (!opt.tears) return;
    for (size_t k = 0; k < n; k++)
      for (int mode = 0; mode < 2 && !done(); mode++) {
        Images img = copy(durable);
        for (size_t i = 0; i < n; i++) {
          if (i == k)
            apply_torn(img, fly[i], rng);
          else if (mode ? true : rng.below(2))
            land(img, fly[i]);
        }
        rep.torn++;
        check(img, lo, hi, "epoch " + std::to_string(index) + ", block " + std::to_string(k) + " torn");
      }
  }
};

}  // namespace

void CrashReport::add(const CrashReport& o) {
  epochs += o.epochs, exhaustive += o.exhaustive, states += o.states, torn += o.torn, nested += o.nested;
  blocks_in_flight += o.blocks_in_flight;
  failures.insert(failures.end(), o.failures.begin(), o.failures.end());
}

CrashReport crash_test(const std::vector<std::string>& commands, const CrashOptions& o) {
  CrashReport rep;
  Images base;
  for (int i = 0; i < o.devices; i++) base.push_back(std::make_shared<MemDisk>(o.blocks));
  Layout l = o.layout;
  l.kdf_iters = 2;
  Pool::format(handles(base), l, o.seed);
  std::vector<Bytes> states;
  Checker c{o, states, rep, Rng(o.seed * 7919 + 1)};
  { Volume v(handles(base), c.open_options(o.seed)); }  // creates the main dataset

  auto trace = std::make_shared<DiskTrace>();
  std::vector<DiskP> rec;
  for (size_t i = 0; i < base.size(); i++) rec.push_back(std::make_shared<RecordingDisk>(*base[i], trace, int(i)));
  Model model(l.record);
  states.push_back(model.state());
  {
    // Marks: 2 * i when command i starts, 2 * i + 1 once it has promised durability.
    Volume v(rec, c.open_options(o.seed + 1));
    u64 t = 1;
    v.clock = [&t] { return t++; };
    Driver d(v);
    for (size_t i = 0; i < commands.size(); i++) {
      trace->mark(2 * i);
      std::string a = d.exec(commands[i]), b = model.exec(commands[i]);
      states.push_back(model.state());
      if (a != b) {
        rep.failures.push_back("before any crash: " + commands[i] + " gave " + a + ", expected " + b);
        v.abandon();
        return rep;
      }
      auto verb = split_words(commands[i])[0];
      if (a == "0" && (verb == "fsync" || verb == "sync" || verb == "snap" || verb == "dropsnap"))
        trace->mark(2 * i + 1);
    }
    v.abandon();
  }

  Images durable = copy(base);
  std::vector<DiskEvent> fly;
  size_t lo = 0, hi = 0, index = 0;
  bool last_flush = true;
  auto end_epoch = [&] {
    c.epoch(durable, fly, lo, hi, index++);
    for (auto& e : fly) land(durable, e);
    fly.clear();
  };
  for (auto& e : trace->events) {
    if (c.done()) return rep;
    if (e.kind == DiskEvent::kMark) {
      size_t i = size_t(e.mark / 2);
      hi = std::max(hi, i + 1);
      if (e.mark & 1) lo = i + 1;
    } else if (e.kind == DiskEvent::kWrite) {
      fly.push_back(e);
      last_flush = false;
    } else if (!last_flush) {
      end_epoch();  // one barrier covers all devices: a crash between them is a subset of this epoch
      last_flush = true;
    }
  }
  if (!c.done()) end_epoch();
  return rep;
}

std::vector<std::string> random_workload(u64 seed, size_t commands) {
  Rng rng(seed);
  std::vector<std::string> out = {"mkdir /d", "mkdir /d/e", "create /a", "create /d/b", "write /a 0 9000 5", "sync"};
  bool in_tx = false;
  while (out.size() < commands || in_tx) {
    out.push_back(random_command(rng, in_tx, true));
    if (!in_tx && rng.below(8) == 0) out.push_back("sync");
  }
  return out;
}

std::vector<std::string> minimise_crash(std::vector<std::string> cmds, const CrashOptions& o) {
  for (size_t chunk = cmds.size() / 2; chunk; chunk /= 2)
    for (size_t i = 0; i + chunk <= cmds.size();) {
      auto t = cmds;
      t.erase(t.begin() + long(i), t.begin() + long(i + chunk));
      auto r = crash_test(t, o);
      if (!r.failures.empty() && r.failures[0].rfind("before", 0) != 0)
        cmds = t;
      else
        i += chunk;
    }
  return cmds;
}

}  // namespace strata
