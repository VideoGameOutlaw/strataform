#include <algorithm>
#include <cstdio>

#include "spec.hpp"

namespace strata {

void Model::reset() {
  s_ = {};
  MNode root;
  root.mode = kDir | 0755;
  root.nlink = 2;
  root.parent = 1;
  s_.nodes[1] = root;
}

Model::Where Model::find(const Bytes& path, bool follow, bool parent) const {
  std::vector<Bytes> todo;  // remaining components, last first
  auto push = [&](const Bytes& p) {
    std::vector<Bytes> c;
    for (size_t i = 0; i < p.size();) {
      size_t e = std::min(p.find('/', i), p.size());
      if (e > i) c.push_back(p.substr(i, e - i));
      i = e + 1;
    }
    for (size_t i = c.size(); i--;) todo.push_back(c[i]);
  };
  push(path);
  Where w{1, 1, ""};
  u64 at = 1;
  int hops = 0;
  if (todo.empty() && parent) throw Error(EINVAL, "");
  while (!todo.empty()) {
    Bytes name = todo.back();
    todo.pop_back();
    const MNode& d = s_.nodes.at(at);
    if (!d.dir()) throw Error(ENOTDIR, "");
    if (name == "..") {
      at = d.parent;
      w = {at, at, ""};
      continue;
    }
    auto it = d.entries.find(name);
    if (it == d.entries.end()) {
      if (todo.empty() && (follow || parent)) return {at, 0, name};
      throw Error(ENOENT, "");
    }
    u64 ino = it->second.first;
    const MNode& n = s_.nodes.at(ino);
    if (n.lnk() && (!todo.empty() || (follow && !parent))) {
      if (++hops > 40) throw Error(ELOOP, "");
      if (n.data[0] == '/') at = 1;
      w = {at, at, ""};
      push(n.data);
      continue;
    }
    w = {at, ino, name};
    at = ino;
  }
  return w;
}

u64 Model::used() const {
  u64 n = 0;
  for (auto& [i, x] : s_.nodes)
    if (x.reg()) n += x.data.size();
  return n;
}
void Model::grow(u64 bytes, u64 inodes) {
  if ((bytes && s_.quota_bytes && used() + bytes > s_.quota_bytes) ||
      (inodes && s_.quota_inodes && s_.nodes.size() + inodes > s_.quota_inodes))
    throw Error(EDQUOT, "");
}
void Model::add(u64 dir, const Bytes& name, u64 ino) {
  MNode& d = node(dir);
  d.entries[name] = {ino, d.next_cookie};
  d.order[d.next_cookie++] = name;
}
void Model::remove(u64 dir, const Bytes& name) {
  MNode& d = node(dir);
  d.order.erase(d.entries.at(name).second);
  d.entries.erase(name);
}
u64 Model::make(const Where& w, u32 mode, const Bytes& target) {
  if (w.ino) throw Error(EEXIST, "");
  grow(0, 1);
  u64 ino = s_.next++;
  MNode n;
  n.mode = mode;
  n.nlink = n.dir() ? 2 : 1;
  n.parent = w.dir;
  n.data = target;
  s_.nodes[ino] = n;
  add(w.dir, w.name, ino);
  if (n.dir()) node(w.dir).nlink++;
  return ino;
}
// Forgets an inode with no names once no slot holds it open.
void Model::release(u64 ino) {
  auto it = s_.nodes.find(ino);
  if (it == s_.nodes.end() || it->second.nlink) return;
  for (auto& [slot, i] : s_.slots)
    if (i == ino) return;
  s_.nodes.erase(it);
}

std::string Model::put(u64 ino, u64 off, const Bytes& data) {
  MNode& n = node(ino);
  if (data.empty()) return "0";
  if (off + data.size() > n.data.size()) {
    grow(off + data.size() - n.data.size(), 0);
    n.data.resize(off + data.size(), 0);
  }
  n.data.replace(off, data.size(), data);
  return std::to_string(data.size());
}
std::string Model::get(u64 ino, u64 off, u64 len) const {
  const MNode& n = s_.nodes.at(ino);
  if (n.dir()) throw Error(EISDIR, "");
  Bytes b = off < n.data.size() ? n.data.substr(off, len) : "";
  return std::to_string(b.size()) + ":" + std::to_string(adler32(b));
}
std::string Model::stat_text(u64 ino) const {
  const MNode& n = s_.nodes.at(ino);
  char buf[80];
  snprintf(buf, sizeof buf, "%o %llu %llu", n.mode, (unsigned long long)n.nlink,
           (unsigned long long)(n.dir() ? n.entries.size() : n.data.size()));
  return buf;
}

std::string Model::run(const std::vector<std::string>& w) {
  auto num = [&](size_t i) { return std::stoull(w.at(i)); };
  const std::string& c = w.at(0);
  // Durability and dataset commands are refused inside a transaction.
  if (running_tx_ && (c == "fsync" || c == "sync" || c == "snap" || c == "dropsnap" || c == "defrag" || c == "trim"))
    throw Error(EINVAL, "");
  auto existing = [&](const Bytes& p, bool follow = true) {
    Where x = find(p, follow, false);
    if (!x.ino) throw Error(ENOENT, "");
    return x.ino;
  };
  auto writable = [&](const Bytes& p) {
    u64 ino = existing(p);
    if (node(ino).dir()) throw Error(EISDIR, "");
    return ino;
  };
  if (c == "mkdir") return make(find(w[1], false, true), kDir | 0755, ""), "0";
  if (c == "create") return make(find(w[1], false, true), kReg | 0644, ""), "0";
  if (c == "symlink") return make(find(w[2], false, true), kLnk | 0777, w[1]), "0";
  if (c == "unlink" || c == "rmdir") {
    Where x = find(w[1], false, true);
    if (!x.ino) throw Error(ENOENT, "");
    MNode& n = node(x.ino);
    if (c == "rmdir" && !n.dir()) throw Error(ENOTDIR, "");
    if (c == "unlink" && n.dir()) throw Error(EISDIR, "");
    if (n.dir() && !n.entries.empty()) throw Error(ENOTEMPTY, "");
    remove(x.dir, x.name);
    if (n.dir()) node(x.dir).nlink--;
    n.nlink = n.dir() ? 0 : n.nlink - 1;
    release(x.ino);
    return "0";
  }
  if (c == "link") {
    u64 ino = existing(w[1], false);
    Where t = find(w[2], false, true);
    if (t.ino) throw Error(EEXIST, "");
    if (node(ino).dir()) throw Error(EPERM, "");
    node(ino).nlink++;
    add(t.dir, t.name, ino);
    return "0";
  }
  if (c == "rename") {
    Where a = find(w[1], false, true), b = find(w[2], false, true);
    u64 flags = num(3);
    if (!a.ino) throw Error(ENOENT, "");
    if (flags == kNoReplace && b.ino) throw Error(EEXIST, "");
    if (flags == kExchange && !b.ino) throw Error(ENOENT, "");
    auto below = [&](u64 d, u64 anc) {
      for (u64 at = d;; at = node(at).parent) {
        if (at == anc) return true;
        if (at == 1) return false;
      }
    };
    if (node(a.ino).dir() && below(b.dir, a.ino)) throw Error(EINVAL, "");
    if (flags == kExchange && node(b.ino).dir() && below(a.dir, b.ino)) throw Error(EINVAL, "");
    if (a.ino == b.ino) return "0";
    bool ad = node(a.ino).dir(), bd = b.ino && node(b.ino).dir();
    if (b.ino && flags != kExchange) {
      if (ad && !bd) throw Error(ENOTDIR, "");
      if (!ad && bd) throw Error(EISDIR, "");
      if (bd && !node(b.ino).entries.empty()) throw Error(ENOTEMPTY, "");
    }
    remove(a.dir, a.name);
    if (b.ino) remove(b.dir, b.name);
    add(b.dir, b.name, a.ino);
    if (ad) node(a.dir).nlink--, node(b.dir).nlink++, node(a.ino).parent = b.dir;
    if (b.ino && bd) node(b.dir).nlink--;
    if (flags == kExchange) {
      add(a.dir, a.name, b.ino);
      if (bd) node(a.dir).nlink++, node(b.ino).parent = a.dir;
    } else if (b.ino) {
      MNode& n = node(b.ino);
      n.nlink = bd ? 0 : n.nlink - 1;
      release(b.ino);
    }
    return "0";
  }
  if (c == "write") return put(writable(w[1]), num(2), pattern(num(4), num(3)));
  if (c == "read") return get(existing(w[1]), num(2), num(3));
  if (c == "trunc") {
    u64 ino = writable(w[1]), len = num(2);
    if (len > node(ino).data.size()) grow(len - node(ino).data.size(), 0);
    node(ino).data.resize(len, 0);
    return "0";
  }
  if (c == "punch") {
    Bytes& d = node(writable(w[1])).data;
    for (u64 i = num(2); i < std::min<u64>(d.size(), num(2) + num(3)); i++) d[i] = 0;
    return "0";
  }
  if (c == "reflink") {
    u64 a = existing(w[1]);
    if (node(a).dir()) throw Error(EISDIR, "");
    u64 b = writable(w[2]), n = node(a).data.size();
    if (n == 0) return "0";
    if (n % record_ && n < node(b).data.size()) throw Error(EINVAL, "");
    if (a == b) throw Error(EINVAL, "");
    if (n > node(b).data.size()) grow(n - node(b).data.size(), 0), node(b).data.resize(n, 0);
    node(b).data.replace(0, n, Bytes(node(a).data));
    return std::to_string(n);
  }
  if (c == "stat") return stat_text(existing(w[1]));
  if (c == "lstat") return stat_text(existing(w[1], false));
  if (c == "readlink") {
    u64 ino = existing(w[1], false);
    if (!node(ino).lnk()) throw Error(EINVAL, "");
    return node(ino).data;
  }
  if (c == "ls") {
    u64 ino = existing(w[1]);
    if (!node(ino).dir()) throw Error(ENOTDIR, "");
    std::string out = "[";
    for (auto& [cookie, name] : node(ino).order) out += name + " ";
    return out + "]";
  }
  if (c == "setx") return node(existing(w[1])).xattrs[w[2]] = w[3], "0";
  if (c == "getx") {
    auto& x = node(existing(w[1])).xattrs;
    if (!x.count(w[2])) throw Error(ENODATA, "");
    return x[w[2]];
  }
  if (c == "delx") {
    if (!node(existing(w[1])).xattrs.erase(w[2])) throw Error(ENODATA, "");
    return "0";
  }
  if (c == "listx") {
    std::string out = "[";
    for (auto& [k, v] : node(existing(w[1])).xattrs) out += k + " ";
    return out + "]";
  }
  if (c == "chmod") {
    MNode& n = node(existing(w[1]));
    n.mode = (n.mode & kTypeMask) | u32(std::stoul(w[2], nullptr, 8));
    return "0";
  }
  if (c == "open") {
    u64 ino = writable(w[1]);
    int s = int(num(2));
    if (s_.slots.count(s)) throw Error(EBUSY, "");
    s_.slots[s] = ino;
    return "0";
  }
  if (c == "close" || c == "hwrite" || c == "hread") {
    auto it = s_.slots.find(int(num(1)));
    if (it == s_.slots.end()) throw Error(EBADF, "");
    u64 ino = it->second;
    if (c == "hwrite") return put(ino, num(2), pattern(num(4), num(3)));
    if (c == "hread") return get(ino, num(2), num(3));
    s_.slots.erase(it);
    release(ino);
    return "0";
  }
  if (c == "quota") return s_.quota_bytes = num(1), s_.quota_inodes = num(2), "0";
  if (c == "snap") {
    if (s_.snaps.count(w[1])) throw Error(EEXIST, "");
    s_.snaps[w[1]] = dump_of(s_);
    return "0";
  }
  if (c == "dropsnap") {
    if (!s_.snaps.erase(w[1])) throw Error(ENOENT, "");
    return "0";
  }
  if (c == "sdump") {
    if (!s_.snaps.count(w[1])) throw Error(ENOENT, "");
    return std::to_string(adler32(s_.snaps[w[1]]));
  }
  if (c == "dump") return std::to_string(adler32(dump_of(s_)));
  if (c == "fsync" || c == "sync" || c == "defrag" || c == "trim" || c == "scrub" || c == "removedev") return "0";
  throw Error(EINVAL, "unknown command " + c);
}

std::string Model::exec(const std::string& line) {
  auto w = split_words(line);
  auto one = [&](const std::vector<std::string>& words) -> std::string {
    try {
      return run(words);
    } catch (const Error& e) {
      return err_name(-e.code);
    }
  };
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
    State before = s_;
    std::string out;
    running_tx_ = true;
    for (auto& l : tx_) out += one(split_words(l)) + ";";
    running_tx_ = false;
    if (w[0] == "txcommit") return out + "0";
    s_ = before;
    return out + "ECANCELED";
  }
  return one(w);
}

