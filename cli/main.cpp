// The command-line tool. Run without arguments for usage.
#include <exception>
#include <iterator>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>

#include "cli.hpp"
#include "crash.hpp"
#include "salvage.hpp"

using namespace strata;

namespace {

const char* kUsage = R"(strataform: a copy-on-write file system inside ordinary image files

usage: strataform COMMAND [options] IMAGE[,IMAGE...] [arguments]

  mkfs IMAGES --size 64M [--mirror | --parity N] [--record 32768] [--no-compress]
       [--dedup] [--log BLOCKS] [--passphrase P] [--force]   create a pool
  ls IMAGES [DATASET:]PATH                            list a directory
  stat IMAGES [[DATASET:]PATH]                        pool status, or one file
  cp-in IMAGES HOSTPATH [DATASET:]PATH                copy a file or directory in
  cp-out IMAGES [DATASET:]PATH HOSTPATH               copy a file or directory out
  mkdir | rm | rmdir IMAGES PATH      mv | ln | ln-s IMAGES A B
  cat IMAGES [DATASET:]PATH           dump IMAGES [DATASET]
  datasets IMAGES                     snapshot IMAGES DATASET@NAME
  clone IMAGES DATASET@NAME NEW       destroy IMAGES NAME
  send IMAGES DATASET@NAME [--from DATASET@OLDER] > stream
  receive IMAGES NAME < stream        quota IMAGES DATASET BYTES INODES
  scrub IMAGES                        fsck IMAGES [--quick]
  resilver IMAGES (uses spares)       add IMAGES NEWIMAGE [--spare] [--size S]
  replace IMAGES SLOT SPARE           remove IMAGES SLOT
  grow IMAGES SLOT NEWSIZE            defrag IMAGES        trim IMAGES
  salvage IMAGES HOSTDIR [--raw]      corrupt IMAGE BLOCK [COUNT]
  shell IMAGES                        interactive commands (see 'help' inside)
  crash-test [--seeds N] [--commands N] [--devices N] [--mirror | --parity N]
             [--bug NAME] [--seed S]  simulate power failures on memory images
  oracle [--record N]                 run specification commands from stdin
  trace                               recorded runs as JSON, for the web tests

Add --passphrase P to any command on an encrypted pool. Datasets default to "main".
)";

struct Args {
  std::vector<std::string> pos;
  std::map<std::string, std::string> opt;
  bool has(const std::string& k) const { return opt.count(k) != 0; }
  std::string get(const std::string& k, const std::string& d = "") const {
    auto it = opt.find(k);
    return it == opt.end() ? d : it->second;
  }
  const std::string& at(size_t i) const {
    if (i >= pos.size()) throw Error(EINVAL, "missing argument; run strataform without arguments for usage");
    return pos[i];
  }
};

Args parse(int argc, char** argv) {
  static const std::set<std::string> flags = {"mirror", "no-compress", "dedup", "spare", "quick", "raw", "force"};
  Args a;
  for (int i = 1; i < argc; i++) {
    std::string s = argv[i];
    if (s.rfind("--", 0) != 0) {
      a.pos.push_back(s);
      continue;
    }
    s = s.substr(2);
    if (flags.count(s)) a.opt[s] = "1";
    else if (i + 1 < argc) a.opt[s] = argv[++i];
    else throw Error(EINVAL, "option --" + s + " needs a value");
  }
  return a;
}

u64 number(const std::string& s) {
  size_t used = 0;
  u64 v = 0;
  try {
    v = std::stoull(s, &used);
  } catch (const std::exception&) {
    throw Error(EINVAL, "not a number: " + s);
  }
  std::string unit = s.substr(used);
  int shift = unit.empty() ? 0 : unit == "K" ? 10 : unit == "M" ? 20 : unit == "G" ? 30 : -1;
  if (shift < 0 || !isdigit(static_cast<unsigned char>(s[0]))) throw Error(EINVAL, "not a size: " + s);
  if (v > UINT64_MAX >> shift) throw Error(EINVAL, "number too large: " + s);
  return v << shift;
}

