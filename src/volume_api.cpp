// Path resolution, handles, the concurrent read path, listings and prefetch.
#include <algorithm>
#include <cstdio>
#include <utility>

#include "volume.hpp"

namespace strata {

Bytes Volume::read_symlink(const Dataset& d, u64 ino) const {
  auto e = extent(d, ino, 0);
  if (!e || !e->in_leaf) throw Error(EIO, "symlink target missing");
  return e->data;
}

Volume::Resolved Volume::resolve(const Dataset& d, const Bytes& path, bool follow_last,
                                 bool want_parent) const {
  Bytes rest = path;
  u64 at = 1;
  int hops = 0;
  Resolved res;
  res.dir = res.ino = 1;
  if (path.size() > 4096) throw Error(ENAMETOOLONG, "path too long");
  size_t pos = 0;
  for (;;) {
    while (pos < rest.size() && rest[pos] == '/') pos++;
    if (pos == rest.size()) {
      if (want_parent && res.name.empty()) throw Error(EINVAL, "path names the root");
      return res;
    }
    size_t end = std::min(rest.find('/', pos), rest.size());
    Bytes name = rest.substr(pos, end - pos);
    size_t next = end;
    while (next < rest.size() && rest[next] == '/') next++;
    bool last = next == rest.size(), trailing = end != rest.size();
    Inode di = inode(d, at);
    if (!di.dir()) throw Error(ENOTDIR, "not a directory");
    pos = next;
    if (name == "." || name == "..") {
      if (last && want_parent) throw Error(EINVAL, "path ends in a dot entry");
      if (name == "..") at = di.parent;
      res = {at, at, {}};
      continue;
    }
    auto f = lookup(d, at, name);
    res = {at, f ? f->ino : 0, name};
    if (f && f->type == kLnk && (!last || (follow_last && !want_parent) || trailing)) {
      if (++hops > 40) throw Error(ELOOP, "too many symbolic links");
      Bytes target = read_symlink(d, f->ino);
      rest = target + "/" + rest.substr(next);
      if (last && !trailing) rest = target;
      pos = 0;
      if (target[0] == '/') at = 1;
      res = {at, at, {}};
      continue;
    }
    if (last) {
      if (!f && !want_parent && !(follow_last && !trailing)) throw Error(ENOENT, "no such entry");
      if (f && trailing && f->type != kDir) throw Error(ENOTDIR, "not a directory");
      return res;
    }
    if (!f) throw Error(ENOENT, "no such entry");
    at = f->ino;
  }
}

Volume::HandleP Volume::handle(i64 fd) {
  std::lock_guard lock(handle_mu_);
  auto it = handles_.find(fd);
  if (it == handles_.end()) throw Error(EBADF, "bad descriptor");
  return it->second;
}

i64 Volume::open(const Bytes& ds, const Bytes& path, int flags, u32 mode) {
  return guard([&]() -> i64 {
    auto finish = [&](Dataset& d, u64 ino) {
      std::lock_guard lock(handle_mu_);
      d.open_count[ino]++;
      handles_[next_fd_] = std::make_shared<Handle>(d.id, ino, flags);
      return next_fd_++;
    };
    std::unique_lock lock(mu_, std::defer_lock);
    if (!owner()) lock.lock();
    Dataset& d = dataset(ds);
    if ((flags & (kWrite | kCreate | kTrunc)) && d.snapshot) throw Error(EROFS, "snapshot");
    if (flags & (kWrite | kCreate | kTrunc)) check_writable();
    Resolved r;
    if ((flags & kCreate) && (flags & kExcl)) {
      r = resolve(d, path, false, true);
      if (r.ino) throw Error(EEXIST, "file exists");
    } else {
      r = resolve(d, path, !(flags & kNoFollow), false);
    }
    u64 ino = r.ino;
    if (!ino) {
      if (!(flags & kCreate)) throw Error(ENOENT, "no such file");
      Op op;
      op.code = Op::kCreate;
      op.ds = d.id, op.a = r.dir, op.s = r.name, op.aux = kReg | (mode & 07777);
      ino = u64(run(op));
    } else {
      Inode n = inode(d, ino);
      if (n.lnk()) throw Error(ELOOP, "is a symbolic link");
      if (n.dir() && (flags & (kWrite | kTrunc | kCreate))) throw Error(EISDIR, "is a directory");
      if ((flags & kTrunc) && n.size) {
        Op op;
        op.code = Op::kTruncate;
        op.ds = d.id, op.a = ino;
        run(op);
      }
    }
    i64 fd = finish(d, ino);
    throttle();
    return fd;
  });
}

i64 Volume::close(i64 fd) {
  return guard([&]() -> i64 {
    std::unique_lock lock(mu_, std::defer_lock);
    if (!owner()) lock.lock();
    HandleP h = handle(fd);
    {
      std::lock_guard l(handle_mu_);
      handles_.erase(fd);
    }
    auto it = sets_.find(h->ds);
    if (it == sets_.end()) return 0;
    Dataset& d = *it->second;
    auto oc = d.open_count.find(h->ino);
    if (oc != d.open_count.end() && --oc->second == 0) d.open_count.erase(oc);
    bool orphan = !d.snapshot && !opt_.readonly && !poisoned_ && !d.open_count.count(h->ino) &&
                  d.tree.get(fs_key(0, kRecOrphan, h->ino)).has_value();
    if (orphan) {
      Op op;
      op.code = Op::kReap;
      op.ds = d.id, op.a = h->ino;
      run(op);
    }
    return 0;
  });
}

// Reads copy pointers under the shared lock, pin the current epoch, then do device I/O,
// checksums and decompression with no lock held. Pinned blocks cannot be reallocated.
i64 Volume::read_at(Handle& h, void* buf, u64 n, u64 off) {
  if (!(h.flags & kRead)) throw Error(EBADF, "not open for reading");
  struct Piece {
    u64 at;          // offset in the record of this piece's first byte
    std::vector<Bp> bps;
    Bytes ready;
    bool direct;
  };
  std::vector<Piece> plan;
  u64 rs, end, token;
  Pool* pool;
  {
    auto lock = read_lock();
    rs = pool_->layout.record;  // the pool itself is replaced when a transaction is undone
    const Dataset& d = dataset(h.ds);
    Inode in = inode(d, h.ino);
    if (in.dir()) throw Error(EISDIR, "is a directory");
    if (off >= in.size) return 0;
    end = off + std::min(n, in.size - off);
    for (u64 rec = off / rs; rec * rs < end; rec++) {
      Piece p{0, {}, {}, true};
      auto it = d.dirty.find({h.ino, rec});
      if (it != d.dirty.end()) {
        u64 lo = std::max(off, rec * rs) - rec * rs, hi = std::min(end, (rec + 1) * rs) - rec * rs;
        p.ready = it->second->substr(size_t(lo), size_t(hi - lo));
        p.at = lo;
      } else if (auto e = extent(d, h.ino, rec)) {
        p.ready = e->data;
        p.bps = e->bps;
      }
      plan.push_back(std::move(p));
    }
    pool = pool_.get();
    token = pool->pin();
    if (opt_.prefetch) prefetch(d, h, off, end - off, in.size);
  }
  struct Unpin {
    Pool* p;
    u64 t;
    ~Unpin() { p->unpin(t); }
  } unpin{pool, token};
  memset(buf, 0, size_t(end - off));
  char* out = static_cast<char*>(buf);
  for (size_t i = 0; i < plan.size(); i++) {
    u64 base = (off / rs + i) * rs;
    auto copy = [&](u64 at, std::string_view s) {  // file offset `at` holds bytes `s`
      u64 lo = std::max(at, off), hi = std::min(at + s.size(), end);
      if (lo < hi) memcpy(out + (lo - off), s.data() + (lo - at), size_t(hi - lo));
    };
    u64 at = base + plan[i].at;
    if (!plan[i].ready.empty()) copy(at, plan[i].ready);
    for (auto& b : plan[i].bps) {
      if (at < end && at + b.len > off) copy(at, *pool->load_data(b));
      at += b.len;
    }
  }
  return i64(end - off);
}

i64 Volume::pread(i64 fd, void* buf, u64 n, u64 off) {
  return guard([&]() -> i64 { return read_at(*handle(fd), buf, n, off); });
}
i64 Volume::read(i64 fd, void* buf, u64 n) {
  return guard([&]() -> i64 {
    HandleP h = handle(fd);
    // The position is not held during I/O: descriptor locks always nest inside the volume lock.
    u64 at;
    {
      std::lock_guard lock(h->mu);
      at = h->pos;
    }
    i64 r = read_at(*h, buf, n, at);
    std::lock_guard lock(h->mu);
    h->pos = at + u64(r);
    return r;
  });
}

i64 Volume::pwrite(i64 fd, std::string_view data, u64 off) {
  return mutate([&]() -> i64 {
    HandleP h = handle(fd);
    if (!(h->flags & kWrite)) throw Error(EBADF, "not open for writing");
    // Long writes are split so that each logged operation stays small.
    u64 done = 0;
    do {
      Op op;
      op.code = Op::kWriteData;
      op.ds = h->ds, op.a = h->ino, op.off = off + done;
      op.s = Bytes(data.substr(size_t(done), 1u << 20));
      try {
        run(std::move(op));
      } catch (const Error& e) {
        if (!done || (e.code != ENOSPC && e.code != EDQUOT)) throw;
        return i64(done);
      }
      done = std::min<u64>(data.size(), done + (1u << 20));
      throttle();
    } while (done < data.size());
    return i64(data.size());
  });
}
i64 Volume::write(i64 fd, std::string_view data) {
  return mutate([&]() -> i64 {
    HandleP h = handle(fd);
    std::lock_guard lock(h->mu);
    if (!(h->flags & kWrite)) throw Error(EBADF, "not open for writing");
    if (h->flags & kAppend) h->pos = inode(dataset(h->ds), h->ino).size;
    Op op;
    op.code = Op::kWriteData;
    op.ds = h->ds, op.a = h->ino, op.off = h->pos;
    op.s = Bytes(data.substr(0, 1u << 20));
    i64 r = run(std::move(op));
    h->pos += u64(r);
    return r;
  });
}

i64 Volume::seek(i64 fd, i64 off, int whence) {
  return guard([&]() -> i64 {
    HandleP h = handle(fd);
    auto lock = read_lock();
    std::lock_guard l(h->mu);
    const Dataset& d = dataset(h->ds);
    u64 size = inode(d, h->ino).size, rs = pool_->layout.record;
    i64 to = 0;
    if (whence == 0) to = off;
    else if (whence == 1) to = i64(h->pos) + off;
    else if (whence == 2) to = i64(size) + off;
    else if (whence == kSeekData || whence == kSeekHole) {
      // Holes are reported at record granularity.
      if (off < 0 || u64(off) >= size) throw Error(ENXIO, "offset beyond end of file");
      auto present = [&](u64 rec) {
        return d.dirty.count({h->ino, rec}) || extent(d, h->ino, rec).has_value();
      };
      to = off;
      while (u64(to) < size && present(u64(to) / rs) != (whence == kSeekData))
        to = i64((u64(to) / rs + 1) * rs);
      if (u64(to) >= size) {
        if (whence == kSeekData) throw Error(ENXIO, "no data after offset");
        to = i64(size);
      }
    } else {
      throw Error(EINVAL, "bad whence");
    }
    if (to < 0) throw Error(EINVAL, "negative offset");
    h->pos = u64(to);
    return to;
  });
}

i64 Volume::ftruncate(i64 fd, u64 len) {
  return mutate([&]() -> i64 {
    HandleP h = handle(fd);
    if (!(h->flags & kWrite)) throw Error(EBADF, "not open for writing");
    Op op;
    op.code = Op::kTruncate;
    op.ds = h->ds, op.a = h->ino, op.len = len;
    return run(op);
  });
}
i64 Volume::truncate(const Bytes& ds, const Bytes& path, u64 len) {
  return mutate([&]() -> i64 {
    Dataset& d = dataset(ds);
    Op op;
    op.code = Op::kTruncate;
    op.ds = d.id, op.len = len;
    op.a = resolve(d, path, true, false).ino;
    if (!op.a) throw Error(ENOENT, "no such file");
    if (inode(d, op.a).dir()) throw Error(EISDIR, "is a directory");
    return run(op);
  });
}
i64 Volume::punch(i64 fd, u64 off, u64 len) {
  return mutate([&]() -> i64 {
    HandleP h = handle(fd);
    if (!(h->flags & kWrite)) throw Error(EBADF, "not open for writing");
    if (off + len < off || len == 0) throw Error(EINVAL, "bad range");
    Op op;
    op.code = Op::kPunch;
    op.ds = h->ds, op.a = h->ino, op.off = off, op.len = len;
    return run(op);
  });
}
i64 Volume::reflink(i64 src, u64 soff, i64 dst, u64 doff, u64 len) {
  return mutate([&]() -> i64 {
    HandleP s = handle(src), t = handle(dst);
    if (s->ds != t->ds) throw Error(EXDEV, "reflinks stay inside one dataset");
    if (!(s->flags & kRead) || !(t->flags & kWrite)) throw Error(EBADF, "wrong access mode");
    Op op;
    op.code = Op::kCloneRange;
    op.ds = s->ds, op.a = s->ino, op.b = t->ino, op.off = soff, op.aux = doff, op.len = len;
    return run(op);
  });
}

namespace {
void fill(Stat& st, u64 ino, const Inode& n) {
  st = {ino, n.nlink, n.size, n.mtime, n.ctime, n.mode};
}
}  // namespace

i64 Volume::fstat(i64 fd, Stat& st) {
  return guard([&]() -> i64 {
    HandleP h = handle(fd);
    auto lock = read_lock();
    fill(st, h->ino, inode(dataset(h->ds), h->ino));
    return 0;
  });
}
i64 Volume::stat(const Bytes& ds, const Bytes& path, Stat& st, bool follow) {
  return guard([&]() -> i64 {
    auto lock = read_lock();
    Dataset& d = dataset(ds);
    u64 ino = resolve(d, path, follow, false).ino;
    if (!ino) throw Error(ENOENT, "no such file");
    fill(st, ino, inode(d, ino));
    return 0;
  });
}

i64 Volume::mkdir(const Bytes& ds, const Bytes& path, u32 mode) {
  return mutate([&]() -> i64 {
    Dataset& d = dataset(ds);
    auto r = resolve(d, path, false, true);
    if (r.ino) throw Error(EEXIST, "name exists");
    Op op;
    op.code = Op::kCreate;
    op.ds = d.id, op.a = r.dir, op.s = r.name, op.aux = kDir | (mode & 07777);
    run(op);
    return 0;
  });
}
i64 Volume::symlink(const Bytes& ds, const Bytes& target, const Bytes& path) {
  return mutate([&]() -> i64 {
    Dataset& d = dataset(ds);
    auto r = resolve(d, path, false, true);
    if (r.ino) throw Error(EEXIST, "name exists");
    Op op;
    op.code = Op::kCreate;
    op.ds = d.id, op.a = r.dir, op.s = r.name, op.t = target, op.aux = kLnk | 0777;
    run(op);
    return 0;
  });
}
i64 Volume::readlink(const Bytes& ds, const Bytes& path, Bytes& out) {
  return guard([&]() -> i64 {
    auto lock = read_lock();
    Dataset& d = dataset(ds);
    u64 ino = resolve(d, path, false, false).ino;
    if (!ino) throw Error(ENOENT, "no such file");
    if (!inode(d, ino).lnk()) throw Error(EINVAL, "not a symbolic link");
    out = read_symlink(d, ino);
    return i64(out.size());
  });
}
i64 Volume::unlink(const Bytes& ds, const Bytes& path) {
  return mutate([&]() -> i64 {
    Dataset& d = dataset(ds);
    auto r = resolve(d, path, false, true);
    if (!r.ino) throw Error(ENOENT, "no such file");
    Op op;
    op.code = Op::kUnlink;
    op.ds = d.id, op.a = r.dir, op.s = r.name, op.len = d.open_count.count(r.ino) ? 1 : 0;
    return run(op);
  });
}
i64 Volume::rmdir(const Bytes& ds, const Bytes& path) {
  return mutate([&]() -> i64 {
    Dataset& d = dataset(ds);
    auto r = resolve(d, path, false, true);
    if (!r.ino) throw Error(ENOENT, "no such directory");
    Op op;
    op.code = Op::kUnlink;
    op.ds = d.id, op.a = r.dir, op.s = r.name, op.aux = 1, op.len = d.open_count.count(r.ino) ? 1 : 0;
    return run(op);
  });
}
i64 Volume::link(const Bytes& ds, const Bytes& from, const Bytes& to) {
  return mutate([&]() -> i64 {
    Dataset& d = dataset(ds);
    auto s = resolve(d, from, false, false);
    if (!s.ino) throw Error(ENOENT, "no such file");
    auto t = resolve(d, to, false, true);
    if (t.ino) throw Error(EEXIST, "name exists");
    Op op;
    op.code = Op::kLink;
    op.ds = d.id, op.a = s.ino, op.b = t.dir, op.s = t.name;
    return run(op);
  });
}
i64 Volume::rename(const Bytes& ds, const Bytes& from, const Bytes& to, int flags) {
  return mutate([&]() -> i64 {
    if (flags < 0 || flags > kExchange) throw Error(EINVAL, "bad flags");
    Dataset& d = dataset(ds);
    auto s = resolve(d, from, false, true), t = resolve(d, to, false, true);
    Op op;
    op.code = Op::kRename;
    op.ds = d.id, op.a = s.dir, op.s = s.name, op.b = t.dir, op.t = t.name, op.aux = u64(flags);
    op.len = t.ino && d.open_count.count(t.ino) ? 1 : 0;
    return run(op);
  });
}
i64 Volume::chmod(const Bytes& ds, const Bytes& path, u32 mode) {
  return mutate([&]() -> i64 {
    Dataset& d = dataset(ds);
    Op op;
    op.code = Op::kChmod;
    op.ds = d.id, op.a = resolve(d, path, true, false).ino, op.aux = mode;
    if (!op.a) throw Error(ENOENT, "no such file");
    return run(op);
  });
}

i64 Volume::readdir(const Bytes& ds, const Bytes& path, u64 after, size_t max, std::vector<DirEntry>& out) {
  return guard([&]() -> i64 {
    auto lock = read_lock();
    Dataset& d = dataset(ds);
    u64 ino = resolve(d, path, true, false).ino;
    if (!ino) throw Error(ENOENT, "no such directory");
    if (!inode(d, ino).dir()) throw Error(ENOTDIR, "not a directory");
    out.clear();
    if (max == 0 || after == UINT64_MAX) return 0;
    d.tree.scan(fs_key(ino, kRecDirIdx, after + 1), [&](const Bytes& k, const Bytes& v) {
      if (get_be(k, 0, 8) != ino || u8(k[8]) != kRecDirIdx) return false;
      Reader r(v);
      DirEntry e;
      e.cookie = get_be(k, 9, 8);
      e.ino = r.var();
      e.type = u32(r.var());
      e.name = Bytes(r.raw(r.left()));
      out.push_back(std::move(e));
      return out.size() < max;
    });
    return i64(out.size());
  });
}

i64 Volume::setxattr(const Bytes& ds, const Bytes& path, const Bytes& name, const Bytes& val, int flags) {
  return mutate([&]() -> i64 {
    if (name.empty() || name.size() > 255) throw Error(EINVAL, "bad attribute name");
    if (val.size() > 1024) throw Error(E2BIG, "attribute value too large");
    Dataset& d = dataset(ds);
    Op op;
    op.code = Op::kSetXattr;
    op.ds = d.id, op.a = resolve(d, path, true, false).ino, op.s = name, op.t = val, op.aux = u64(flags);
    if (!op.a) throw Error(ENOENT, "no such file");
    return run(op);
  });
}
i64 Volume::removexattr(const Bytes& ds, const Bytes& path, const Bytes& name) {
  return mutate([&]() -> i64 {
    Dataset& d = dataset(ds);
    Op op;
    op.code = Op::kDelXattr;
    op.ds = d.id, op.a = resolve(d, path, true, false).ino, op.s = name;
    if (!op.a) throw Error(ENOENT, "no such file");
    return run(op);
  });
}
i64 Volume::getxattr(const Bytes& ds, const Bytes& path, const Bytes& name, Bytes& out) {
  return guard([&]() -> i64 {
    auto lock = read_lock();
    Dataset& d = dataset(ds);
    u64 ino = resolve(d, path, true, false).ino;
    if (!ino) throw Error(ENOENT, "no such file");
    auto v = d.tree.get(fs_key(ino, kRecXattr, name));
    if (!v) throw Error(ENODATA, "no such attribute");
    out = *v;
    return i64(out.size());
  });
}
i64 Volume::listxattr(const Bytes& ds, const Bytes& path, std::vector<Bytes>& out) {
  return guard([&]() -> i64 {
    auto lock = read_lock();
    Dataset& d = dataset(ds);
    u64 ino = resolve(d, path, true, false).ino;
    if (!ino) throw Error(ENOENT, "no such file");
    out.clear();
    d.tree.scan(fs_key(ino, kRecXattr), [&](const Bytes& k, const Bytes&) {
      if (get_be(k, 0, 8) != ino || u8(k[8]) != kRecXattr) return false;
      out.push_back(k.substr(9));
      return true;
    });
    return i64(out.size());
  });
}

// One line per name, sorted by path. Timestamps and inode numbers are left out; hard links
// are shown by the first path of their inode.
Bytes Volume::dump(const Bytes& ds) {
  auto lock = read_lock();
  Dataset& d = dataset(ds);
  std::map<u64, Bytes> first;
  std::map<Bytes, std::pair<u64, u32>> paths;
  std::function<void(u64, const Bytes&)> walk = [&](u64 dir, const Bytes& at) {
    std::vector<std::pair<Bytes, std::pair<u64, u32>>> kids;
    d.tree.scan(fs_key(dir, kRecDirIdx), [&](const Bytes& k, const Bytes& v) {
      if (get_be(k, 0, 8) != dir || u8(k[8]) != kRecDirIdx) return false;
      Reader r(v);
      u64 ino = r.var();
      u32 type = u32(r.var());
      kids.push_back({at + "/" + Bytes(r.raw(r.left())), {ino, type}});
      return true;
    });
    for (auto& [p, f] : kids) {
      paths[p] = f;
      if (f.second == kDir) walk(f.first, p);
    }
  };
  walk(1, "");
  char hex[96];
  Bytes out;
  for (auto& [p, f] : paths) {
    u64 ino = f.first;
    Inode n = inode(d, ino);
    auto [it, fresh] = first.try_emplace(ino, p);
    snprintf(hex, sizeof hex, " %o %llu %llu ", n.mode, (unsigned long long)n.nlink,
             (unsigned long long)n.size);
    out += p + hex;
    if (!fresh) {
      out += "= " + it->second + "\n";
      continue;
    }
    if (n.lnk()) out += "-> " + read_symlink(d, ino);
    if (n.reg()) {
      u32 sum = 1;
      u64 rs = pool_->layout.record;
      for (u64 rec = 0; rec * rs < n.size; rec++) {
        Bytes b = read_record(d, ino, rec);
        b.resize(size_t(std::min(rs, n.size - rec * rs)));
        sum = adler32(b, sum);
      }
      snprintf(hex, sizeof hex, "%08x", sum);
      out += hex;
    }
    d.tree.scan(fs_key(ino, kRecXattr), [&](const Bytes& k, const Bytes& v) {
      if (get_be(k, 0, 8) != ino || u8(k[8]) != kRecXattr) return false;
      out += " " + k.substr(9) + "=" + v;
      return true;
    });
    out += "\n";
  }
  return out;
}

// ---------------------------------------------------------------- prefetch
// After two sequential reads the next records are loaded in the background. Queued extents
// hold an epoch pin, so they cannot be reused before they are read.
void Volume::prefetch(const Dataset& d, Handle& h, u64 off, u64 n, u64 size) {
  std::lock_guard lock(pf_mu_);
  if (h.last_end != off) {
    h.last_end = off + n;
    h.streak = 0;
    return;
  }
  h.last_end = off + n;
  if (++h.streak < 2) return;
  u64 rs = pool_->layout.record, rec = (off + n + rs - 1) / rs;
  std::vector<Bp> bps;
  for (u64 i = 0; i < 4 && (rec + i) * rs < size; i++)
    if (!d.dirty.count({h.ino, rec + i}))
      if (auto e = extent(d, h.ino, rec + i)) bps.insert(bps.end(), e->bps.begin(), e->bps.end());
  if (bps.empty()) return;
  if (pf_queue_.size() > 16) return;
  pf_queue_.push_back({std::move(bps), pool_->pin()});
  pf_cv_.notify_one();
}

void Volume::prefetch_loop() {
  std::unique_lock lock(pf_mu_);
  for (;;) {
    pf_cv_.wait(lock, [&] { return pf_stop_ || !pf_queue_.empty(); });
    if (pf_queue_.empty()) return;
    auto [bps, token] = std::move(pf_queue_.front());
    pf_queue_.pop_front();
    lock.unlock();
    Pool* pool = pool_.get();  // stable while a pin is held
    for (auto& b : bps) {
      try {
        pool->load_data(b);
        pool->stats.prefetched++;
      } catch (const Error&) {
        // the foreground read will report it
      }
    }
    pool->unpin(token);
    lock.lock();
  }
}

}  // namespace strata
