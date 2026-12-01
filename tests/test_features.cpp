// Files, snapshots, clones, streams, quotas, transactions and directory iteration.
#include "harness.hpp"
#include "mapping.hpp"

using namespace strata;

TEST(posix_details) {
  TestPool p(1, 2048);
  Volume& v = *p.vol;
  // An unlinked file lives until its last descriptor closes.
  i64 fd = v.open("main", "/gone", kRead | kWrite | kCreate);
  v.pwrite(fd, "still here", 0);
  CHECK_EQ(v.unlink("main", "/gone"), 0);
  CHECK_EQ(v.open("main", "/gone", kRead), -ENOENT);
  char buf[32];
  CHECK_EQ(v.pread(fd, buf, 32, 0), 10);
  Stat st;
  v.fstat(fd, st);
  CHECK_EQ(st.nlink, 0u);
  v.sync();
  p.check();
  CHECK_EQ(v.close(fd), 0);
  v.sync();
  p.check();
  // Append, holes and SEEK_DATA / SEEK_HOLE.
  fd = v.open("main", "/sparse", kRead | kWrite | kCreate);
  CHECK_EQ(v.pwrite(fd, "end", 10 * 32768), 3);
  v.sync();
  CHECK_EQ(v.seek(fd, 0, kSeekData), 10 * 32768);
  CHECK_EQ(v.seek(fd, 0, kSeekHole), 0);
  CHECK_EQ(v.seek(fd, 10 * 32768, kSeekHole), 10 * 32768 + 3);
  CHECK_EQ(v.seek(fd, 10 * 32768 + 3, kSeekData), -ENXIO);
  CHECK_EQ(v.punch(fd, 0, 11 * 32768), 0);
  CHECK_EQ(v.seek(fd, 0, kSeekData), -ENXIO);
  v.close(fd);
  fd = v.open("main", "/log", kRead | kWrite | kCreate | kAppend);
  i64 fd2 = v.open("main", "/log", kRead | kWrite | kAppend);
  for (int i = 0; i < 5; i++) v.write(fd, "a"), v.write(fd2, "b");
  v.close(fd), v.close(fd2);
  CHECK_EQ(p.get("/log"), Bytes("ababababab"));
  // Symlink loops, exclusive creation through a dangling link, trailing slashes.
  v.symlink("main", "loop", "/loop");
  CHECK_EQ(v.open("main", "/loop", kRead), -ELOOP);
  v.symlink("main", "target", "/dangling");
  CHECK_EQ(v.open("main", "/dangling", kWrite | kCreate | kExcl), -EEXIST);
  fd = v.open("main", "/dangling", kWrite | kCreate);
  CHECK(fd >= 0);
  v.close(fd);
  CHECK_EQ(v.stat("main", "/target", st), 0);
  CHECK_EQ(v.open("main", "/log/", kRead), -ENOTDIR);
  CHECK_EQ(v.unlink("main", "/log/"), -ENOTDIR);
  CHECK_EQ(v.mkdir("main", "/newdir/"), 0);
  // Rename: exact replacement rules.
  v.mkdir("main", "/d1");
  v.mkdir("main", "/d2");
  v.mkdir("main", "/d1/sub");
  CHECK_EQ(v.rename("main", "/d1", "/d1/sub/x"), -EINVAL);
  CHECK_EQ(v.rename("main", "/d2", "/d1"), -ENOTEMPTY);
  CHECK_EQ(v.rename("main", "/log", "/d2"), -EISDIR);
  CHECK_EQ(v.rename("main", "/d2", "/log"), -ENOTDIR);
  CHECK_EQ(v.rename("main", "/d1", "/d2"), 0);
  CHECK_EQ(v.stat("main", "/d2/sub", st), 0);
  CHECK_EQ(v.rename("main", "/log", "/target", kExchange), 0);
  CHECK_EQ(p.get("/target"), Bytes("ababababab"));
  CHECK_EQ(v.rename("main", "/log", "/target", kNoReplace), -EEXIST);
  v.link("main", "/target", "/same");
  CHECK_EQ(v.rename("main", "/target", "/same"), 0);
  CHECK_EQ(v.stat("main", "/target", st), 0);
  CHECK_EQ(v.open("main", "/" + Bytes(256, 'n'), kWrite | kCreate), -ENAMETOOLONG);
  CHECK_EQ(v.open("main", "/" + Bytes(255, 'n'), kWrite | kCreate) >= 0, true);
  p.check();
}

