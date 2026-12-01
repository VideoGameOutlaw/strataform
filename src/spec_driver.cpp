#include <algorithm>
#include <initializer_list>
#include <cstdio>
#include <sstream>

#include "spec.hpp"

namespace strata {

const char* err_name(i64 code) {
  switch (-code) {
#define E(x) case x: return #x
    E(ENOENT); E(EEXIST); E(ENOTDIR); E(EISDIR); E(ENOTEMPTY); E(EINVAL); E(ELOOP); E(EPERM); E(EBADF);
    E(ENOSPC); E(EDQUOT); E(EROFS); E(EIO); E(ENAMETOOLONG); E(EFBIG); E(E2BIG); E(EBUSY); E(ENXIO);
    E(ENODATA); E(EXDEV); E(ESTALE); E(EACCES); E(ECANCELED); E(EBADMSG); E(EOVERFLOW);
#undef E
    default: return "EUNKNOWN";
  }
}
std::string err_text(i64 code) { return code < 0 ? err_name(code) : std::to_string(code); }

Bytes pattern(u64 seed, u64 len) {
  Bytes unit(61, 0);
  for (u64 i = 0; i < unit.size(); i++) unit[i] = char((seed * (i + 1) * 167 + i * i) >> 3);
  Bytes out;
  out.reserve(len + unit.size());
  while (out.size() < len) out += unit;
  out.resize(len);
  return out;
}

std::vector<std::string> split_words(const std::string& line) {
  std::istringstream in(line);
  std::vector<std::string> out;
  for (std::string w; in >> w;) out.push_back(w);
  if (out.empty()) out.push_back("");
  return out;
}

std::string Driver::run(const std::vector<std::string>& w) {
  auto num = [&](size_t i) { return std::stoull(w.at(i)); };
  Volume& v = *v_;
  const Bytes ds = "main";
  const std::string& c = w.at(0);
  // Opens, runs f(fd), closes; the first failure is the result.
  auto with = [&](const Bytes& p, int flags, auto f) -> std::string {
    i64 fd = v.open(ds, p, flags);
    if (fd < 0) return err_name(fd);
    std::string r = f(fd);
    v.close(fd);
    return r;
  };
  auto do_read = [&](i64 fd, u64 off, u64 len) -> std::string {
    Bytes buf(len, 0);
    i64 r = v.pread(fd, buf.data(), len, off);
    if (r < 0) return err_name(r);
    buf.resize(size_t(r));
    return std::to_string(r) + ":" + std::to_string(adler32(buf));
  };
  auto do_stat = [&](bool follow) -> std::string {
    Stat st;
    i64 r = v.stat(ds, w[1], st, follow);
    if (r < 0) return err_name(r);
    char buf[80];
    snprintf(buf, sizeof buf, "%o %llu %llu", st.mode, (unsigned long long)st.nlink,
             (unsigned long long)st.size);
    return buf;
  };
  if (c == "mkdir") return err_text(v.mkdir(ds, w[1]));
  if (c == "create") return with(w[1], kWrite | kCreate | kExcl, [](i64) { return "0"; });
  if (c == "symlink") return err_text(v.symlink(ds, w[1], w[2]));
  if (c == "unlink") return err_text(v.unlink(ds, w[1]));
  if (c == "rmdir") return err_text(v.rmdir(ds, w[1]));
  if (c == "link") return err_text(v.link(ds, w[1], w[2]));
  if (c == "rename") return err_text(v.rename(ds, w[1], w[2], int(num(3))));
  if (c == "write")
    return with(w[1], kWrite, [&](i64 fd) { return err_text(v.pwrite(fd, pattern(num(4), num(3)), num(2))); });
  if (c == "read") return with(w[1], kRead, [&](i64 fd) { return do_read(fd, num(2), num(3)); });
  if (c == "trunc") return err_text(v.truncate(ds, w[1], num(2)));
  if (c == "punch") return with(w[1], kWrite, [&](i64 fd) { return err_text(v.punch(fd, num(2), num(3))); });
  if (c == "reflink") {
    Stat st;
    i64 r = v.stat(ds, w[1], st);
    if (r < 0) return err_name(r);
    if ((st.mode & kTypeMask) == kDir) return "EISDIR";
    return with(w[1], kRead, [&](i64 a) {
      return with(w[2], kWrite, [&](i64 b) { return err_text(v.reflink(a, 0, b, 0, st.size)); });
    });
  }
  if (c == "stat") return do_stat(true);
  if (c == "lstat") return do_stat(false);
  if (c == "readlink") {
    Bytes t;
    i64 r = v.readlink(ds, w[1], t);
    return r < 0 ? err_name(r) : t;
  }
  if (c == "ls") {
    std::string out = "[";
    u64 after = 0;
    for (;;) {  // small pages, so paging itself is exercised
      std::vector<DirEntry> es;
      i64 r = v.readdir(ds, w[1], after, 3, es);
      if (r < 0) return err_name(r);
      if (es.empty()) break;
      for (auto& e : es) out += e.name + " ", after = e.cookie;
    }
    return out + "]";
  }
  if (c == "setx") return err_text(v.setxattr(ds, w[1], w[2], w[3]));
  if (c == "getx") {
    Bytes t;
    i64 r = v.getxattr(ds, w[1], w[2], t);
    return r < 0 ? err_name(r) : t;
  }
  if (c == "delx") return err_text(v.removexattr(ds, w[1], w[2]));
  if (c == "listx") {
    std::vector<Bytes> names;
    i64 r = v.listxattr(ds, w[1], names);
    if (r < 0) return err_name(r);
    std::string out = "[";
    for (auto& n : names) out += n + " ";
    return out + "]";
  }
  if (c == "chmod") return err_text(v.chmod(ds, w[1], u32(std::stoul(w[2], nullptr, 8))));
  if (c == "open") {
    int s = int(num(2));
    i64 fd = v.open(ds, w[1], kRead | kWrite);
    if (fd < 0) return err_name(fd);
    if (slots_.count(s)) {
      v.close(fd);
      return "EBUSY";
    }
    slots_[s] = fd;
    return "0";
  }
  if (c == "close" || c == "hwrite" || c == "hread") {
    auto it = slots_.find(int(num(1)));
    if (it == slots_.end()) return "EBADF";
    if (c == "hwrite") return err_text(v.pwrite(it->second, pattern(num(4), num(3)), num(2)));
    if (c == "hread") return do_read(it->second, num(2), num(3));
    i64 r = v.close(it->second);
    slots_.erase(it);
    return err_text(r);
  }
  if (c == "quota") return err_text(v.set_quota(ds, num(1), num(2)));
  if (c == "snap") return err_text(v.snapshot(ds, w[1]));
  if (c == "dropsnap") return err_text(v.destroy(ds + "@" + w[1]));
  if (c == "sdump") {
    if (!v.find(ds + "@" + w[1])) return "ENOENT";
    return std::to_string(adler32(v.dump(ds + "@" + w[1])));
  }
  if (c == "dump") return std::to_string(adler32(v.dump(ds)));
  if (c == "fsync") {
    i64 fd = v.open(ds, "/", kRead);
    i64 r = v.fsync(fd);
    v.close(fd);
    return err_text(r);
  }
  if (c == "sync") return err_text(v.sync());
  // Maintenance must be invisible: the specification treats these as no-ops.
  if (c == "defrag" || c == "trim") {
    i64 r = c == "trim" ? v.trim() : v.defrag();
    return r < 0 ? err_name(r) : "0";
  }
  if (c == "scrub") return v.scrub().unrecoverable ? "EIO" : "0";
  if (c == "removedev") return err_text(v.remove_device(int(num(1))));
  return "EINVAL";
}

std::string Driver::exec(const std::string& line) {
  auto w = split_words(line);
  if (w[0] == "txbegin") {
    in_tx_ = true;
    tx_.clear();
    return "";
  }
  if (in_tx_ && w[0] != "txcommit" && w[0] != "txabort") {
    tx_.push_back(line);
    return "";
  }
  if (in_tx_) {
    in_tx_ = false;
    std::string out;
    i64 r = v_->transact([&] {
      for (auto& l : tx_) out += run(split_words(l)) + ";";
      return w[0] == "txcommit";
    });
    return out + err_text(r);
  }
  return run(w);
}

Bytes Driver::state() {
  Bytes out = v_->dump("main");
  auto names = v_->list();
  std::sort(names.begin(), names.end());
  for (auto& n : names)
    if (n.rfind("main@", 0) == 0) out += n.substr(4) + "\n" + v_->dump(n);
  return out;
}

// Joins pieces in the order written. A braced list is evaluated left to right, which chained `+` is not, and the pieces
// draw random numbers: the same seed must give the same commands with every compiler.
static std::string join(std::initializer_list<std::string> pieces) {
  std::string out;
  for (auto& p : pieces) out += p;
  return out;
}

std::string random_command(Rng& rng, bool& in_tx, bool crash_safe) {
  auto leaf = [&] { return std::string(1, char('a' + rng.below(5))); };
  auto dir = [&]() -> std::string {
    static const char* dirs[] = {"", "", "/d", "/d", "/d/e", "/f", "/s"};
    return dirs[rng.below(7)];
  };
  auto path = [&] {
    u64 k = rng.below(12);
    if (k == 0) return std::string("/d");
    if (k == 1) return std::string("/d/e");
    if (k == 2) return std::string("/f");
    return join({dir(), "/", leaf()});
  };
  auto n = [&](u64 m) { return std::to_string(rng.below(m)); };
  u64 r = rng.below(in_tx ? 80 : crash_safe ? 92 : 112);
  if (in_tx && rng.below(4) == 0) {
    in_tx = false;
    return rng.below(3) ? "txcommit" : "txabort";
  }
  if (r < 10) return join({"create ", path()});
  if (r < 15) return join({"mkdir ", path()});
  if (r < 31) return join({"write ", path(), " ", n(rng.below(3) ? 3000 : 40000), " ", n(rng.below(4) ? 2500 : 20000), " ", n(1000)});
  if (r < 34) return join({"trunc ", path(), " ", n(30000)});
  if (r < 37) return join({"punch ", path(), " ", n(20000), " ", std::to_string(1 + rng.below(20000))});
  if (r < 49) return join({"rename ", path(), " ", path(), " ", (rng.below(4) ? "0" : n(3))});
  if (r < 53) return join({"link ", path(), " ", path()});
  if (r < 56) return join({"symlink ", (rng.below(2) ? join({dir(), "/", leaf()}) : leaf()), " ", (rng.below(3) ? path() : "/s")});
  if (r < 62) return join({"unlink ", path()});
  if (r < 65) return join({"rmdir ", path()});
  if (r < 69) return join({"setx ", path(), " x", n(3), " v", n(100000)});
  if (r < 71) return join({"delx ", path(), " x", n(3)});
  if (r < 73) return join({"chmod ", path(), " ", (rng.below(2) ? "600" : "755")});
  if (r < 76) return join({"reflink ", path(), " ", path()});
  if (r < 80) return join({"read ", path(), " ", n(30000), " ", n(30000)});
  if (r < 82) {
    in_tx = true;
    return "txbegin";
  }
  if (r < 88) return rng.below(8) ? "fsync" : rng.below(2) ? "defrag" : "trim";
  if (r < 90) return "sync";
  if (r < 91) return join({"snap n", n(3)});
  if (r < 92) return join({"dropsnap n", n(3)});
  if (r < 95) return join({"stat ", path()});
  if (r < 96) return join({"lstat ", path()});
  if (r < 98) return join({"ls ", dir(), "/"});
  if (r < 99) return join({"readlink ", path()});
  if (r < 100) return join({"getx ", path(), " x", n(3)});
  if (r < 101) return join({"listx ", path()});
  if (r < 103) return join({"open ", path(), " ", n(3)});
  if (r < 105) return join({"close ", n(3)});
  if (r < 107) return join({"hwrite ", n(3), " ", n(5000), " ", n(3000), " ", n(1000)});
  if (r < 109) return join({"hread ", n(3), " ", n(5000), " ", n(5000)});
  if (r < 110) return rng.below(2) ? "quota 0 0" : join({"quota ", std::to_string(20000 + rng.below(90000)), " ", std::to_string(8 + rng.below(20))});
  if (r < 111) return join({"sdump n", n(3)});
  return "dump";
}

}  // namespace strata
