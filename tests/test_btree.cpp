// The copy-on-write B+tree against std::map, plus exact space accounting under snapshots.
#include "harness.hpp"

using namespace strata;

namespace {
// Verifies order, separator bounds, uniform depth and occupancy; returns the height.
int check_node(const Tree& t, const CNodeP& n, const Bytes* lo, const Bytes* hi, bool root, size_t cap, u64& count) {
  CHECK(root || !n->e.empty());
  CHECK(n->bytes <= cap);
  size_t sum = 0;
  for (auto& e : n->e) sum += Node::cost(e, n->leaf);
  CHECK_EQ(sum, n->bytes);
  int height = -1;
  for (size_t i = 0; i < n->e.size(); i++) {
    auto& e = n->e[i];
    if (i) CHECK(n->e[i - 1].key < e.key);
    if (n->leaf || i) {
      if (lo) CHECK(!(e.key < *lo));
      if (hi) CHECK(e.key < *hi);
    }
    if (n->leaf) continue;
    int h = check_node(t, t.child(e), i ? &e.key : lo, i + 1 < n->e.size() ? &n->e[i + 1].key : hi, false, cap, count);
    if (height >= 0) CHECK_EQ(h, height);
    height = h;
  }
  if (n->leaf) count += n->e.size();
  return n->leaf ? 0 : height + 1;
}
}  // namespace

TEST(btree_against_std_map) {
  u64 ops = 0;
  int tallest = 0;
  for (u64 seed = 1; seed <= scale(12); seed++) {
    TestPool p(1, 16384);
    Pool& pool = p.vol->pool();
    Tree t(&pool, Tree::kMos);
    std::map<Bytes, Bytes> m;
    Rng rng(seed);
    u64 space = 50 + rng.below(4000);
    auto key = [&] {
      Bytes k = "key" + std::to_string(rng.below(space));
      return seed % 2 ? k : k + Bytes(k.size() * 7 % 60, 'x');
    };
    for (int i = 0; i < 6000; i++, ops++) {
      u64 r = rng.below(100);
      bool shrink = i > 4000;
      if (r < (shrink ? 15u : 55u)) {
        Bytes k = key(), v = Bytes(rng.below(seed % 3 ? 40 : 900), char('a' + rng.below(26)));
        t.put(k, v);
        m[k] = v;
      } else if (r < 85) {
        Bytes k = key();
        CHECK_EQ(int(t.del(k)), int(m.erase(k)));
      } else if (r < 97) {
        Bytes k = key();
        auto v = t.get(k);
        auto it = m.find(k);
        CHECK_EQ(v.has_value(), it != m.end());
        if (v) CHECK_EQ(*v, it->second);
      } else if (r < 99) {
        Bytes from = key();
        auto it = m.lower_bound(from);
        int n = 0;
        t.scan(from, [&](const Bytes& k, const Bytes& v) {
          CHECK(it != m.end());
          CHECK_EQ(k, it->first);
          CHECK_EQ(v, it->second);
          ++it;
          return ++n < 20;
        });
        if (n < 20) CHECK(it == m.end());
      } else {
        t.flush(pool.open_txg());
      }
      if (i % 500 == 0 && t.top()) {
        u64 count = 0;
        tallest = std::max(tallest, check_node(t, t.top(), nullptr, nullptr, true, pool.node_cap, count));
        CHECK_EQ(count, m.size());
      }
    }
    auto it = m.begin();
    t.scan({}, [&](const Bytes& k, const Bytes& v) {
      CHECK(it != m.end() && it->first == k && it->second == v);
      ++it;
      return true;
    });
    CHECK(it == m.end());
    p.vol->abandon();
  }
  note("%llu operations, trees up to height %d", (unsigned long long)ops, tallest);
}

TEST(btree_unwritten_nodes_never_reuse_committed_blocks) {
  // A committed image stays readable byte for byte while a later group is being built.
  TestPool p(1, 4096);
  for (int i = 0; i < 200; i++) p.put("/f" + std::to_string(i), noise(u64(i), 3000));
  p->sync();
  Bytes before = p->dump("main");
  auto frozen = std::make_shared<MemDisk>(*p.disks[0]);
  for (int i = 0; i < 200; i++) p.put("/f" + std::to_string(i), noise(u64(i + 1000), 5000));
  // Simulate a crash that kept every write except the final uberblock.
  OpenOptions ro = p.opt;
  ro.readonly = true;
  Volume v({frozen}, ro);
  CHECK_EQ(v.dump("main"), before);
}

// Creating and destroying everything must return the pool to exactly its starting size.
TEST(space_accounting_returns_to_zero) {
  for (bool dedup : {false, true}) {
    Layout l = small_layout();
    l.dedup = dedup;
    TestPool p(2, 8192, l);
    p->sync();
    p->sync();
    auto live = [&] {
      u64 n = 0;
      for (auto& d : p->pool().devs)
        for (u64 w : d.live) n += u64(__builtin_popcountll(w));
      return n;
    };
    u64 start = live();
    Rng rng(5);
    for (int round = 0; round < 6; round++) {
      for (int i = 0; i < 30; i++) p.put("/f" + std::to_string(i), noise(rng.below(8), rng.below(120000)));
      CHECK_EQ(p->snapshot("main", "s" + std::to_string(round)), 0);
      if (round % 2) CHECK_EQ(p->clone("main@s" + std::to_string(round), "c" + std::to_string(round)), 0);
      for (int i = 0; i < 30; i += 2) p->unlink("main", "/f" + std::to_string(i));
      p.check();
    }
    for (auto& name : p->list())
      if (name[0] == 'c') CHECK_EQ(p->destroy(name), 0);
    for (int round = 5; round >= 0; round--) {
      CHECK_EQ(p->destroy("main@s" + std::to_string(round)), 0);
      p.check();
    }
    for (int i = 0; i < 30; i++) p->unlink("main", "/f" + std::to_string(i));
    p->sync();
    CHECK_EQ(live(), start);
    p.check();
  }
}

TEST(full_pool_fails_cleanly_and_recovers) {
  Layout l = small_layout();
  TestPool p(1, 1024, l);
  int n = 0;
  i64 r = 0;
  for (; n < 1000; n++) {
    i64 fd = p->open("main", "/f" + std::to_string(n), kWrite | kCreate);
    if (fd < 0) {
      r = fd;
      break;
    }
    r = p->pwrite(fd, noise(u64(n), 50000), 0);
    p->close(fd);
    if (r < 50000) break;
  }
  CHECK_EQ(r, -ENOSPC);
  CHECK(n > 20);
  CHECK(!p->suspended());
  p.check();
  for (int i = 0; i < n; i++) CHECK_EQ(p.get("/f" + std::to_string(i)), noise(u64(i), 50000));
  for (int i = 0; i <= n; i++) CHECK_EQ(p->unlink("main", "/f" + std::to_string(i)), 0);
  p->sync();
  p.put("/again", noise(1, 500000));
  p.reopen();
  CHECK_EQ(p.get("/again"), noise(1, 500000));
  p.check();
}

TEST(fragmented_pool_stores_records_in_pieces) {
  Layout l = small_layout();
  l.compress = false;
  l.record = 4096;
  TestPool p(1, 1200, l);
  for (int i = 0; i < 400; i++) p.put("/s" + std::to_string(i), noise(u64(i), 4096));
  p->sync();
  for (int i = 0; i < 400; i += 2) p->unlink("main", "/s" + std::to_string(i));
  p->sync();
  p.check();
  p.put("/big", noise(77, 300000));
  p.reopen();
  CHECK_EQ(p.get("/big"), noise(77, 300000));
  p.check();
}