TEST(small_files_and_tails_are_packed) {
  Layout l = small_layout();
  l.compress = false;
  TestPool p(1, 4096, l);
  p->sync();
  u64 data_before = p->pool().stats.data_writes;
  for (int i = 0; i < 300; i++) p.put("/s" + std::to_string(i), noise(u64(i), 200));
  p->sync();
  CHECK_EQ(p->pool().stats.data_writes - data_before, 0u);  // no data extents at all
  p.put("/tail", noise(1, 32768 + 500));
  p->sync();
  CHECK_EQ(p->pool().stats.data_writes - data_before, 1u);  // the 500-byte tail is in the leaf
  p.reopen();
  CHECK_EQ(p.get("/tail"), noise(1, 32768 + 500));
  CHECK_EQ(p.get("/s7"), noise(7, 200));
}

TEST(compression_and_dedup_save_space) {
  auto used = [](Layout l, auto fill) {
    TestPool p(1, 8192, l);
    p->sync();
    u64 before = p->pool().free_blocks();
    fill(p);
    p->sync();
    p->sync();
    p.check();
    return before - p->pool().free_blocks();
  };
  Layout plain = small_layout(), dedup = small_layout();
  plain.compress = false;
  dedup.dedup = true;
  Layout lz = small_layout();
  auto text = [](TestPool& p) { p.put("/t", pattern(3, 2000000)); };
  auto copies = [](TestPool& p) {
    for (int i = 0; i < 10; i++) p.put("/c" + std::to_string(i), noise(9, 200000));
  };
  u64 a = used(plain, text), b = used(lz, text), c = used(plain, copies), d = used(dedup, copies);
  note("2 MB repetitive: %llu blocks raw, %llu compressed; ten copies of 200 kB: %llu raw, %llu deduplicated",
       (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)d);
  CHECK(a >= 488 && b < a / 5);
  CHECK(c >= 490 && d < c / 5);
}

TEST(snapshots_are_immutable_and_clones_diverge) {
  Layout l = small_layout();
  l.record = 4096;
  TestPool p(1, 16384, l);
  Rng rng(1);
  std::map<Bytes, Bytes> frozen;
  bool in_tx = false;
  Driver d(*p.vol);
  for (int round = 0; round < 12; round++) {
    for (int i = 0; i < 200; i++) d.exec(random_command(rng, in_tx, true));
    if (in_tx) d.exec("txcommit"), in_tx = false;
    Bytes name = "keep" + std::to_string(round);
    CHECK_EQ(p->snapshot("main", name), 0);
    frozen["main@" + name] = p->dump("main");
    if (round % 3 == 0) {
      CHECK_EQ(p->clone("main@" + name, "clone" + std::to_string(round)), 0);
      i64 fd = p->open("clone" + std::to_string(round), "/only-here", kWrite | kCreate);
      p->pwrite(fd, noise(u64(round), 30000), 0);
      p->close(fd);
    }
    for (auto& [snap, want] : frozen) CHECK_EQ(p->dump(snap), want);
    if (round == 6) p.crash();
    if (round == 6) d = Driver(*p.vol);
  }
  CHECK_EQ(p->unlink("main@keep0", "/a"), -EROFS);
  CHECK_EQ(p->open("main@keep0", "/zzz", kWrite | kCreate), -EROFS);
  CHECK_EQ(p->dump("clone3").find("/only-here") != Bytes::npos, true);
  CHECK(p->dump("main").find("/only-here") == Bytes::npos);
  // Destroying in arbitrary order never disturbs the survivors.
  while (!frozen.empty()) {
    auto it = frozen.begin();
    std::advance(it, long(rng.below(frozen.size())));
    CHECK_EQ(p->destroy(it->first), 0);
    frozen.erase(it);
    for (auto& [snap, want] : frozen) CHECK_EQ(p->dump(snap), want);
    p.check();
  }
}

