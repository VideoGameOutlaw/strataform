// Mirrors, parity, healing, resilver, spares, removal, growth, scrub and corruption fuzzing.
#include "harness.hpp"
#include "salvage.hpp"

#include <utility>

using namespace strata;

namespace {
void fill(TestPool& p, int n = 25) {
  p->mkdir("main", "/dir");
  for (int i = 0; i < n; i++)
    p.put((i % 2 ? "/f" : "/dir/f") + std::to_string(i), noise(u64(i), size_t(i * i * 400 % 90000 + i)));
  p->symlink("main", "dir/f2", "/link");
  p->setxattr("main", "/dir", "user.kind", "section");
  p->snapshot("main", "base");
  p.put("/f1", "changed");
  p->sync();
}
Bytes full_state(TestPool& p) { return p->dump("main") + p->dump("main@base"); }
std::vector<u32> used_blocks(TestPool& p, int dev) {
  std::vector<u32> out;
  auto& d = p->pool().devs[size_t(dev)];
  for (u32 i = kLogStart + 2 * p.layout.log_blocks; i < d.blocks; i++)
    if (d.used[i / 64] >> (i % 64) & 1) out.push_back(i);
  return out;
}
void garble(MemDisk& d, u32 block, u64 seed) { d.write(block, noise(seed, kBlock)); }
}  // namespace

TEST(heal_one_corrupt_block_anywhere) {
  struct {
    const char* name;
    Layout l;
    int n;
  } shapes[] = {{"mirror", mirror(2), 2}, {"parity 1", parity(1), 3}, {"parity 2", parity(2), 5}, {"parity 3", parity(3), 6}};
  u64 total = 0;
  for (auto& s : shapes) {
    TestPool p(s.n, 2048, s.l);
    fill(p);
    Bytes want = full_state(p);
    for (int dev = 0; dev < s.n; dev++) {
      auto blocks = used_blocks(p, dev);
      for (u32 b : blocks) garble(*p.disks[size_t(dev)], b, b + 7);  // a whole device of garbage
      p.crash();
      CHECK_EQ(full_state(p), want);
      auto r = p->scrub();
      CHECK_EQ(r.unrecoverable, 0u);
      p.check();  // and nothing is left to repair
      CHECK_EQ(p->scrub().bad_columns, 0u);
      total += blocks.size();
    }
  }
  note("%llu blocks destroyed and healed", (unsigned long long)total);
}

TEST(survives_missing_devices_up_to_parity) {
  for (int par = 1; par <= 3; par++) {
    int n = par + 3;
    Layout l = parity(par);
    TestPool p(n, 2048, l);
    fill(p);
    Bytes want = full_state(p);
    p.vol.reset();
    for (int mask = 1; mask < 1 << n; mask++) {
      int lost = __builtin_popcount(unsigned(mask));
      if (lost > par + 1) continue;
      std::vector<DiskP> left;
      for (int i = 0; i < n; i++)
        if (!(mask >> i & 1)) left.push_back(std::make_shared<MemDisk>(*p.disks[size_t(i)]));
      bool opened = true;
      try {
        Volume v(left, p.opt);
        CHECK_EQ(v.dump("main") + v.dump("main@base"), want);
        // Writing while degraded works too.
        i64 fd = v.open("main", "/new", kWrite | kCreate);
        CHECK(fd >= 0);
        CHECK_EQ(v.pwrite(fd, noise(5, 60000), 0), 60000);
        v.close(fd);
        CHECK_EQ(v.sync(), 0);
      } catch (const Error& e) {
        opened = false;
        CHECK_EQ(e.code, ENXIO);
      }
      CHECK_EQ(opened, lost <= par);
    }
  }
}

TEST(returning_device_is_resilvered) {
  TestPool p(3, 2048, parity(1));
  fill(p);
  p.vol.reset();
  {
    Volume v({p.disks[0], p.disks[2]}, p.opt);
    for (int i = 0; i < 40; i++) {
      i64 fd = v.open("main", "/late" + std::to_string(i), kWrite | kCreate);
      v.pwrite(fd, noise(u64(i), 20000), 0);
      v.close(fd);
      v.sync();
    }
  }
  p.vol = std::make_unique<Volume>(p.handles(), p.opt);
  CHECK_EQ(int(p->pool().devs[1].state), int(Dev::kResilver));
  CHECK(p->resilver() > 0);
  CHECK_EQ(int(p->pool().devs[1].state), int(Dev::kOnline));
  CHECK_EQ(p->scrub().bad_columns, 0u);
  p.vol.reset();
  // The device that stayed can now be lost instead.
  Volume v({p.disks[1], p.disks[2]}, p.opt);
  CHECK(v.dump("main").find("/late39") != Bytes::npos);
  CHECK(v.fsck(false).clean());
}

