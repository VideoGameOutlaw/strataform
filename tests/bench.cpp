// Benchmarks. Single run, no warm-up tricks: numbers are what this machine did once.
//   bench [quick] [image-path]
#include <chrono>
#include <cstdio>

#include "aead.hpp"
#include "lz.hpp"
#include "rs.hpp"
#include "spec.hpp"

using namespace strata;

namespace {
double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
Bytes noise(u64 seed, size_t n) {
  Rng r(seed);
  Bytes b;
  while (b.size() < n) put_be(b, r.next(), 8);
  b.resize(n);
  return b;
}
Bytes text(size_t n) {
  Rng r(1);
  static const char* words[] = {"granite ", "shale ", "bedding ", "plane ", "core ", "of ", "the ", "and ", "sample ", "depth "};
  Bytes b;
  while (b.size() < n) b += words[r.below(10)];
  b.resize(n);
  return b;
}
void rate(const char* name, size_t bytes, double s) { printf("%-46s %9.0f MB/s\n", name, double(bytes) / 1e6 / s); }

void primitives() {
  Bytes d = noise(1, 32768), t = text(32768);
  auto run = [&](const char* name, auto f) {
    double t0 = now();
    size_t n = 0;
    while (now() - t0 < 0.3) f(), n += 32768;
    rate(name, n, now() - t0);
  };
  volatile u32 sink = 0;
  run("crc32c (slicing by 8)", [&] { sink = crc32c(d); });
  run("blake2b-256", [&] { sink = blake2b256(d)[0]; });
  run("chacha20-poly1305 seal", [&] { Bytes c = d; sink = u8(aead_seal(Bytes(32, 1), Bytes(12, 2), "", c)[0]); });
  Bytes z = lz_compress(t);
  printf("%-46s %9.2f\n", "lz ratio on word soup", double(t.size()) / double(z.size()));
  run("lz compress", [&] { sink = u32(lz_compress(t).size()); });
  run("lz decompress", [&] { sink = u32(lz_decompress(z, t.size()).size()); });
  std::vector<Bytes> cols;
  for (int i = 0; i < 4; i++) cols.push_back(d.substr(size_t(i) * 8192, 8192));
  run("parity 1 encode, 4 data columns", [&] { sink = u32(rs_encode(cols, 1).size()); });
  run("parity 3 encode, 4 data columns", [&] { sink = u32(rs_encode(cols, 3).size()); });
}

void throughput(const char* name, Layout l, int ndev, const Bytes& data, const std::string& image) {
  std::vector<DiskP> disks;
  for (int i = 0; i < ndev; i++) {
    u32 blocks = u32(data.size() / kBlock * 3 / u32(ndev) + 8192) * (l.max_data == 1 ? 2 : 1);
    if (image.empty()) disks.push_back(std::make_shared<MemDisk>(blocks));
    else disks.push_back(std::make_shared<FileDisk>(image, blocks, false));
  }
  l.kdf_iters = 100;
  Pool::format(disks, l, 1);
  OpenOptions o;
  o.passphrase = l.passphrase;
  o.arc_bytes = 1 << 20;
  Volume v(disks, o);
  double t0 = now();
  i64 fd = v.open("main", "/f", kRead | kWrite | kCreate);
  for (size_t at = 0; at < data.size(); at += 1 << 20) v.pwrite(fd, std::string_view(data).substr(at, 1 << 20), at);
  v.sync();
  double t1 = now();
  Bytes buf(1 << 20, 0);
  for (size_t at = 0; at < data.size(); at += 1 << 20)
    if (v.pread(fd, buf.data(), 1 << 20, at) < 0) printf("read failed\n");
  double t2 = now();
  v.close(fd);
  printf("%-34s write %6.0f MB/s   read %6.0f MB/s\n", name, double(data.size()) / 1e6 / (t1 - t0),
         double(data.size()) / 1e6 / (t2 - t1));
}
}  // namespace