TEST(send_receive_incremental_chain) {
  Layout l = small_layout();
  l.record = 8192;
  TestPool src(1, 16384, l);
  TestPool dst(3, 8192, [&] {
    Layout x = parity(1);
    x.record = 8192;
    return x;
  }());
  Rng rng(4);
  Driver d(*src.vol);
  bool in_tx = false;
  Bytes prev, stream;
  u64 full = 0, incremental = 0;
  for (int i = 0; i < 40; i++) src.put("/bulk" + std::to_string(i), noise(u64(i), 40000));
  for (int round = 0; round < 8; round++) {
    for (int i = 0; i < 120; i++) d.exec(random_command(rng, in_tx, true));
    if (in_tx) d.exec("txcommit"), in_tx = false;
    Bytes snap = "main@r" + std::to_string(round);
    CHECK_EQ(src->snapshot("main", "r" + std::to_string(round)), 0);
    i64 n = src->send(prev, snap, stream);
    CHECK(n > 0);
    (round ? incremental : full) += u64(n);
    Bytes bad = stream;
    bad[bad.size() / 2] ^= 1;
    CHECK_EQ(dst->receive(bad, "copy"), -EBADMSG);
    CHECK_EQ(dst->receive(stream, "copy"), 0);
    CHECK_EQ(dst->dump("copy@r" + std::to_string(round)), src->dump(snap));
    CHECK_EQ(dst->dump("copy"), src->dump(snap));
    if (round) CHECK(dst->receive(stream, "copy") < 0);  // cannot be applied twice
    dst.check();
    prev = snap;
  }
  // Skipping a step is refused.
  CHECK_EQ(src->snapshot("main", "x"), 0);
  src.put("/more", "data");
  CHECK_EQ(src->snapshot("main", "y"), 0);
  CHECK(src->send("main@x", "main@y", stream) > 0);
  CHECK_EQ(dst->receive(stream, "copy"), -ENOENT);
  CHECK_EQ(src->send("main@y", "main@x", stream), -EINVAL);
  note("full stream %llu bytes, seven incrementals average %llu", (unsigned long long)full,
       (unsigned long long)(incremental / 7));
  CHECK(incremental / 7 < full / 4);
}

TEST(transactions_are_all_or_nothing) {
  TestPool p(1, 2048);
  p.put("/from", "100");
  p.put("/to", "0");
  p->sync();
  auto move = [&](bool commit) {
    return p->transact([&] {
      i64 a = p->open("main", "/from", kWrite | kTrunc), b = p->open("main", "/to", kWrite | kTrunc);
      p->pwrite(a, "60", 0);
      p->pwrite(b, "40", 0);
      p->close(a), p->close(b);
      p->rename("main", "/to", "/moved");
      return commit;
    });
  };
  Bytes before = p->dump("main");
  CHECK_EQ(move(false), -ECANCELED);
  CHECK_EQ(p->dump("main"), before);
  bool threw = false;
  try {
    p->transact([&]() -> bool {
      p->unlink("main", "/from");
      throw std::runtime_error("caller gave up");
    });
  } catch (const std::runtime_error&) {
    threw = true;
  }
  CHECK(threw);
  CHECK_EQ(p->dump("main"), before);
  CHECK_EQ(move(true), 0);
  CHECK_EQ(p.get("/from"), Bytes("60"));
  CHECK_EQ(p.get("/moved"), Bytes("40"));
  CHECK_EQ(p->transact([&] { return p->transact([] { return true; }) == -EINVAL; }), 0);
  // A descriptor opened on a file that was rolled back must not reach its successor.
  i64 stale = -1, kept = p->open("main", "/from", kRead | kWrite);
  CHECK_EQ(p->transact([&] { stale = p->open("main", "/ghost", kRead | kWrite | kCreate); return false; }), -ECANCELED);
  p.put("/successor", "mine");
  CHECK_EQ(p->pwrite(stale, "XXXX", 0), -EBADF);
  CHECK_EQ(p.get("/successor"), Bytes("mine"));
  CHECK_EQ(p->pwrite(kept, "61", 0), 2);
  // Closing the last descriptor of an unlinked file inside a transaction that is undone.
  CHECK_EQ(p->unlink("main", "/from"), 0);
  CHECK_EQ(p->transact([&] { return p->close(kept) != 0; }), -ECANCELED);
  p.check();
}

TEST(directory_iteration_is_stable_under_modification) {
  TestPool p(1, 16384);
  p->mkdir("main", "/d");
  for (int i = 0; i < 2000; i++) p.put("/d/k" + std::to_string(i), "");
  Rng rng(2);
  std::map<Bytes, int> seen;
  u64 after = 0;
  std::vector<DirEntry> es;
  int made = 0;
  while (p->readdir("main", "/d", after, 37, es) > 0) {
    for (auto& e : es) seen[e.name]++, after = e.cookie;
    for (int i = 0; i < 25 && made < 3000; i++) {
      p.put("/d/new" + std::to_string(made++), "");
      p->unlink("main", "/d/k" + std::to_string(1000 + rng.below(1000)));  // k0..k999 stay
      Bytes r = "/d/new" + std::to_string(rng.below(u64(made)));
      p->rename("main", r, r + "r");
    }
  }
  for (int i = 0; i < 1000; i++) CHECK_EQ(seen["k" + std::to_string(i)], 1);
  for (auto& [n, c] : seen) CHECK_MSG(c == 1, n);
  p.check();
}