TEST(hot_spare_replaces_failed_device) {
  TestPool p(4, 2048, parity(2));
  fill(p);
  Bytes want = full_state(p);
  auto spare = std::make_shared<MemDisk>(2048);
  i64 slot = p->add_device(spare, true);
  CHECK_EQ(slot, 4);
  p->pool().detach(1);
  CHECK(p->replace(1, 4) > 0);  // extents examined by the resilver
  CHECK_EQ(p->scrub().bad_columns, 0u);
  p.disks[1] = spare;
  p.disks.resize(4);
  p.reopen();
  CHECK_EQ(full_state(p), want);
  p.check();
  // Two more devices fail while the pool is closed; spares already in the pool take over.
  for (int i = 0; i < 2; i++) {
    auto s = std::make_shared<MemDisk>(2048);
    CHECK(p->add_device(s, true) >= 0);
    p.disks.push_back(s);
  }
  p.vol.reset();
  p.disks = {p.disks[1], p.disks[2], p.disks[4], p.disks[5]};
  p.reopen();
  CHECK(p->resilver() > 0);
  CHECK_EQ(p->scrub().bad_columns, 0u);
  CHECK_EQ(full_state(p), want);
  p.check();
}

TEST(device_removal_preserves_everything) {
  for (bool dedup : {false, true}) {
    Layout l = small_layout();
    l.dedup = dedup;
    TestPool p(3, 4096, l);
    fill(p);
    CHECK_EQ(p->clone("main@base", "branch"), 0);
    Bytes want = full_state(p) + p->dump("branch");
    for (int slot : {0, 2}) {
      CHECK_EQ(p->remove_device(slot), 0);
      p.check();
      CHECK_EQ(full_state(p) + p->dump("branch"), want);
    }
    CHECK_EQ(p->remove_device(1), -EINVAL);  // the last one
    p.disks = {p.disks[1]};
    p.reopen();
    CHECK_EQ(full_state(p) + p->dump("branch"), want);
    p.put("/after", noise(3, 100000));
    p.check();
  }
}

TEST(online_growth) {
  TestPool p(1, 600, small_layout());
  i64 fd = p->open("main", "/big", kWrite | kCreate);
  i64 r = p->pwrite(fd, noise(1, 3000000), 0);
  CHECK(r < 3000000);  // does not fit
  p.disks[0]->resize(4096);
  CHECK_EQ(p->grow(0), 4096);
  CHECK_EQ(p->pwrite(fd, noise(1, 3000000), 0), 3000000);
  p->close(fd);
  auto second = std::make_shared<MemDisk>(2048);
  CHECK_EQ(p->add_device(second, false), 1);
  p.disks.push_back(second);
  p.put("/wide", noise(2, 400000));
  p.reopen();
  CHECK_EQ(p.get("/big"), noise(1, 3000000));
  CHECK_EQ(p.get("/wide"), noise(2, 400000));
  p.check();
}

TEST(stripe_width_follows_extent_size) {
  Layout l = parity(1);
  l.compress = false;
  TestPool p(5, 2048, l);
  p.put("/one", noise(1, 4000));
  p.put("/two", noise(2, 8192));
  p.put("/full", noise(3, 32768));
  p->sync();
  std::map<int, int> widths;
  p->for_each_extent([&](const Bp& b) {
    if (b.kind == Bp::kData) widths[b.k]++;
  });
  CHECK_EQ(widths[1], 1);
  CHECK_EQ(widths[2], 1);
  CHECK_EQ(widths[4], 1);
}