int main(int argc, char** argv) {
  bool quick = argc > 1 && std::string(argv[1]) == "quick";
  std::string image = argc > 2 ? argv[2] : "";
  primitives();
  size_t size = quick ? 16 << 20 : 128 << 20;
  Bytes raw = noise(3, size), words = text(size);
  printf("\n%zu MB file, memory device, one thread\n", size >> 20);
  Layout plain;
  plain.compress = false;
  throughput("one device, no compression", plain, 1, raw, "");
  Layout lz;
  throughput("one device, compressible text", lz, 1, words, "");
  Layout enc = plain;
  enc.passphrase = "p";
  throughput("one device, encrypted", enc, 1, raw, "");
  Layout m = plain;
  m.parity = 1, m.max_data = 1;
  throughput("two-way mirror", m, 2, raw, "");
  Layout p = plain;
  p.parity = 2;
  throughput("double parity on six devices", p, 6, raw, "");
  Layout d = plain;
  d.dedup = true;
  throughput("deduplication on", d, 1, raw, "");
  if (!image.empty()) throughput("one device, image file", plain, 1, raw, image);

  printf("\nmetadata, memory device\n");
  {
    auto disk = std::make_shared<MemDisk>(400000);
    Pool::format({disk}, Layout{}, 1);
    OpenOptions o;
    o.arc_bytes = size_t(128) << 20;
    u64 n = quick ? 50000 : 1000000;
    {
      Volume v({disk}, o);
      v.mkdir("main", "/d");
      double t0 = now();
      for (u64 i = 0; i < n; i++) {
        i64 fd = v.open("main", "/d/file" + std::to_string(i), kWrite | kCreate | kExcl);
        if (fd < 0) return printf("create failed: %s\n", err_name(fd)), 1;
        v.close(fd);
      }
      v.sync();
      printf("%-46s %9.0f /s  (%llu entries)\n", "create in one directory", double(n) / (now() - t0), (unsigned long long)n);
    }
    double t0 = now();
    Volume v({disk}, o);
    printf("%-46s %9.1f ms\n", "mount that pool", (now() - t0) * 1e3);
    Rng r(1);
    t0 = now();
    u64 looks = quick ? 20000 : 200000;
    Stat st;
    for (u64 i = 0; i < looks; i++)
      if (v.stat("main", "/d/file" + std::to_string(r.below(n)), st) != 0) return printf("lookup failed\n"), 1;
    printf("%-46s %9.0f /s\n", "random lookup", double(looks) / (now() - t0));
    t0 = now();
    u64 seen = 0, after = 0;
    std::vector<DirEntry> es;
    while (v.readdir("main", "/d", after, 1000, es) > 0) seen += es.size(), after = es.back().cookie;
    printf("%-46s %9.0f /s  (%llu seen)\n", "ordered listing", double(seen) / (now() - t0), (unsigned long long)seen);
    t0 = now();
    v.snapshot("main", "s");
    printf("%-46s %9.2f ms\n", "snapshot", (now() - t0) * 1e3);
    t0 = now();
    v.unlink("main", "/d/file7");
    v.snapshot("main", "t");
    Bytes s;
    v.send("main@s", "main@t", s);
    printf("%-46s %9.2f ms (%zu bytes)\n", "one unlink, snapshot, incremental send", (now() - t0) * 1e3, s.size());
  }

  printf("\n4 KiB write + fsync on a simulated disk (8 ms seek, 25 us per block, 2 ms flush)\n");
  for (bool log : {true, false}) {
    auto mem = std::make_shared<MemDisk>(65536);
    Layout l;
    l.log_blocks = 1024;
    Pool::format({mem}, l, 1);
    auto slow = std::make_shared<LatencyDisk>(mem, 8000, 25, 2000);
    Volume v({slow}, OpenOptions{});
    i64 fd = v.open("main", "/f", kWrite | kCreate);
    v.sync();
    double c0 = slow->clock_us;
    for (int i = 0; i < 200; i++) {
      v.pwrite(fd, noise(u64(i), 4096), u64(i) * 4096);
      log ? v.fsync(fd) : v.sync();
    }
    printf("%-46s %9.1f ms each\n", log ? "through the intent log" : "full commit every time", (slow->clock_us - c0) / 200e3);
    v.close(fd);
  }
  return 0;
}