u32 small_number(const std::string& s) {
  u64 v = number(s);
  if (v > INT32_MAX) throw Error(EINVAL, "number too large: " + s);
  return u32(v);
}

u32 size_blocks(const std::string& s) {
  u64 b = number(s) / kBlock;
  if (b == 0 || b > UINT32_MAX) throw Error(EINVAL, "image size out of range");
  return u32(b);
}

std::vector<std::string> split_images(const std::string& s) {
  std::vector<std::string> out;
  std::stringstream in(s);
  for (std::string p; std::getline(in, p, ',');) out.push_back(p);
  if (out.empty()) throw Error(EINVAL, "no image given");
  return out;
}

std::vector<DiskP> open_images(const std::string& s, bool readonly, bool skip_missing = true) {
  std::vector<DiskP> out;
  std::string first;
  for (auto& p : split_images(s)) {
    try {
      out.push_back(std::make_shared<FileDisk>(p, 0, readonly));
    } catch (const Error& e) {
      if (first.empty()) first = e.what();
      if (!skip_missing || e.code == EBUSY) throw;
      fprintf(stderr, "warning: %s\n", e.what());
    }
  }
  if (out.empty()) throw Error(ENOENT, first);
  return out;
}

Layout layout_from(const Args& a, size_t devices) {
  Layout l;
  if (a.has("mirror")) l.parity = int(devices) - 1, l.max_data = 1;
  if (a.has("parity")) l.parity = int(small_number(a.get("parity")));
  l.record = small_number(a.get("record", "32768"));
  l.compress = !a.has("no-compress");
  l.dedup = a.has("dedup");
  l.log_blocks = small_number(a.get("log", "64"));
  l.passphrase = a.get("passphrase");
  return l;
}

OpenOptions open_options(const Args& a, bool readonly) {
  OpenOptions o;
  o.readonly = readonly;
  o.passphrase = a.get("passphrase");
  return o;
}

i64 must(i64 r, const std::string& what) {
  if (r < 0) throw Error(int(-r), what + ": " + err_name(r));
  return r;
}

void read_host(const std::string& path, const std::function<void(std::string_view)>& fn) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw Error(ENOENT, "cannot read " + path);
  std::vector<char> buf(1 << 20);
  while (in.read(buf.data(), long(buf.size())) || in.gcount()) fn({buf.data(), size_t(in.gcount())});
}

const char* state_name(u8 s) {
  static const char* names[] = {"?", "online", "missing", "removed", "spare", "needs resilver"};
  return s < 6 ? names[s] : "?";
}

void print_status(Volume& v) {
  Pool& p = v.pool();
  printf("pool %016llx  txg %llu  layout %s  record %u%s%s%s\n", (unsigned long long)p.guid,
         (unsigned long long)p.txg(),
         p.layout.parity == 0 ? "striped"
         : p.layout.max_data == 1 ? "mirror"
                                  : ("parity " + std::to_string(p.layout.parity)).c_str(),
         p.layout.record, p.layout.compress ? " compressed" : "", p.layout.dedup ? " dedup" : "",
         p.layout.passphrase.empty() && v.pool().opt.passphrase.empty() ? "" : " encrypted");
  for (size_t i = 0; i < p.devs.size(); i++) {
    auto& d = p.devs[i];
    printf("  slot %zu  %-14s %8u blocks  %8u free  %llu bad columns  %llu I/O errors\n", i, state_name(d.state),
           d.blocks, d.free, (unsigned long long)d.bad_columns, (unsigned long long)d.io_errors);
  }
  for (auto& n : v.list()) {
    Dataset* d = v.find(n);
    printf("  %-24s %8llu inodes %12llu bytes%s", n.c_str(), (unsigned long long)d->inodes,
           (unsigned long long)d->used_bytes, d->snapshot ? "  snapshot" : "");
    if (d->quota_bytes || d->quota_inodes)
      printf("  quota %llu bytes, %llu inodes", (unsigned long long)d->quota_bytes, (unsigned long long)d->quota_inodes);
    printf("\n");
  }
  printf("  fragments %llu\n", (unsigned long long)v.fragments());
}