// Corrupt any block of an image: the pool must refuse or return correct data, never crash,
// loop or return wrong data.
TEST(fuzz_corrupt_any_block) {
  struct {
    const char* name;
    Layout l;
    int n;
    bool redundant;
  } shapes[] = {{"single", small_layout(), 1, false}, {"mirror", mirror(2), 2, true}, {"parity 2", parity(2), 4, true}};
  for (auto& s : shapes) {
    TestPool p(s.n, 512, s.l);
    fill(p, 12);
    Bytes main_want = p->dump("main"), snap_want = p->dump("main@base");
    p.vol.reset();
    Rng rng(11);
    u64 same = 0, refused = 0;
    u64 rounds = scale(s.n == 1 ? 1400 : 700);
    for (u64 i = 0; i < rounds; i++) {
      std::vector<std::shared_ptr<MemDisk>> img;
      for (auto& d : p.disks) img.push_back(std::make_shared<MemDisk>(*d));
      size_t dev = rng.below(img.size());
      // First every block in turn, then random multi-block damage.
      u32 block = i < 512 ? u32(i) : u32(rng.below(512));
      int hits = i < 512 ? 1 : 1 + int(rng.below(6));
      for (int h = 0; h < hits; h++) {
        u32 b = h ? u32(rng.below(512)) : block;
        u64 kind = rng.below(4);
        if (kind == 0) garble(*img[dev], b, rng.next());
        else if (kind == 1) img[dev]->flip(b, u32(rng.below(kBlock)), u8(1 << rng.below(8)));
        else if (kind == 2) img[dev]->write(b, Bytes(kBlock, 0));
        else {  // copy another block here: valid checksums in the wrong place
          Bytes other(kBlock, 0);
          img[dev]->read(u32(rng.below(512)), 1, other.data());
          img[dev]->write(b, other);
        }
      }
      try {
        Volume v({img.begin(), img.end()}, p.opt);
        auto rep = v.fsck(true);
        Bytes got = v.dump("main"), snap = v.dump("main@base");
        CHECK_MSG(got == main_want && snap == snap_want, "wrong data returned after corrupting block " + std::to_string(block));
        same++;
        if (s.redundant) {
          auto r = v.scrub();
          CHECK_EQ(r.unrecoverable, 0u);
        }
        v.abandon();
      } catch (const Error& e) {
        refused++;
        CHECK_MSG(!s.redundant, std::string(s.name) + " block " + std::to_string(block) + ": " + e.what());
      }
    }
    note("%s: %llu images, %llu read back identical, %llu refused", s.name, (unsigned long long)rounds,
         (unsigned long long)same, (unsigned long long)refused);
    if (!s.redundant) CHECK(refused > 0);
  }
}

TEST(fuzz_hostile_streams_and_labels) {
  TestPool p(1, 1024);
  fill(p, 6);
  Bytes s;
  CHECK(p->send("", "main@base", s) > 0);
  Rng rng(3);
  Bytes before = full_state(p);
  for (u64 i = 0; i < scale(400); i++) {
    Bytes m = s;
    if (i % 2) m.resize(rng.below(m.size()));
    else m[rng.below(m.size())] ^= char(1 + rng.below(255));
    if (i % 4 == 0) {  // a forged trailer: the structure itself must be validated
      m.resize(m.size() - 32);
      m += blake2b(m, 32);
    }
    i64 r = p->receive(m, "evil" + std::to_string(i));
    if (r == 0) CHECK_EQ(p->destroy("evil" + std::to_string(i) + "@base") | p->destroy("evil" + std::to_string(i)), 0);
  }
  CHECK_EQ(full_state(p), before);
  // Random bytes instead of a pool.
  for (u64 i = 0; i < 50; i++) {
    auto d = std::make_shared<MemDisk>(300);
    for (u32 b = 0; b < 40; b++) garble(*d, b, i * 100 + b);
    bool threw = false;
    try {
      Volume v({d}, p.opt);
    } catch (const Error&) {
      threw = true;
    }
    CHECK(threw);
  }
}

