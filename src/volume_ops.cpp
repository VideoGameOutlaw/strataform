// The operations themselves: each validates first, then changes the dataset's tree.
#include <algorithm>

#include "volume.hpp"

namespace strata {

namespace {
constexpr size_t kInlineMax = 768;  // records whose content fits are packed into the leaf
constexpr size_t kNameMax = 255;
constexpr u64 kMaxFile = 1ull << 46;

Bytes dirent_key(u64 dir, std::string_view name) {
  Bytes k = fs_key(dir, kRecDirent);
  put_be(k, crc32c(name), 4);
  k.append(name);
  return k;
}
void check_entry_name(std::string_view n) {
  if (n.empty() || n == "." || n == "..") throw Error(EINVAL, "bad file name");
  if (n.size() > kNameMax) throw Error(ENAMETOOLONG, "file name too long");
  if (n.find('/') != n.npos || n.find('\0') != n.npos) throw Error(EINVAL, "bad file name");
}
size_t content_size(std::string_view s) {
  size_t n = s.size();
  while (n && s[n - 1] == 0) n--;
  return n;
}
}  // namespace

std::optional<Inode> Volume::find_inode(const Dataset& d, u64 ino) const {
  auto v = d.tree.get(fs_key(ino, kRecInode));
  if (!v) return std::nullopt;
  return Inode::decode(*v);
}
Inode Volume::inode(const Dataset& d, u64 ino) const {
  if (auto n = find_inode(d, ino)) return *n;
  throw Error(ENOENT, "no such inode");
}
void Volume::put_inode(Dataset& d, u64 ino, const Inode& n) {
  d.tree.put(fs_key(ino, kRecInode), n.encode());
}

std::optional<Volume::Found> Volume::lookup(const Dataset& d, u64 dir, std::string_view name) const {
  auto v = d.tree.get(dirent_key(dir, name));
  if (!v) return std::nullopt;
  Reader r(*v);
  Found f;
  f.ino = r.var();
  f.cookie = r.var();
  f.type = u32(r.var());
  return f;
}

// Every entry is stored twice: by name hash for lookup, by cookie for ordered iteration.
void Volume::add_entry(Dataset& d, u64 dir, Inode& di, std::string_view name, u64 ino, u32 type) {
  Writer w;
  w.var(ino);
  w.var(di.next_cookie);
  w.var(type);
  d.tree.put(dirent_key(dir, name), w.out);
  Writer x;
  x.var(ino);
  x.var(type);
  x.raw(name);
  d.tree.put(fs_key(dir, kRecDirIdx, di.next_cookie), x.out);
  di.next_cookie++;
  di.size++;
}
void Volume::remove_entry(Dataset& d, u64 dir, std::string_view name, u64 cookie) {
  d.tree.del(dirent_key(dir, name));
  d.tree.del(fs_key(dir, kRecDirIdx, cookie));
}
bool Volume::dir_empty(const Dataset& d, u64 dir) const { return inode(d, dir).size == 0; }

void Volume::charge(Dataset& d, i64 bytes, i64 inodes, bool check) {
  u64 nb = d.used_bytes + u64(bytes), ni = d.inodes + u64(inodes);
  if (check && ((bytes > 0 && d.quota_bytes && nb > d.quota_bytes) ||
                (inodes > 0 && d.quota_inodes && ni > d.quota_inodes)))
    throw Error(EDQUOT, "dataset quota exceeded");
  d.used_bytes = nb;
  d.inodes = ni;
  d.changed = true;
}

i64 Volume::do_create(Dataset& d, const Op& op) {
  check_entry_name(op.s);
  Inode di = inode(d, op.a);
  if (!di.dir()) throw Error(ENOTDIR, "parent is not a directory");
  if (!di.nlink) throw Error(ENOENT, "parent directory was removed");
  if (lookup(d, op.a, op.s)) throw Error(EEXIST, "name exists");
  Inode n;
  n.mode = u32(op.aux);
  if (n.lnk() && (op.t.empty() || op.t.size() > 1024)) throw Error(EINVAL, "bad symlink target");
  charge(d, 0, 1, !replaying_);
  u64 ino = d.next_ino++;
  n.nlink = n.dir() ? 2 : 1;
  n.parent = n.dir() ? op.a : 0;
  n.mtime = n.ctime = op.time;
  if (n.lnk()) {
    n.size = op.t.size();
    Extent e;
    e.in_leaf = true;
    e.data = op.t;
    d.tree.put(fs_key(ino, kRecExtent, 0), e.encode());
  }
  put_inode(d, ino, n);
  add_entry(d, op.a, di, op.s, ino, n.mode & kTypeMask);
  if (n.dir()) di.nlink++;
  di.mtime = di.ctime = op.time;
  put_inode(d, op.a, di);
  return i64(ino);
}

i64 Volume::do_link(Dataset& d, const Op& op) {
  check_entry_name(op.s);
  Inode n = inode(d, op.a), di = inode(d, op.b);
  if (n.dir()) throw Error(EPERM, "directories cannot be hard linked");
  if (!di.dir()) throw Error(ENOTDIR, "parent is not a directory");
  if (!di.nlink || !n.nlink) throw Error(ENOENT, "target was removed");
  if (lookup(d, op.b, op.s)) throw Error(EEXIST, "name exists");
  n.nlink++;
  n.ctime = op.time;
  put_inode(d, op.a, n);
  add_entry(d, op.b, di, op.s, op.a, n.mode & kTypeMask);
  di.mtime = di.ctime = op.time;
  put_inode(d, op.b, di);
  return 0;
}

// Gives up one name. The last name removes the inode, or parks it as an orphan while open.
void Volume::drop_link(Dataset& d, u64 ino, u64 time, bool keep_open) {
  Inode n = inode(d, ino);
  n.nlink = n.dir() ? 0 : n.nlink - 1;
  n.ctime = time;
  put_inode(d, ino, n);
  if (n.nlink) return;
  if (keep_open)
    d.tree.put(fs_key(0, kRecOrphan, ino), "");
  else
    reap(d, ino);
}

void Volume::reap(Dataset& d, u64 ino) {
  auto found = find_inode(d, ino);
  if (!found) return;
  drop_extents(d, ino, 0, UINT64_MAX);
  std::vector<Bytes> keys;
  d.tree.scan(fs_key(ino, 0), [&](const Bytes& k, const Bytes&) {
    if (get_be(k, 0, 8) != ino) return false;
    keys.push_back(k);
    return true;
  });
  for (auto& k : keys) d.tree.del(k);
  d.tree.del(fs_key(0, kRecOrphan, ino));
  charge(d, found->reg() ? -i64(found->size) : 0, -1, false);
}

i64 Volume::do_unlink(Dataset& d, const Op& op) {
  auto f = lookup(d, op.a, op.s);
  if (!f) throw Error(ENOENT, "no such entry");
  bool rmdir = op.aux == 1;
  Inode di = inode(d, op.a);
  if (rmdir && f->type != kDir) throw Error(ENOTDIR, "not a directory");
  if (!rmdir && f->type == kDir) throw Error(EISDIR, "is a directory");
  if (rmdir && !dir_empty(d, f->ino)) throw Error(ENOTEMPTY, "directory not empty");
  remove_entry(d, op.a, op.s, f->cookie);
  di.size--;
  if (rmdir) di.nlink--;
  di.mtime = di.ctime = op.time;
  put_inode(d, op.a, di);
  drop_link(d, f->ino, op.time, op.len == 1);
  return 0;
}

i64 Volume::do_rename(Dataset& d, const Op& op) {
  check_entry_name(op.s);
  check_entry_name(op.t);
  auto src = lookup(d, op.a, op.s);
  if (!src) throw Error(ENOENT, "no such entry");
  auto dst = lookup(d, op.b, op.t);
  if (!inode(d, op.b).dir() || !inode(d, op.b).nlink) throw Error(ENOENT, "target directory is gone");
  bool swap = op.aux == kExchange;
  if (op.aux == kNoReplace && dst) throw Error(EEXIST, "target exists");
  if (swap && !dst) throw Error(ENOENT, "nothing to exchange with");
  // A directory may not move underneath itself.
  auto below = [&](u64 dir, u64 anc) {
    for (u64 at = dir, hops = 0; hops < 4096; hops++) {
      if (at == anc) return true;
      if (at == 1) return false;
      at = inode(d, at).parent;
    }
    throw Error(ELOOP, "directory tree too deep");
  };
  if (src->type == kDir && below(op.b, src->ino)) throw Error(EINVAL, "would create a cycle");
  if (swap && dst->type == kDir && below(op.a, dst->ino)) throw Error(EINVAL, "would create a cycle");
  if (dst && dst->ino == src->ino) return 0;  // two names of one file: POSIX says do nothing
  if (dst && !swap) {
    if (src->type == kDir && dst->type != kDir) throw Error(ENOTDIR, "target is not a directory");
    if (src->type != kDir && dst->type == kDir) throw Error(EISDIR, "target is a directory");
    if (dst->type == kDir && !dir_empty(d, dst->ino)) throw Error(ENOTEMPTY, "target not empty");
  }
  Inode sd = inode(d, op.a);
  remove_entry(d, op.a, op.s, src->cookie);
  sd.size--;
  if (src->type == kDir) sd.nlink--;
  sd.mtime = sd.ctime = op.time;
  put_inode(d, op.a, sd);
  Inode td = inode(d, op.b);
  if (dst) {
    remove_entry(d, op.b, op.t, dst->cookie);
    td.size--;
    if (dst->type == kDir) td.nlink--;
  }
  add_entry(d, op.b, td, op.t, src->ino, src->type);
  if (src->type == kDir) td.nlink++;
  td.mtime = td.ctime = op.time;
  put_inode(d, op.b, td);
  auto touch = [&](u64 ino, u32 type, u64 parent) {
    Inode n = inode(d, ino);
    if (type == kDir) n.parent = parent;
    n.ctime = op.time;
    put_inode(d, ino, n);
  };
  touch(src->ino, src->type, op.b);
  if (swap) {
    sd = inode(d, op.a);
    add_entry(d, op.a, sd, op.s, dst->ino, dst->type);
    if (dst->type == kDir) sd.nlink++;
    put_inode(d, op.a, sd);
    touch(dst->ino, dst->type, op.a);
  } else if (dst) {
    drop_link(d, dst->ino, op.time, op.len == 1);
  }
  return 0;
}

// ---------------------------------------------------------------- file data
namespace {
Bytes extent_key(u64 ino, u64 rec, size_t part) {
  Bytes k = fs_key(ino, kRecExtent, rec);
  if (part) k.push_back(char(part));
  return k;
}
}  // namespace

std::optional<Extent> Volume::extent(const Dataset& d, u64 ino, u64 rec) const {
  auto v = d.tree.get(extent_key(ino, rec, 0));
  if (!v) return std::nullopt;
  Extent e = Extent::decode(*v);
  for (size_t part = 1; e.more; part++) {
    v = part < 256 ? d.tree.get(extent_key(ino, rec, part)) : std::nullopt;
    if (!v) throw Error(EIO, "extent: continuation missing");
    Extent x = Extent::decode(*v);
    e.bps.insert(e.bps.end(), x.bps.begin(), x.bps.end());
    e.more = x.more;
  }
  return e;
}

// Writes the entries of one record and returns how many there are. On a badly fragmented pool a
// record is many small pieces, whose pointers do not all fit one entry.
size_t Volume::put_extent(Dataset& d, u64 ino, u64 rec, const Extent& e) {
  size_t room = pool_->node_cap / 2 - 64, part = 0, i = 0;
  Extent x;
  x.in_leaf = e.in_leaf, x.data = e.data;
  do {
    size_t bytes = 0;
    x.bps.clear();
    for (; i < e.bps.size(); i++) {
      bytes += e.bps[i].encode().size();
      if (bytes > room && !x.bps.empty()) break;
      x.bps.push_back(e.bps[i]);
    }
    x.more = i < e.bps.size();
    d.tree.put(extent_key(ino, rec, part++), x.encode());
  } while (x.more);
  return part;
}

Bytes Volume::read_record(const Dataset& d, u64 ino, u64 rec) {
  auto it = d.dirty.find({ino, rec});
  if (it != d.dirty.end()) return *it->second;
  Bytes out;
  if (auto e = extent(d, ino, rec)) {
    if (e->in_leaf) out = e->data;
    for (auto& b : e->bps) out += *pool_->load_data(b);
  }
  if (out.size() > pool_->layout.record) throw Error(EIO, "extent longer than its record");
  out.resize(pool_->layout.record, 0);
  return out;
}

Bytes& Volume::dirty_record(Dataset& d, u64 ino, u64 rec, bool overwrite) {
  auto it = d.dirty.find({ino, rec});
  if (it != d.dirty.end()) return *it->second;
  auto buf = std::make_shared<Bytes>(overwrite ? Bytes(pool_->layout.record, 0) : read_record(d, ino, rec));
  dirty_bytes_ += buf->size();
  return *(d.dirty[{ino, rec}] = buf);
}

void Volume::set_extent(Dataset& d, u64 ino, u64 rec, const Extent* e) {
  if (auto old = extent(d, ino, rec)) {
    // Own the path first: until then the old pointers may be shared with a snapshot.
    size_t part = e ? put_extent(d, ino, rec, *e) : 0;
    while (part < 256 && d.tree.del(extent_key(ino, rec, part))) part++;
    for (auto& b : old->bps) pool_->unref(b);
  } else if (e) {
    put_extent(d, ino, rec, *e);
  }
}

void Volume::drop_extents(Dataset& d, u64 ino, u64 from, u64 to) {
  for (auto it = d.dirty.lower_bound({ino, from}); it != d.dirty.end() && it->first.first == ino &&
                                                   it->first.second < to;) {
    dirty_bytes_ -= std::min(dirty_bytes_, it->second->size());
    it = d.dirty.erase(it);
  }
  std::vector<u64> recs;
  d.tree.scan(fs_key(ino, kRecExtent, from), [&](const Bytes& k, const Bytes&) {
    if (get_be(k, 0, 8) != ino || u8(k[8]) != kRecExtent) return false;
    u64 r = get_be(k, 9, 8);
    if (r >= to) return false;
    if (k.size() == 17) recs.push_back(r);
    return true;
  });
  for (u64 r : recs) set_extent(d, ino, r, nullptr);
}

i64 Volume::do_write(Dataset& d, const Op& op) {
  Inode n = inode(d, op.a);
  if (!n.reg()) throw Error(EINVAL, "not a regular file");
  u64 end = op.off + op.s.size();
  if (end < op.off || end > kMaxFile) throw Error(EFBIG, "file too large");
  if (op.s.empty()) return 0;
  if (end > n.size) charge(d, i64(end - n.size), 0, !replaying_);
  u64 rs = pool_->layout.record;
  for (u64 pos = op.off; pos < end;) {
    u64 rec = pos / rs, in = pos % rs, m = std::min(rs - in, end - pos);
    Bytes& buf = dirty_record(d, op.a, rec, m == rs);
    memcpy(buf.data() + in, op.s.data() + (pos - op.off), size_t(m));
    pos += m;
  }
  n.size = std::max(n.size, end);
  n.mtime = n.ctime = op.time;
  put_inode(d, op.a, n);
  return i64(op.s.size());
}

i64 Volume::do_truncate(Dataset& d, u64 ino, u64 len, u64 time) {
  Inode n = inode(d, ino);
  if (!n.reg()) throw Error(EINVAL, "not a regular file");
  if (len > kMaxFile) throw Error(EFBIG, "file too large");
  charge(d, i64(len) - i64(n.size), 0, !replaying_);
  u64 rs = pool_->layout.record;
  if (len < n.size) {
    u64 rec = len / rs, in = len % rs;
    drop_extents(d, ino, in ? rec + 1 : rec, UINT64_MAX);
    if (in && (d.dirty.count({ino, rec}) || extent(d, ino, rec))) {
      Bytes& buf = dirty_record(d, ino, rec, false);
      std::fill(buf.begin() + long(in), buf.end(), 0);
    }
  }
  n.size = len;
  n.mtime = n.ctime = time;
  put_inode(d, ino, n);
  return 0;
}

// Zeroes a range without changing the size; whole records give their space back.
i64 Volume::do_punch(Dataset& d, const Op& op) {
  Inode n = inode(d, op.a);
  if (!n.reg()) throw Error(EINVAL, "not a regular file");
  u64 rs = pool_->layout.record, end = std::min(n.size, op.off + op.len);
  for (u64 pos = op.off; pos < end;) {
    u64 rec = pos / rs, in = pos % rs, m = std::min(rs - in, end - pos);
    if (in == 0 && (m == rs || end == n.size)) {
      u64 stop = end == n.size ? UINT64_MAX : end / rs;
      drop_extents(d, op.a, rec, stop);
      pos = end == n.size ? end : stop * rs;
      continue;
    }
    if (d.dirty.count({op.a, rec}) || extent(d, op.a, rec)) {
      Bytes& buf = dirty_record(d, op.a, rec, false);
      std::fill(buf.begin() + long(in), buf.begin() + long(in + m), 0);
    }
    pos += m;
  }
  n.mtime = n.ctime = op.time;
  put_inode(d, op.a, n);
  return 0;
}

// Reflink: the destination shares the source's extents until either side is rewritten.
i64 Volume::do_clone_range(Dataset& d, const Op& op) {
  u64 rs = pool_->layout.record, soff = op.off, doff = op.aux;
  Inode s = inode(d, op.a), n = inode(d, op.b);
  if (!s.reg() || !n.reg()) throw Error(EINVAL, "not a regular file");
  if (soff % rs || doff % rs) throw Error(EINVAL, "reflink offsets must be record aligned");
  if (soff >= s.size) return 0;
  u64 len = std::min(op.len, s.size - soff);
  if (len % rs && soff + len != s.size) throw Error(EINVAL, "reflink length must be record aligned");
  if (len % rs && doff + len < n.size) throw Error(EINVAL, "partial tail inside the target");
  if (op.a == op.b && soff < doff + len && doff < soff + len) throw Error(EINVAL, "ranges overlap");
  u64 end = doff + len;
  if (end > kMaxFile) throw Error(EFBIG, "file too large");
  if (end > n.size) charge(d, i64(end - n.size), 0, !replaying_);
  for (u64 i = 0; i * rs < len; i++) {
    u64 from = soff / rs + i, to = doff / rs + i;
    drop_extents(d, op.b, to, to + 1);
    if (d.dirty.count({op.a, from})) {
      Bytes data = read_record(d, op.a, from);
      dirty_record(d, op.b, to, true) = data;
      continue;
    }
    if (extent(d, op.a, from)) {
      // Touch the source's leaf and the target's path before taking references, so that any
      // copy-on-write caused by sharing with a snapshot has already been accounted for.
      auto e = extent(d, op.a, from);
      put_extent(d, op.b, to, *e);
      for (auto& b : e->bps) pool_->ref(b);
    }
  }
  n.size = std::max(n.size, end);
  n.mtime = n.ctime = op.time;
  put_inode(d, op.b, n);
  return i64(len);
}

// ---------------------------------------------------------------- delayed allocation
// When no contiguous run is left, a record is stored as several smaller pieces.
void Volume::store_piece(std::string_view data, u64 birth, std::vector<Bp>& out) {
  const Layout& l = pool_->layout;
  try {
    if (l.dedup) {
      Bytes stored(data);
      Hash h = blake2b256(stored);
      Bytes k = "H";
      k.append(reinterpret_cast<const char*>(h.data()), 32);
      if (auto v = mos_->get(k)) {
        Bp b = Bp::decode(*v);
        if (b.len == data.size()) {
          pool_->ref(b);
          pool_->stats.dedup_hits++;
          out.push_back(b);
          return;
        }
      }
      // Deduplicated blocks are stored uncompressed, so the stored hash is the content hash.
      Bp b = pool_->write_block(Bp::kData, data, false, birth);
      b.flags |= Bp::kDedup;
      mos_->put(k, b.encode());
      out.push_back(b);
      return;
    }
    out.push_back(pool_->write_block(Bp::kData, data, l.compress, birth));
  } catch (const Error& e) {
    if (e.code != ENOSPC || data.size() <= kBlock) throw;
    size_t half = std::max<size_t>(kBlock, data.size() / 2 / kBlock * kBlock);
    store_piece(data.substr(0, half), birth, out);
    store_piece(data.substr(half), birth, out);
  }
}

Extent Volume::store_record(std::string_view data, u64 birth) {
  Extent e;
  if (data.size() <= kInlineMax) {
    e.in_leaf = true;
    e.data = Bytes(data);
  } else {
    store_piece(data, birth, e.bps);
  }
  return e;
}

void Volume::flush_data(Dataset& d) {
  u64 birth = pool_->open_txg();
  for (auto& [key, buf] : d.dirty) {
    auto [ino, rec] = key;
    size_t n = content_size(*buf);
    if (n == 0) {
      set_extent(d, ino, rec, nullptr);
      continue;
    }
    Extent e = store_record(std::string_view(*buf).substr(0, n), birth);
    if (!e.in_leaf && e.bps.size() == 1) {
      // keep the freshly written record warm
      pool_->load_data_hint(e.bps[0], std::string_view(*buf).substr(0, n));
    }
    set_extent(d, ino, rec, &e);
  }
  d.dirty.clear();
}

}  // namespace strata