int crash_command(const Args& a) {
  static const std::map<std::string, Bug> bugs = {
      {"none", Bug::kNone}, {"no-flush", Bug::kNoFlushBeforeUber}, {"no-log-flush", Bug::kNoLogFlush},
      {"skip-checksum", Bug::kSkipChecksum}, {"reuse-freed", Bug::kReuseFreed}, {"reorder-log", Bug::kReorderLog},
      {"torn-transaction", Bug::kTornTransaction}, {"in-place-uber", Bug::kInPlaceUber},
      {"skip-replay", Bug::kSkipLogReplay}};
  CrashOptions o;
  o.devices = int(small_number(a.get("devices", a.has("mirror") ? "2" : a.has("parity") ? "3" : "1")));
  if (o.devices < 1 || o.devices > 8) throw Error(EINVAL, "1 to 8 devices");
  o.layout = layout_from(a, size_t(o.devices));
  o.layout.log_blocks = 16;
  if (!a.has("record")) o.layout.record = 4096;
  auto bug = bugs.find(a.get("bug", "none"));
  if (bug == bugs.end()) {
    std::string names;
    for (auto& [n, b] : bugs) names += " " + n;
    throw Error(EINVAL, "unknown bug; one of:" + names);
  }
  o.bug = bug->second;
  u64 seeds = number(a.get("seeds", "20")), first = number(a.get("seed", "1"));
  CrashReport total;
  for (u64 s = first; s < first + seeds && total.failures.empty(); s++) {
    o.seed = s;
    auto cmds = random_workload(s, number(a.get("commands", "40")));
    auto r = crash_test(cmds, o);
    total.add(r);
    if (!r.failures.empty()) {
      printf("seed %llu: %s\nminimised workload:\n", (unsigned long long)s, r.failures[0].c_str());
      for (auto& c : minimise_crash(cmds, o)) printf("  %s\n", c.c_str());
    }
  }
  printf("%llu crash states checked (%llu torn, %llu during recovery) in %llu epochs, %llu exhaustive: %s\n",
         (unsigned long long)total.states, (unsigned long long)total.torn, (unsigned long long)total.nested,
         (unsigned long long)total.epochs, (unsigned long long)total.exhaustive,
         total.failures.empty() ? "every one recovered correctly" : "FAILED");
  return total.failures.empty() ? 0 : 1;
}