TEST(salvage_recovers_files) {
  TestPool p(1, 2048, small_layout());
  fill(p);
  std::map<Bytes, Bytes> want;
  for (int i = 0; i < 25; i++) {
    Bytes path = (i % 2 ? "/f" : "/dir/f") + std::to_string(i);
    want[path] = p.get(path);
  }
  p.vol.reset();
  auto run = [&](bool raw) {
    std::map<Bytes, Bytes> got;
    auto rep = salvage(p.handles(), p.opt, raw, [&](const SalvagedFile& f) {
      if ((f.mode & kTypeMask) == kReg && !f.damaged) got[f.path] = f.data;
    });
    u64 ok = 0;
    for (auto& [path, data] : want) ok += got.count(path) && got[path] == data;
    return std::make_pair(rep.method, ok);
  };
  auto a = run(false);
  CHECK(a.first.rfind("uberblock", 0) == 0);
  CHECK_EQ(a.second, want.size());
  // Destroy every uberblock and the label: only the leaf scan can help now.
  for (u32 i = 0; i < kLogStart; i++) garble(*p.disks[0], i, i);
  auto b = run(false);
  CHECK_EQ(b.first, Bytes("leaf scan"));
  CHECK_EQ(b.second, want.size());
  note("all %zu files recovered without any uberblock", want.size());
}

TEST(trim_tracks_freed_blocks) {
  TestPool p(1, 2048);
  p.put("/f", noise(1, 800000));
  p->sync();
  p->unlink("main", "/f");
  p->sync();
  u64 before = p.disks[0]->trims;
  i64 n = p->trim();
  CHECK(n >= 195);  // at least the 196 data blocks, minus any already reused by metadata
  CHECK_EQ(p.disks[0]->trims - before, u64(n));
  CHECK_EQ(p->trim(), 0);
  p.reopen();
  p.check();
}

TEST(defrag_restores_order_and_keeps_sharing) {
  Layout l = small_layout();
  l.record = 4096;
  l.compress = false;
  TestPool p(1, 8192, l);
  p.put("/f", noise(1, 1000000));
  p->snapshot("main", "s");
  i64 a = p->open("main", "/f", kRead), b = p->open("main", "/copy", kWrite | kCreate);
  CHECK_EQ(p->reflink(a, 0, b, 0, 1000000), 1000000);
  p->close(a), p->close(b);
  Rng rng(1);
  a = p->open("main", "/f", kWrite);
  for (int i = 0; i < 120; i++) {
    p->pwrite(a, noise(rng.next(), 4096), rng.below(240) * 4096);
    if (i % 10 == 0) p->sync();
  }
  p->close(a);
  p->sync();
  u64 before = p->fragments(), used = p->pool().free_blocks();
  Bytes want = p->dump("main") + p->dump("main@s");
  CHECK(before > 100);
  CHECK(p->defrag() > 0);
  p->sync();
  u64 after = p->fragments();
  CHECK(after < before);
  CHECK_EQ(p->dump("main") + p->dump("main@s"), want);
  // Sharing survived: free space is unchanged but for a little metadata.
  u64 now = p->pool().free_blocks();
  CHECK_MSG(now + 24 >= used, std::to_string(used) + " -> " + std::to_string(now));
  p.check();
  note("with a diverged reflink: fragments %llu -> %llu", (unsigned long long)before, (unsigned long long)after);
  p->sync();
  // Without the diverged copy every record can be placed in order.
  p->unlink("main", "/copy");
  p->destroy("main@s");
  before = p->fragments();
  p->defrag();
  after = p->fragments();
  note("alone: fragments %llu -> %llu", (unsigned long long)before, (unsigned long long)after);
  CHECK(after <= 3);
  p.check();
}

TEST(encryption_leaves_no_plaintext) {
  Layout l = small_layout();
  l.passphrase = "quarry";
  TestPool p(1, 1024, l);
  Bytes secret = "a most recognisable secret sentence that must not appear";
  p.put("/recognisable-file-name", secret + noise(1, 30000) + secret);
  i64 fd = p->open("main", "/recognisable-file-name", kRead | kWrite);
  p->pwrite(fd, secret, 100);
  p->fsync(fd);  // goes through the intent log
  p->close(fd);
  p->setxattr("main", "/recognisable-file-name", "user.recognisable", secret);
  p->sync();
  Bytes image;
  for (auto& b : p.disks[0]->data)
    if (b) image += *b;
  CHECK(image.find("recognisable") == Bytes::npos);
  p.reopen();
  CHECK_EQ(p.get("/recognisable-file-name").substr(100, secret.size()), secret);
  p.vol.reset();
  for (const char* pass : {"", "wrong"}) {
    OpenOptions o = p.opt;
    o.passphrase = pass;
    int code = 0;
    try {
      Volume v(p.handles(), o);
    } catch (const Error& e) {
      code = e.code;
    }
    CHECK_EQ(code, EACCES);
  }
}
