// Failures part way through a change, and pools whose free space is in pieces.
#include "harness.hpp"

using namespace strata;

namespace {
// Fills the pool with one-block files and removes every second one.
void shatter(TestPool& p, int upto = 100000) {
  i64 r = 0;
  int n = 0;
  for (; n < upto && r >= 0; n++) {
    i64 fd = p->open("main", "/f" + std::to_string(n), kWrite | kCreate);
    if (fd < 0) break;
    r = p->pwrite(fd, noise(u64(n), kBlock), 0);
    p->close(fd);
  }
  CHECK_EQ(p->sync(), 0);
  for (int i = 0; i < n; i += 2) p->unlink("main", "/f" + std::to_string(i));
  CHECK_EQ(p->sync(), 0);
}
Layout plain(u32 record, int parity = 0) {
  Layout l = small_layout();
  l.record = record;
  l.compress = false;
  l.parity = parity;
  return l;
}
}  // namespace

// A record stored as many pieces needs more pointers than one tree entry can hold.
TEST(long_records_survive_shattered_free_space) {
  for (int par : {0, 2}) {
    TestPool p(par ? 4 : 1, 2048, plain(1u << 18, par));
    Bytes older = noise(98, 300000), big = noise(99, 1u << 20), next = noise(97, 700000);
    p.put("/older", older);
    p->sync();
    p->snapshot("main", "one");
    shatter(p);
    p.put("/big", big);
    i64 fd = p->open("main", "/big", kRead);
    CHECK_EQ(p->fsync(fd), 0);
    p->close(fd);
    CHECK_EQ(p->sync(), 0);
    CHECK(!p->suspended());
    if (!par) CHECK_MSG(p->fragments() > 32, std::to_string(p->fragments()));
    p.crash();
    p.check();
    CHECK(p.get("/big") == big);
    // Snapshots, reflinks, streams in both directions, rewriting and removal see whole records.
    CHECK_EQ(p->snapshot("main", "two"), 0);
    i64 a = p->open("main", "/big", kRead), b = p->open("main", "/twin", kWrite | kCreate);
    CHECK_EQ(p->reflink(a, 0, b, 0, 1u << 20), 1 << 20);
    p->close(a), p->close(b);
    p.put("/big", next);
    CHECK_EQ(p->sync(), 0);
    CHECK_EQ(p->truncate("main", "/big", 100), 0);
    CHECK_EQ(p->snapshot("main", "three"), 0);
    p.check();
    CHECK(p.get("/twin") == big && p.get("/big", "main@two") == big);
    CHECK(p.get("/big") == next.substr(0, 100));
    TestPool q(1, 8192, plain(1u << 18));
    Bytes s1, s2, s3;
    CHECK(p->send("", "main@one", s1) > 0 && p->send("main@one", "main@two", s2) > 0);
    CHECK(p->send("main@two", "main@three", s3) > 0);
    for (auto& s : {s1, s2, s3}) CHECK_EQ(q->receive(s, "copy"), 0);
    for (Bytes n : {"one", "two", "three"}) CHECK(q->dump("copy@" + n) == p->dump("main@" + n));
    q.check();
    CHECK_EQ(p->unlink("main", "/twin"), 0);
    for (Bytes n : {"one", "two", "three"}) CHECK_EQ(p->destroy("main@" + n), 0);
    p.check();
  }
}

// The other way round: a receiver in pieces, sent records that shrink to one entry again.
TEST(receiving_into_shattered_free_space) {
  TestPool p(1, 4096, plain(1u << 18)), q(1, 2048, plain(1u << 18));
  Bytes s1, s2;
  p.put("/a", noise(1, 600000));
  p->snapshot("main", "one");
  p.put("/a", noise(2, 50000));
  p->snapshot("main", "two");
  p->send("", "main@one", s1);
  p->send("main@one", "main@two", s2);
  shatter(q);
  CHECK_EQ(q->receive(s1, "copy"), 0);
  CHECK(q->dump("copy@one") == p->dump("main@one"));
  Bytes out;
  CHECK(q->send("", "copy@one", out) > 0);
  CHECK_EQ(q->receive(s2, "copy"), 0);
  CHECK(q->dump("copy@two") == p->dump("main@two"));
  CHECK(q->send("copy@one", "copy@two", out) > 0);
  q.check();
}

