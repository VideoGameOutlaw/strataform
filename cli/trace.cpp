// Recorded runs for the browser model: parity vectors, tree shapes after every commit, and the
// outcome of every possible crash of a small workload. Printed as JSON.
#include <cstdio>

#include "cli.hpp"
#include "crash.hpp"
#include "rs.hpp"

namespace strata {

namespace {
std::string hex(std::string_view s) {
  std::string o;
  char b[3];
  for (char c : s) snprintf(b, 3, "%02x", u8(c)), o += b;
  return o;
}

// A node as [keys] for leaves or [[bound, child], ...] for internal nodes.
std::string shape(const Tree& t, const CNodeP& n) {
  if (!n) return "null";
  std::string out = n->leaf ? "{\"keys\":[" : "{\"kids\":[";
  for (size_t i = 0; i < n->e.size(); i++) {
    if (i) out += ",";
    if (n->leaf) out += "\"" + n->e[i].key.substr(9) + "\"";
    else out += "[\"" + n->e[i].key.substr(9) + "\"," + shape(t, t.child(n->e[i])) + "]";
  }
  return out + "]}";
}

void trees() {
  for (u64 seed = 1; seed <= 6; seed++) {
    Layout l;
    l.meta_dup = false;
    l.log_blocks = 4;
    auto disk = std::make_shared<MemDisk>(4096);
    Pool::format({disk}, l, seed);
    OpenOptions o;
    o.seed = seed;
    o.max_entries = 4;
    o.arc_bytes = 1 << 22;
    Pool pool({disk}, o);
    Tree t(&pool, Tree::kFs);
    std::vector<Bp> snaps;
    Rng rng(seed);
    printf("%s{\"fanout\":4,\"steps\":[", seed > 1 ? "," : "");
    auto live = [&] {
      u64 n = 0;
      for (u64 w : pool.devs[0].live) n += u64(__builtin_popcountll(w));
      return n;
    };
    bool first = true;
    for (int step = 0; step < 60; step++) {
      std::string ops = "";
      int n = 1 + int(rng.below(4));
      for (int i = 0; i < n; i++) {
        char name[8];
        snprintf(name, sizeof name, "k%02d", int(rng.below(40)));
        bool del = rng.below(100) < (step > 40 ? 60u : 25u);
        Bytes key(8, 0);
        key += "\x10";
        key += name;
        if (del) t.del(key);
        else t.put(key, "v");
        ops += std::string(i ? "," : "") + "[\"" + (del ? "del" : "put") + "\",\"" + name + "\"]";
      }
      u64 before = pool.stats.node_writes;
      Bp root = t.flush(pool.open_txg());
      u64 written = pool.stats.node_writes - before;
      std::string snap = "null";
      if (rng.below(5) == 0 && !root.null()) {
        snaps.push_back(root);
        pool.ref(root);
        snap = "\"take\"";
      } else if (rng.below(8) == 0 && !snaps.empty()) {
        // Drop the oldest snapshot.
        std::function<void(const Bp&)> drop = [&](const Bp& b) {
          if (pool.refs(b) == 1) {
            CNodeP node = pool.load_node(b);
            if (!node->leaf)
              for (auto& e : node->e) drop(Bp::decode(e.val));
          }
          pool.unref(b);
        };
        drop(snaps.front());
        snaps.erase(snaps.begin());
        snap = "\"drop\"";
      }
      std::map<u32, u32> hist;
      for (auto& [addr, r] : pool.ref_table()) hist[r]++;
      std::string refs;
      for (auto& [r, c] : hist) refs += (refs.empty() ? "" : ",") + ("[" + std::to_string(r) + "," + std::to_string(c) + "]");
      printf("%s\n{\"ops\":[%s],\"snap\":%s,\"written\":%llu,\"live\":%llu,\"refs\":[%s],\"tree\":%s}", first ? "" : ",",
             ops.c_str(), snap.c_str(), (unsigned long long)written, (unsigned long long)live(), refs.c_str(),
             shape(t, t.top()).c_str());
      first = false;
      pool.finish_commit({});
    }
    printf("]}");
  }
}

void parity() {
  bool first = true;
  Rng rng(42);
  for (int k = 1; k <= 6; k++)
    for (int p = 1; p <= 3; p++) {
      std::vector<Bytes> data;
      for (int i = 0; i < k; i++) {
        Bytes b;
        put_be(b, rng.next(), 8);
        data.push_back(b);
      }
      auto par = rs_encode(data, p);
      printf("%s\n{\"k\":%d,\"data\":[", first ? "" : ",", k);
      for (int i = 0; i < k; i++) printf("%s\"%s\"", i ? "," : "", hex(data[size_t(i)]).c_str());
      printf("],\"parity\":[");
      for (int j = 0; j < p; j++) printf("%s\"%s\"", j ? "," : "", hex(par[size_t(j)]).c_str());
      printf("],\"crc\":%u}", crc32c(data[0]));
      first = false;
    }
}

// Every epoch of a small workload: what was in flight, and for every subset the index of the
// specification state the real recovery code produced.
void crashes(Bug bug) {
  std::vector<std::string> cmds = {"create /a", "sync", "write /a 0 300 1", "fsync", "write /a 0 9000 2", "fsync", "create /b",
                                   "fsync", "rename /b /a 0", "sync", "mkdir /d", "create /d/x", "sync"};
  auto base = std::make_shared<MemDisk>(256);
  Layout l;
  l.log_blocks = 8;
  l.meta_dup = false;
  Pool::format({base}, l, 5);
  OpenOptions o;
  o.seed = 5;
  o.bug = bug;
  { Volume v({base}, o); }
  auto trace = std::make_shared<DiskTrace>();
  auto rec = std::make_shared<RecordingDisk>(*base, trace, 0);
  Model model(l.record);
  std::vector<Bytes> states = {model.state()};
  {
    Volume v({rec}, o);
    Driver d(v);
    for (auto& c : cmds) {
      d.exec(c);
      model.exec(c);
      states.push_back(model.state());
    }
    v.abandon();
  }
  printf("{\"commands\":[");
  for (size_t i = 0; i < cmds.size(); i++) printf("%s\"%s\"", i ? "," : "", cmds[i].c_str());
  printf("],\"epochs\":[");
  MemDisk durable(*base);
  std::vector<DiskEvent> fly;
  bool first = true;
  for (auto& e : trace->events) {
    if (e.kind == DiskEvent::kWrite) {
      fly.push_back(e);
      continue;
    }
    if (e.kind != DiskEvent::kFlush || fly.empty()) continue;
    printf("%s\n{\"writes\":[", first ? "" : ",");
    first = false;
    for (size_t i = 0; i < fly.size(); i++) {
      u32 b = fly[i].block;
      printf("%s\"%s\"", i ? "," : "", b < kLogStart ? "uber" : b < kLogStart + 16 ? "log" : "tree");
    }
    printf("],\"outcome\":[");
    for (u64 m = 0; m < 1ull << fly.size(); m++) {
      auto img = std::make_shared<MemDisk>(durable);
      for (size_t i = 0; i < fly.size(); i++)
        if (m >> i & 1) img->data[fly[i].block] = fly[i].data;
      int which = -1;
      try {
        Volume v({img}, o);
        Driver d(v);
        Bytes s = d.state();
        v.abandon();
        for (size_t i = 0; i < states.size(); i++)
          if (states[i] == s) which = int(i);
      } catch (const Error&) {
      }
      printf("%s%d", m ? "," : "", which);
    }
    printf("]}");
    for (auto& w : fly) durable.data[w.block] = w.data;
    fly.clear();
  }
  printf("]}");
}
}  // namespace

int trace_command() {
  printf("{\"parity\":[");
  parity();
  printf("],\n\"trees\":[");
  trees();
  printf("],\n\"crash\":[");
  crashes(Bug::kNone);
  printf(",\n");
  crashes(Bug::kNoFlushBeforeUber);
  printf("]}\n");
  return 0;
}

}  // namespace strata