Bytes Model::dump_of(const State& s) const {
  std::map<Bytes, u64> paths;
  std::function<void(u64, const Bytes&)> walk = [&](u64 dir, const Bytes& at) {
    for (auto& [name, e] : s.nodes.at(dir).entries) {
      paths[at + "/" + name] = e.first;
      if (s.nodes.at(e.first).dir()) walk(e.first, at + "/" + name);
    }
  };
  walk(1, "");
  std::map<u64, Bytes> first;
  Bytes out;
  char buf[96];
  for (auto& [p, ino] : paths) {
    const MNode& n = s.nodes.at(ino);
    auto [it, fresh] = first.try_emplace(ino, p);
    snprintf(buf, sizeof buf, " %o %llu %llu ", n.mode, (unsigned long long)n.nlink,
             (unsigned long long)(n.dir() ? n.entries.size() : n.data.size()));
    out += p + buf;
    if (!fresh) {
      out += "= " + it->second + "\n";
      continue;
    }
    if (n.lnk()) out += "-> " + n.data;
    if (n.reg()) {
      snprintf(buf, sizeof buf, "%08x", adler32(n.data));
      out += buf;
    }
    for (auto& [k, v] : n.xattrs) out += " " + k + "=" + v;
    out += "\n";
  }
  return out;
}

Bytes Model::state() const {
  Bytes out = dump_of(s_);
  for (auto& [n, d] : s_.snaps) out += "@" + n + "\n" + d;
  return out;
}

}  // namespace strata