// Free space is ample but no run is long enough: defragmentation must change nothing.
TEST(failed_defrag_changes_nothing) {
  TestPool p(1, 4096, plain(32768));
  p.put("/A", noise(7, 3u << 20));
  p->sync();
  p->snapshot("main", "s");
  shatter(p);
  i64 fd = p->open("main", "/A", kRead | kWrite);
  for (u64 i = 0; i < 96; i += 2) {
    p->pwrite(fd, noise(100 + i, 32768), i * 32768);
    p->sync();
  }
  Bytes before = p->dump("main"), snap = p->dump("main@s");
  CHECK_EQ(p->defrag(), -ENOSPC);
  p.check();
  char c;
  CHECK_EQ(p->pread(fd, &c, 1, 0), 1);  // descriptors survive
  p->close(fd);
  p.put("/x", noise(5, 300000));
  p->sync();
  CHECK(p.get("/x") == noise(5, 300000));
  p.crash();
  p.check();
  CHECK(p->dump("main@s") == snap);
  CHECK_EQ(p->unlink("main", "/x"), 0);
  CHECK(p->dump("main") == before);
}

// A snapshot with an unreadable node cannot be destroyed, and the attempt releases nothing.
TEST(failed_destroy_changes_nothing) {
  Layout l = plain(32768);
  l.meta_dup = false;
  TestPool p(1, 4096, l);
  for (int i = 0; i < 400; i++) p.put("/f" + std::to_string(i), noise(u64(i), 2000));
  p->snapshot("main", "s");
  for (int i = 0; i < 400; i++) p.put("/f" + std::to_string(i), noise(u64(i) + 1000, 2000));
  p->sync();
  Bp root = p->find("main@s")->tree.root();
  Bp last = root;  // the last leaf, reached after the rest
  for (CNodeP n = p->pool().load_node(root); !n->leaf; n = p->pool().load_node(last)) last = Bp::decode(n->e.back().val);
  p->abandon();
  p.disks[0]->flip(last.cols[0].blk, 100, 255);
  p.crash();
  auto refs = p->pool().ref_table();
  u64 free = p->pool().free_blocks();
  CHECK_EQ(p->destroy("main@s"), -EIO);
  CHECK(p->pool().ref_table() == refs);
  CHECK_EQ(p->pool().free_blocks(), free);
  CHECK_EQ(p->sync(), 0);
  for (int i = 0; i < 200; i++) p.put("/g" + std::to_string(i), noise(u64(i) + 5000, 9000));
  CHECK_EQ(p->sync(), 0);
  int readable = 0;
  for (int i = 0; i < 400; i++) {
    i64 fd = p->open("main@s", "/f" + std::to_string(i), kRead);
    if (fd < 0) continue;
    Bytes b(2000, 0);
    if (p->pread(fd, b.data(), 2000, 0) == 2000) {
      CHECK(b == noise(u64(i), 2000));
      readable++;
    }
    p->close(fd);
  }
  CHECK(readable > 100);
  for (int i = 0; i < 400; i++) CHECK(p.get("/f" + std::to_string(i)) == noise(u64(i) + 1000, 2000));
}

// Moving extents on a pool that has become wider must not overfill tree nodes.
TEST(rewriting_after_adding_devices_keeps_nodes_in_bounds) {
  TestPool p(1, 4096, plain(1u << 16));
  i64 a = p->open("main", "/a", kWrite | kCreate), b = p->open("main", "/b", kWrite | kCreate);
  for (u64 i = 0; i < 60; i++) {
    p->pwrite(a, noise(i, 65536), i * 65536);
    p->pwrite(b, noise(i + 500, 16384), i * 65536);
    p->sync();
  }
  p->close(a), p->close(b);
  Bytes want = p->dump("main");
  for (int i = 0; i < 4; i++) CHECK(p->add_device(std::make_shared<MemDisk>(4096), false) > 0);
  p->defrag();
  p.check();
  CHECK_EQ(p->remove_device(0), 0);
  p.check();
  CHECK(p->dump("main") == want);
}

// A file may hold exactly the bytes a tree node or a compressed block had, in the same place.
TEST(reused_blocks_with_equal_bytes_are_not_confused) {
  TestPool p(1, 512, small_layout());
  Bytes text;
  while (text.size() < 30000) text += "all work and no play " + std::to_string(text.size() % 97);
  for (int round = 0; round < 40; round++) {
    p.put("/text", text);
    p->sync();
    Bp stored;
    p->for_each_extent([&](const Bp& b) {
      if (b.kind == Bp::kData && (b.flags & Bp::kLz)) stored = b;
    });
    Bytes raw = p->pool().read_stored(stored);
    CHECK(p.get("/text") == text);
    p->unlink("main", "/text");
    p->sync();
    p->pool().devs[0].cursor[0] = stored.cols[0].blk;
    p.put("/raw", raw);
    p->sync();
    CHECK(p.get("/raw") == raw);
    p->unlink("main", "/raw");
    p->sync();
  }
}