TEST(directory_with_many_entries) {
  Layout l;
  TestPool p(1, 131072, l);
  u64 n = scale(30000);
  p->mkdir("main", "/big");
  for (u64 i = 0; i < n; i++) {
    i64 fd = p->open("main", "/big/entry-" + std::to_string(i * 2654435761u % 4294967291u), kWrite | kCreate | kExcl);
    CHECK_MSG(fd >= 0, err_text(fd));
    p->close(fd);
  }
  p.reopen();
  Stat st;
  for (u64 i = 0; i < n; i += 97)
    CHECK_EQ(p->stat("main", "/big/entry-" + std::to_string(i * 2654435761u % 4294967291u), st), 0);
  p->stat("main", "/big", st);
  CHECK_EQ(st.size, n);
  u64 seen = 0, after = 0;
  std::vector<DirEntry> es;
  while (p->readdir("main", "/big", after, 1000, es) > 0) seen += es.size(), after = es.back().cookie;
  CHECK_EQ(seen, n);
}

TEST(mapping_writes_back_dirty_pages_only) {
  TestPool p(1, 2048);
  Bytes data = noise(1, 20000);
  p.put("/m", data);
  i64 fd = p->open("main", "/m", kRead | kWrite);
  {
    Mapping m(*p.vol, fd, 4096, 20000 - 4096);
    CHECK_EQ(m.page(0, false)[5], data[4101]);
    m.page(1, true)[0] = 'Z';
    m.page(3, true)[100] = 'Q';   // inside the file
    m.page(3, true)[4095] = 'X';  // past the end: must not extend it
    CHECK_EQ(m.resident(), size_t(3));
    CHECK_EQ(p.get("/m"), data);  // private until sync
    CHECK_EQ(m.sync(), 0);
  }
  p->close(fd);
  data[8192] = 'Z';
  data[4 * 4096 + 100] = 'Q';
  CHECK_EQ(p.get("/m"), data);
}

TEST(quotas_are_exact) {
  TestPool p(1, 4096);
  CHECK_EQ(p->set_quota("main", 10000, 5), 0);
  p.put("/a", Bytes(6000, 'x'));
  i64 fd = p->open("main", "/b", kWrite | kCreate);
  CHECK_EQ(p->pwrite(fd, Bytes(4000, 'y'), 0), 4000);
  CHECK_EQ(p->pwrite(fd, "z", 4000), -EDQUOT);
  CHECK_EQ(p->pwrite(fd, "z", 3999), 1);
  CHECK_EQ(p->truncate("main", "/a", 5999), 0);
  CHECK_EQ(p->pwrite(fd, "z", 4000), 1);
  p->close(fd);
  CHECK_EQ(p->mkdir("main", "/c"), 0);
  CHECK_EQ(p->mkdir("main", "/d"), 0);
  CHECK_EQ(p->mkdir("main", "/e"), -EDQUOT);
  p.reopen();
  CHECK_EQ(p->mkdir("main", "/e"), -EDQUOT);
  CHECK_EQ(p->rmdir("main", "/d"), 0);
  CHECK_EQ(p->mkdir("main", "/e"), 0);
  p.check();
}

TEST(prefetch_and_simulated_latency) {
  auto mem = std::make_shared<MemDisk>(8192);
  OpenOptions o;
  o.seed = 1;
  o.prefetch = true;
  Layout l = small_layout();
  l.compress = false;
  Pool::format({mem}, l, 1);
  Bytes data = noise(1, 2000000);
  {
    Volume v({mem}, o);
    i64 fd = v.open("main", "/f", kWrite | kCreate);
    v.pwrite(fd, data, 0);
    v.close(fd);
  }
  auto slow = std::make_shared<LatencyDisk>(mem, 4000, 20, 1000);
  Volume v({slow}, o);
  i64 fd = v.open("main", "/f", kRead);
  Bytes got(data.size(), 0);
  for (size_t at = 0; at < data.size(); at += 16384)
    CHECK(v.read(fd, got.data() + at, std::min<size_t>(16384, data.size() - at)) > 0);
  CHECK(got == data);
  v.close(fd);
  CHECK(slow->clock_us > 0);
  note("%llu extents prefetched, %.1f ms simulated device time", (unsigned long long)v.pool().stats.prefetched.load(),
       slow->clock_us / 1000);
  CHECK(v.pool().stats.prefetched > 0);
}
