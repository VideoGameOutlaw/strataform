// Copying to and from the host, listing, the shell and the specification oracle.
#include <cstdio>
#include <dirent.h>
#include <exception>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <fstream>
#include <iostream>

#include "cli.hpp"

namespace strata {

namespace {
i64 must(i64 r, const std::string& what) {
  if (r < 0) throw Error(int(-r), what + ": " + err_name(r));
  return r;
}
}  // namespace

int list_command(Volume& v, const Target& t) {
  Stat st;
  must(v.stat(t.ds, t.path, st), t.path);
  if ((st.mode & kTypeMask) != kDir) {
    printf("%06o %12llu %s\n", st.mode, (unsigned long long)st.size, t.path.c_str());
    return 0;
  }
  u64 after = 0;
  std::vector<DirEntry> es;
  while (must(v.readdir(t.ds, t.path, after, 256, es), t.path) > 0)
    for (auto& e : es) {
      after = e.cookie;
      Bytes p = t.path + "/" + e.name, link;
      must(v.stat(t.ds, p, st, false), p);
      if (e.type == kLnk) v.readlink(t.ds, p, link), link = " -> " + link;
      printf("%06o %3llu %12llu %s%s\n", st.mode, (unsigned long long)st.nlink, (unsigned long long)st.size,
             e.name.c_str(), link.c_str());
    }
  return 0;
}

namespace {
void stream_out(Volume& v, const Target& t, std::ostream& out) {
  i64 fd = must(v.open(t.ds, t.path, kRead), t.path);
  Bytes buf(1 << 18, 0);
  u64 at = 0;
  for (;;) {
    i64 r = v.pread(fd, buf.data(), buf.size(), at);
    if (r < 0) v.close(fd);
    if (must(r, t.path) == 0) break;
    out.write(buf.data(), r);
    at += u64(r);
  }
  v.close(fd);
}
}  // namespace

int cat_command(Volume& v, const Target& t) {
  stream_out(v, t, std::cout);
  return 0;
}

void copy_in(Volume& v, const std::string& host, const Target& t, const HostReader& read) {
  struct stat st {};
  if (lstat(host.c_str(), &st) != 0) throw Error(ENOENT, "cannot read " + host);
  if (S_ISLNK(st.st_mode)) {
    char buf[1025];
    ssize_t n = readlink(host.c_str(), buf, sizeof buf - 1);
    if (n < 0) throw Error(EIO, "cannot read link " + host);
    must(v.symlink(t.ds, Bytes(buf, size_t(n)), t.path), t.path);
    return;
  }
  if (S_ISDIR(st.st_mode)) {
    i64 r = v.mkdir(t.ds, t.path, st.st_mode & 07777);
    if (r != -EEXIST && !(r == -EINVAL && t.path == "/")) must(r, t.path);
    DIR* d = opendir(host.c_str());
    if (!d) throw Error(EACCES, "cannot list " + host);
    std::vector<std::string> names;
    while (dirent* e = readdir(d)) names.push_back(e->d_name);
    closedir(d);
    std::sort(names.begin(), names.end());
    for (auto& n : names)
      if (n != "." && n != "..") copy_in(v, host + "/" + n, {t.ds, t.path + "/" + n}, read);
    return;
  }
  if (!S_ISREG(st.st_mode)) {
    fprintf(stderr, "skipping special file %s\n", host.c_str());
    return;
  }
  i64 fd = must(v.open(t.ds, t.path, kWrite | kCreate | kTrunc, st.st_mode & 07777), t.path);
  u64 at = 0;
  read(host, [&](std::string_view chunk) {
    i64 r = must(v.pwrite(fd, chunk, at), t.path);
    if (u64(r) != chunk.size()) throw Error(ENOSPC, "no space left in pool");
    at += u64(r);
  });
  v.close(fd);
}

void copy_out(Volume& v, const Target& t, const std::string& host) {
  Stat st;
  must(v.stat(t.ds, t.path, st, false), t.path);
  u32 type = st.mode & kTypeMask;
  if (type == kLnk) {
    Bytes target;
    must(v.readlink(t.ds, t.path, target), t.path);
    if (symlink(target.c_str(), host.c_str()) != 0) throw Error(errno, "cannot create link " + host);
  } else if (type == kDir) {
    if (mkdir(host.c_str(), 0755) != 0 && errno != EEXIST) throw Error(errno, "cannot create " + host);
    u64 after = 0;
    std::vector<DirEntry> es;
    while (must(v.readdir(t.ds, t.path, after, 256, es), t.path) > 0)
      for (auto& e : es) after = e.cookie, copy_out(v, {t.ds, t.path + "/" + e.name}, host + "/" + e.name);
  } else {
    std::ofstream out(host, std::ios::binary);
    if (!out) throw Error(EACCES, "cannot write " + host);
    stream_out(v, t, out);
    out.flush();
    if (!out) throw Error(EIO, "write failed: " + host);
    chmod(host.c_str(), st.mode & 0777);
  }
}

int shell_command(Volume& v) {
  Driver d(v);
  bool tty = isatty(0);
  if (tty) printf("strataform shell; 'help' lists commands, 'quit' leaves\n");
  for (std::string line; (tty && (printf("> "), fflush(stdout))), std::getline(std::cin, line);) {
    auto w = split_words(line);
    if (w[0].empty() || w[0][0] == '#') continue;
    if (w[0] == "quit" || w[0] == "exit") break;
    if (w[0] == "help") {
      printf(
          "mkdir P | create P | rmdir P | unlink P | write P OFF LEN SEED | read P OFF LEN\n"
          "trunc P LEN | punch P OFF LEN | rename A B FLAGS | link A B | symlink T P | readlink P\n"
          "stat P | lstat P | ls P | setx P N V | getx P N | delx P N | listx P | chmod P OCTAL\n"
          "reflink A B | open P SLOT | close SLOT | hwrite SLOT OFF LEN SEED | hread SLOT OFF LEN\n"
          "quota BYTES INODES | snap N | dropsnap N | sdump N | dump | fsync | sync\n"
          "txbegin ... txcommit | txabort | show | fsck | quit\n");
      continue;
    }
    if (w[0] == "show") {
      std::cout << d.state();
    } else if (w[0] == "fsck") {
      auto r = v.fsck();
      for (auto& p : r.problems) printf("problem: %s\n", p.c_str());
      printf("%s\n", r.clean() ? "clean" : "PROBLEMS FOUND");
    } else {
      try {
        printf("%s\n", d.exec(line).c_str());
      } catch (const std::exception& e) {
        printf("error: %s\n", e.what());
      }
    }
    fflush(stdout);
  }
  return 0;
}

// One command per input line, one result per output line, on a fresh memory pool. "reset"
// starts over; "crash" makes everything durable, drops all memory state and remounts.
int oracle_command(u32 record) {
  std::ios::sync_with_stdio(false);
  std::shared_ptr<MemDisk> disk;
  std::unique_ptr<Volume> v;
  std::unique_ptr<Driver> d;
  OpenOptions o;
  auto mount = [&] {
    d.reset();
    v.reset();
    v = std::make_unique<Volume>(std::vector<DiskP>{disk}, o);
    d = std::make_unique<Driver>(*v);
  };
  auto reset = [&] {
    if (v) v->abandon();
    Layout l;
    l.record = record;
    l.log_blocks = 16;
    disk = std::make_shared<MemDisk>(8192);
    Pool::format({disk}, l, 1);
    mount();
  };
  reset();
  for (std::string line; std::getline(std::cin, line);) {
    if (line == "reset") {
      reset();
      std::cout << "0\n";
    } else if (line == "crash") {
      std::string r = d->exec("fsync");
      v->abandon();
      mount();
      std::cout << r << "\n";
    } else if (line == "fsck") {
      auto r = v->fsck(false);
      std::cout << (r.clean() ? "0" : r.problems[0]) << "\n";
    } else if (line == "flush") {
      std::cout.flush();
    } else {
      std::cout << d->exec(line) << "\n";
    }
  }
  std::cout.flush();
  return 0;
}

}  // namespace strata