int run(const std::string& cmd, const Args& a) {
  if (cmd == "crash-test") return crash_command(a);
  if (cmd == "oracle") return oracle_command(small_number(a.get("record", "32768")));
  if (cmd == "trace") return trace_command();
  const std::string images = a.at(0);
  if (cmd == "mkfs") {
    auto paths = split_images(images);
    u32 blocks = size_blocks(a.get("size", "64M"));
    Layout layout = layout_from(a, paths.size());
    Pool::check_layout(layout, paths.size(), blocks);  // before any existing image is touched
    std::vector<DiskP> disks;
    for (auto& p : paths) {
      struct stat st {};
      if (stat(p.c_str(), &st) == 0 && !S_ISREG(st.st_mode)) throw Error(EINVAL, p + " is not a regular file");
      if (stat(p.c_str(), &st) == 0 && st.st_size > 0 && !a.has("force"))
        throw Error(EEXIST, p + " exists; add --force to overwrite it");
      disks.push_back(std::make_shared<FileDisk>(p, blocks, false));
    }
    Pool::format(disks, layout);
    Volume v(disks, open_options(a, false));
    must(v.sync(), "sync");
    printf("created %zu image%s of %u blocks\n", disks.size(), disks.size() == 1 ? "" : "s", blocks);
    return 0;
  }
  if (cmd == "corrupt") {
    auto disks = open_images(images, false);
    u64 at = number(a.at(1)), n = a.pos.size() > 2 ? number(a.at(2)) : 1;
    Rng rng(at + 1);
    for (u64 i = at; i < at + n && i < disks[0]->blocks(); i++) {
      Bytes junk;
      while (junk.size() < kBlock) put_be(junk, rng.next(), 8);
      disks[0]->write(u32(i), junk);
    }
    disks[0]->flush();
    printf("overwrote %llu block(s) with noise\n", (unsigned long long)n);
    return 0;
  }
  if (cmd == "salvage") {
    auto disks = open_images(images, true);
    std::string dir = a.at(1);
    mkdir(dir.c_str(), 0755);
    auto rep = salvage(disks, open_options(a, true), a.has("raw"), [&](const SalvagedFile& f) {
      std::string host = dir;
      std::stringstream parts(f.path);
      for (std::string c; std::getline(parts, c, '/');) {
        if (c.empty() || c == "." || c == "..") continue;
        mkdir(host.c_str(), 0755);
        host += "/" + c;
      }
      u32 type = f.mode & kTypeMask;
      if (type == kDir) mkdir(host.c_str(), 0755);
      else {
        // A symlink's target is data here and never followed.
        std::ofstream out(type == kReg ? host : host + ".symlink", std::ios::binary);
        out << f.data << (type == kReg ? "" : "\n");
        out.close();
        if (!out) throw Error(EIO, "cannot write " + host);
      }
    });
    printf("method: %s\nfiles %llu, directories %llu, damaged %llu\n", rep.method.c_str(),
           (unsigned long long)rep.files, (unsigned long long)rep.dirs, (unsigned long long)rep.damaged);
    if (rep.incomplete) printf("some metadata was unreadable: files may be missing or hold zeros\n");
    return 0;
  }

  bool readonly = cmd == "ls" || cmd == "cat" || cmd == "dump" || cmd == "datasets" || cmd == "cp-out";
  Volume v(open_images(images, readonly), open_options(a, readonly));
  auto target = [&](size_t i) {
    Target t{"main", "/"};
    if (i >= a.pos.size()) return t;
    size_t c = a.pos[i].find(':');
    if (c == std::string::npos) t.path = a.pos[i];
    else t.ds = a.pos[i].substr(0, c), t.path = a.pos[i].substr(c + 1);
    return t;
  };
  // A change counts once it is on the devices; the destructor could not report a failure.
  auto done = [&](i64 r, const std::string& what) {
    must(r, what);
    must(v.sync(), "sync");
    return 0;
  };
  auto written = [&] {
    if (!std::cout.flush()) throw Error(EIO, "cannot write to standard output");
    return 0;
  };
  if (cmd == "shell") {
    int r = shell_command(v);
    must(v.sync(), "sync");
    return r;
  }
  if (cmd == "ls") return list_command(v, target(1));
  if (cmd == "cat") return cat_command(v, target(1)), written();
  if (cmd == "dump") {
    std::cout << v.dump(a.pos.size() > 1 ? a.pos[1] : "main");
    return written();
  }
  if (cmd == "datasets") {
    for (auto& n : v.list()) printf("%s\n", n.c_str());
    return 0;
  }
  if (cmd == "stat") {
    if (a.pos.size() < 2) return print_status(v), 0;
    auto t = target(1);
    Stat st;
    must(v.stat(t.ds, t.path, st, false), t.path);
    printf("inode %llu  mode %o  links %llu  size %llu\n", (unsigned long long)st.ino, st.mode,
           (unsigned long long)st.nlink, (unsigned long long)st.size);
    return 0;
  }
  if (cmd == "cp-in") {
    copy_in(v, a.at(1), target(2), read_host);
    return done(0, "cp-in");
  }
  if (cmd == "cp-out") return copy_out(v, target(1), a.at(2)), 0;
  if (cmd == "mkdir") return done(v.mkdir("main", a.at(1)), a.at(1));
  if (cmd == "rm") return done(v.unlink("main", a.at(1)), a.at(1));
  if (cmd == "rmdir") return done(v.rmdir("main", a.at(1)), a.at(1));
  if (cmd == "mv") return done(v.rename("main", a.at(1), a.at(2)), "rename");
  if (cmd == "ln") return done(v.link("main", a.at(1), a.at(2)), "link");
  if (cmd == "ln-s") return done(v.symlink("main", a.at(1), a.at(2)), "symlink");
  if (cmd == "snapshot") {
    std::string n = a.at(1);
    size_t at = n.find('@');
    if (at == std::string::npos) throw Error(EINVAL, "snapshot names look like DATASET@NAME");
    return done(v.snapshot(n.substr(0, at), n.substr(at + 1)), "snapshot");
  }
  if (cmd == "clone") return done(v.clone(a.at(1), a.at(2)), "clone");
  if (cmd == "destroy") return done(v.destroy(a.at(1)), "destroy");
  if (cmd == "quota") return done(v.set_quota(a.at(1), number(a.at(2)), number(a.at(3))), "quota");
  if (cmd == "send") {
    Bytes out;
    must(v.send(a.get("from"), a.at(1), out), "send");
    std::cout.write(out.data(), std::streamsize(out.size()));
    return written();
  }
  if (cmd == "receive") {
    Bytes in((std::istreambuf_iterator<char>(std::cin)), {});
    return done(v.receive(in, a.at(1)), "receive");
  }
  if (cmd == "scrub") {
    auto r = v.scrub();
    printf("extents %llu, bad columns %llu, healed %llu, unrecoverable %llu\n", (unsigned long long)r.extents,
           (unsigned long long)r.bad_columns, (unsigned long long)r.healed, (unsigned long long)r.unrecoverable);
    return r.unrecoverable ? 1 : 0;
  }
  if (cmd == "fsck") {
    auto r = v.fsck(!a.has("quick"));
    for (auto& p : r.problems) printf("problem: %s\n", p.c_str());
    printf("nodes %llu, extents %llu, inodes %llu, blocks %llu, bad columns %llu: %s\n", (unsigned long long)r.nodes,
           (unsigned long long)r.extents, (unsigned long long)r.inodes, (unsigned long long)r.live_blocks,
           (unsigned long long)r.bad_columns, r.clean() ? "clean" : "PROBLEMS FOUND");
    return r.clean() ? 0 : 1;
  }
  if (cmd == "resilver") return printf("%lld extents examined\n", (long long)must(v.resilver(), "resilver")), 0;
  if (cmd == "add") {
    u32 blocks = a.has("size") ? size_blocks(a.get("size")) : v.pool().devs[0].blocks;
    struct stat st {};
    if (stat(a.at(1).c_str(), &st) == 0) throw Error(EEXIST, a.at(1) + " already exists");
    auto d = std::make_shared<FileDisk>(a.at(1), blocks, false);
    return printf("slot %lld\n", (long long)must(v.add_device(d, a.has("spare")), "add")), 0;
  }
  if (cmd == "replace")
    return printf("%lld extents examined\n", (long long)must(v.replace(int(number(a.at(1))), int(number(a.at(2)))), "replace")), 0;
  if (cmd == "remove") return must(v.remove_device(int(number(a.at(1)))), "remove"), 0;
  if (cmd == "grow") {
    u64 slot = number(a.at(1));
    if (slot >= v.pool().devs.size() || !v.pool().devs[slot].disk) throw Error(EINVAL, "no such slot");
    u32 want = size_blocks(a.at(2));
    if (want < v.pool().devs[slot].blocks) throw Error(EINVAL, "devices cannot shrink");
    if (want > v.pool().devs[slot].disk->blocks()) v.pool().devs[slot].disk->resize(want);
    return printf("%lld blocks\n", (long long)must(v.grow(int(slot)), "grow")), 0;
  }
  if (cmd == "defrag") return printf("%lld extents moved\n", (long long)must(v.defrag(), "defrag")), 0;
  if (cmd == "trim") return printf("%lld blocks trimmed\n", (long long)must(v.trim(), "trim")), 0;
  throw Error(EINVAL, "unknown command " + cmd);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    fputs(kUsage, stderr);
    return 2;
  }
  try {
    return run(argv[1], parse(argc - 1, argv + 1));
  } catch (const std::exception& e) {
    fprintf(stderr, "strataform: %s\n", e.what());
    return 1;
  }
}
