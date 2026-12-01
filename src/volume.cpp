// Mounting, transaction groups, the intent log, datasets and transactions.
#include "volume.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <exception>
#include <utility>

namespace strata {

Bytes fs_key(u64 ino, u8 type, std::string_view rest) {
  Bytes k;
  put_be(k, ino, 8);
  k.push_back(char(type));
  k.append(rest);
  return k;
}
Bytes fs_key(u64 ino, u8 type, u64 n) {
  Bytes k = fs_key(ino, type);
  put_be(k, n, 8);
  return k;
}

Bytes Inode::encode() const {
  Writer w;
  w.var(mode);
  for (u64 v : {nlink, size, parent, next_cookie, mtime, ctime}) w.var(v);
  return w.out;
}
Inode Inode::decode(std::string_view s) {
  Reader r(s);
  Inode n;
  n.mode = u32(r.var());
  for (u64* v : {&n.nlink, &n.size, &n.parent, &n.next_cookie, &n.mtime, &n.ctime}) *v = r.var();
  return n;
}

Bytes Extent::encode() const {
  Writer w;
  w.byte(in_leaf ? 0 : more ? 2 : 1);
  if (in_leaf) {
    w.raw(data);
  } else {
    w.var(bps.size());
    for (auto& b : bps) b.encode(w);
  }
  return w.out;
}
Extent Extent::decode(std::string_view s) {
  Reader r(s);
  Extent e;
  u8 type = r.byte();
  if (type > 2) throw Error(EIO, "extent: bad type");
  e.in_leaf = type == 0, e.more = type == 2;
  if (e.in_leaf) {
    e.data = Bytes(r.raw(r.left()));
  } else {
    u64 n = r.var();
    if (n > 1024) throw Error(EIO, "extent: too many pieces");
    for (u64 i = 0; i < n; i++) e.bps.push_back(Bp::decode(r));
  }
  return e;
}

std::vector<Bp> leaf_pointers(std::string_view key, std::string_view val) {
  if (key.size() < 9 || u8(key[8]) != kRecExtent || val.empty() || val[0] == 0) return {};
  return Extent::decode(val).bps;
}

Bytes Dataset::encode() const {
  Writer w;
  w.blob(name);
  w.byte(u8(snapshot | hidden << 1));
  for (u64 v : {guid, origin, created, next_ino, quota_bytes, quota_inodes, used_bytes, inodes}) w.var(v);
  tree.root().encode(w);
  return w.out;
}
std::unique_ptr<Dataset> Dataset::decode(Pool* p, u64 id, std::string_view s) {
  Reader r(s);
  auto d = std::make_unique<Dataset>(p);
  d->id = id;
  d->name = r.blob();
  u8 f = r.byte();
  d->snapshot = f & 1, d->hidden = f >> 1 & 1;
  for (u64* v : {&d->guid, &d->origin, &d->created, &d->next_ino, &d->quota_bytes, &d->quota_inodes,
                 &d->used_bytes, &d->inodes})
    *v = r.var();
  d->tree.set_root(Bp::decode(r));
  return d;
}

void Op::encode(Writer& w) const {
  w.byte(code);
  for (u64 v : {ds, a, b, off, len, aux, time}) w.var(v);
  w.blob(s);
  w.blob(t);
}
Op Op::decode(Reader& r) {
  Op o;
  o.code = r.byte();
  if (!o.code || o.code >= kLast) throw Error(EIO, "log: bad operation");
  for (u64* v : {&o.ds, &o.a, &o.b, &o.off, &o.len, &o.aux, &o.time}) *v = r.var();
  o.s = r.blob();
  o.t = r.blob();
  return o;
}

namespace {
Bytes ds_key(u64 id) {
  Bytes k = "D";
  put_be(k, id, 8);
  return k;
}
}  // namespace

Volume::Volume(std::vector<DiskP> disks, const OpenOptions& o) : disks_(std::move(disks)), opt_(o) {
  clock = [] {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
                   .count());
  };
  load();
  if (opt_.bug != Bug::kSkipLogReplay) replay();  // read-only mounts replay in memory only
  if (!opt_.readonly) {
    purge_orphans();
    if (mos_->dirty() || !pending_.empty() || pool_->dirty_nodes) commit_locked();
  }
  if (opt_.prefetch) prefetcher_ = std::thread([this] { prefetch_loop(); });
}

Volume::~Volume() {
  if (prefetcher_.joinable()) {
    {
      std::lock_guard lock(pf_mu_);
      pf_stop_ = true;
    }
    pf_cv_.notify_all();
    prefetcher_.join();
  }
  if (!abandoned_ && !opt_.readonly && !poisoned_) {
    try {
      handles_.clear();
      for (auto& [id, d] : sets_) d->open_count.clear();
      purge_orphans();
      commit_locked();
    } catch (const Error&) {
      // Nothing more can be done in a destructor; the previous commit and log remain valid.
    }
  }
}

void Volume::abandon() { abandoned_ = true; }

// Reads the committed state of the pool into memory, discarding anything newer.
void Volume::load() {
  auto fresh = std::make_unique<Pool>(disks_, opt_);  // may throw: nothing is lost yet
  sets_.clear();
  mos_.reset();
  pool_ = std::move(fresh);
  mos_ = std::make_unique<Tree>(pool_.get(), Tree::kMos, pool_->mos_root());
  next_ds_ = 1;
  mos_->scan("D", [&](const Bytes& k, const Bytes& v) {
    if (k[0] != 'D') return false;
    u64 id = get_be(k, 1, 8);
    sets_[id] = Dataset::decode(pool_.get(), id, v);
    next_ds_ = std::max(next_ds_, id + 1);
    return true;
  });
  if (auto n = mos_->get("N")) next_ds_ = std::max(next_ds_, get_be(*n, 0, 8));
  pool_->on_free_dedup = [this](const Bp& b) {
    Bytes k = "H";
    k.append(reinterpret_cast<const char*>(b.hash.data()), 32);
    mos_->del(k);
  };
  dirty_bytes_ = 0;
  if (sets_.empty() && !opt_.readonly) {
    Dataset& d = new_dataset("main", false);
    Inode root;
    root.mode = kDir | 0755;
    root.nlink = 2;
    root.parent = 1;
    d.inodes = 1;
    d.tree.put(fs_key(1, kRecInode), root.encode());
    commit_locked();
  }
}

// Re-executes the intent log on top of the last committed state. Execution is deterministic,
// so the result is exactly the state after some prefix of the original operations.
void Volume::replay() {
  auto records = pool_->log_read();
  replaying_ = true;
  for (auto& rec : records) {
    Reader r(rec);
    while (r.left()) {
      Bytes group = r.blob();
      Reader g(group);
      while (g.left()) {
        Op op = Op::decode(g);
        try {
          exec(op);
        } catch (const Error& e) {
          if (e.code == EIO || e.code == ENOSPC) throw;
        }
        pool_->stats.replayed++;
      }
    }
  }
  replaying_ = false;
  if (!records.empty() && !opt_.readonly) commit_locked();
}

void Volume::purge_orphans() {
  for (auto& [id, d] : sets_) {
    if (d->snapshot) continue;
    std::vector<u64> dead;
    d->tree.scan(fs_key(0, kRecOrphan), [&](const Bytes& k, const Bytes&) {
      if (get_be(k, 0, 8) != 0) return false;
      u64 ino = get_be(k, 9, 8);
      if (!d->open_count.count(ino)) dead.push_back(ino);
      return true;
    });
    for (u64 ino : dead) reap(*d, ino);
  }
}

void Volume::save(Dataset& d) {
  mos_->put(ds_key(d.id), d.encode());
  d.changed = false;
}

// One transaction group: delayed data, then trees bottom-up, then the pool's accounting.
void Volume::commit_locked() {
  try {
    u64 birth = pool_->open_txg();
    for (auto& [id, d] : sets_) flush_data(*d);
    for (auto& [id, d] : sets_) {
      if (!d->tree.dirty() && !d->changed) continue;
      d->tree.flush(birth);
      save(*d);
    }
    Bytes n;
    put_be(n, next_ds_, 8);
    if (mos_->get("N") != n) mos_->put("N", n);
    Bp root = mos_->flush(birth);
    pool_->finish_commit(root);
  } catch (...) {
    poisoned_ = true;  // memory and disk disagree: only the committed state can be trusted
    throw;
  }
  pending_.clear();
  logged_ = pending_bytes_ = dirty_bytes_ = 0;
}

void Volume::check_writable() const {
  if (opt_.readonly) throw Error(EROFS, "volume is read-only");
  if (poisoned_) throw Error(EROFS, "volume is suspended after a write failure; reopen it");
}

void Volume::throttle() {
  if (in_tx_ || replaying_) return;
  if (pending_bytes_ > opt_.dirty_limit || dirty_bytes_ > opt_.dirty_limit ||
      pool_->dirty_nodes > 2 * (opt_.dirty_limit / kBlock))
    commit_locked();
}

// Admission control: an operation is only accepted if its worst case can be committed.
bool Volume::admit(u64 bytes, bool freeing) {
  if (replaying_ || pool_->fits(dirty_bytes_ + bytes)) return true;
  if (!in_tx_) {
    commit_locked();
    if (pool_->fits(bytes)) return true;
  }
  return freeing && pool_->free_blocks() > pool_->slop() / 2 + 2 * pool_->dirty_nodes;
}

std::shared_lock<std::shared_mutex> Volume::read_lock() const {
  std::shared_lock lock(mu_, std::defer_lock);
  if (!owner()) lock.lock();
  return lock;
}

i64 Volume::run(Op op) {
  bool freeing = op.code == Op::kUnlink || op.code == Op::kReap || op.code == Op::kTruncate ||
                 op.code == Op::kPunch || op.code == Op::kDelXattr;
  u64 rs = pool_->layout.record;
  u64 bytes = op.code == Op::kWriteData ? op.s.size() + 2 * rs
              : op.code == Op::kTruncate || op.code == Op::kPunch ? 2 * rs : 0;
  if (!admit(bytes, freeing)) throw Error(ENOSPC, "no space left in pool");
  if (!op.time) op.time = clock();
  i64 r = exec(op);
  Writer w;
  op.encode(w);
  if (in_tx_) {
    tx_.raw(w.out);
  } else {
    pending_bytes_ += w.out.size();
    pending_.push_back(std::move(w.out));
  }
  return r;
}

i64 Volume::exec(const Op& op) {
  Dataset& d = writable(op.ds);
  try {
    switch (op.code) {
      case Op::kCreate: return do_create(d, op);
      case Op::kLink: return do_link(d, op);
      case Op::kUnlink: return do_unlink(d, op);
      case Op::kRename: return do_rename(d, op);
      case Op::kWriteData: return do_write(d, op);
      case Op::kTruncate: return do_truncate(d, op.a, op.len, op.time);
      case Op::kPunch: return do_punch(d, op);
      case Op::kCloneRange: return do_clone_range(d, op);
      case Op::kReap: reap(d, op.a); return 0;
      case Op::kQuota:
        d.quota_bytes = op.a, d.quota_inodes = op.b, d.changed = true;
        return 0;
      case Op::kChmod: {
        Inode n = inode(d, op.a);
        n.mode = (n.mode & kTypeMask) | (u32(op.aux) & 07777);
        n.ctime = op.time;
        put_inode(d, op.a, n);
        return 0;
      }
      case Op::kSetXattr:
      case Op::kDelXattr: {
        Bytes k = fs_key(op.a, kRecXattr, op.s);
        bool exists = d.tree.get(k).has_value();
        inode(d, op.a);
        if (op.code == Op::kDelXattr) {
          if (!exists) throw Error(ENODATA, "no such attribute");
          d.tree.del(k);
          return 0;
        }
        if (op.aux == 1 && exists) throw Error(EEXIST, "attribute exists");
        if (op.aux == 2 && !exists) throw Error(ENODATA, "no such attribute");
        d.tree.put(k, op.t);
        return 0;
      }
    }
  } catch (const Error& e) {
    if (e.code == EIO || (e.code == ENOSPC && !replaying_)) poisoned_ = true;
    throw;
  }
  throw Error(EINVAL, "unknown operation");
}

// Everything executed so far becomes durable: either through the log or by a full commit.
i64 Volume::fsync(i64 fd) {
  return guard([&]() -> i64 {
    handle(fd);
    std::unique_lock lock(mu_, std::defer_lock);
    if (owner()) throw Error(EINVAL, "fsync inside a transaction");
    lock.lock();
    if (opt_.readonly) return 0;
    check_writable();
    if (logged_ == pending_.size()) return 0;
    Writer w;
    if (opt_.bug == Bug::kTornTransaction) {
      // Planted defect: every operation of a group gets its own record.
      for (size_t i = logged_; i < pending_.size(); i++) {
        Reader g(pending_[i]);
        while (g.left()) {
          Writer one, rec;
          Op::decode(g).encode(one);
          rec.blob(one.out);
          if (!pool_->log_append(rec.out)) {
            commit_locked();
            return 0;
          }
        }
      }
    } else if (opt_.bug == Bug::kReorderLog) {
      // Planted defect: several records in flight at once, replayed even if one is missing.
      for (size_t i = logged_; i < pending_.size(); i++) {
        Writer rec;
        rec.blob(pending_[i]);
        if (!pool_->log_append(rec.out, i + 1 == pending_.size())) {
          commit_locked();
          return 0;
        }
      }
    } else {
      for (size_t i = logged_; i < pending_.size(); i++) w.blob(pending_[i]);
      if (w.out.size() > size_t(pool_->layout.log_blocks) * kBlock / 2 || !pool_->log_append(w.out)) {
        commit_locked();
        return 0;
      }
    }
    logged_ = pending_.size();
    return 0;
  });
}

i64 Volume::sync() {
  return mutate([&]() -> i64 {
    if (in_tx_) throw Error(EINVAL, "sync inside a transaction");
    commit_locked();
    return 0;
  });
}

// After load(): recounts open descriptors. Those opened on inodes at or above `first_new` refer
// to files that no longer exist, and their numbers will be handed out again, so they are closed.
void Volume::restore_handles(const std::map<u64, u64>& first_new) {
  std::lock_guard l(handle_mu_);
  std::erase_if(handles_, [&](auto& h) {
    auto it = first_new.find(h.second->ds);
    return it == first_new.end() || !sets_.count(h.second->ds) || h.second->ino >= it->second;
  });
  for (auto& [fd, h] : handles_) sets_[h->ds]->open_count[h->ino]++;
}

// Abandons a multi-step change that failed part way. The caller committed before it began, so
// the state on disk is the state before the change.
void Volume::revert() {
  poisoned_ = true;  // until the reload has succeeded
  std::map<u64, u64> first_new;
  for (auto& [id, d] : sets_) first_new[id] = UINT64_MAX;  // every existing file survives
  pool_->quiesce();
  load();
  restore_handles(first_new);
  poisoned_ = false;
}

i64 Volume::transact(const std::function<bool()>& fn) {
  return guard([&]() -> i64 {
    if (owner()) throw Error(EINVAL, "transactions do not nest");
    std::unique_lock lock(mu_);
    check_writable();
    if (!pool_->fits(dirty_bytes_)) commit_locked();
    std::map<u64, u64> first_new;  // inode numbers from here on belong to this transaction
    for (auto& [id, d] : sets_) first_new[id] = d->next_ino;
    in_tx_ = true;
    tx_owner_ = std::this_thread::get_id();
    tx_ = {};
    bool ok = false;
    std::exception_ptr thrown;
    try {
      ok = fn();
    } catch (...) {
      thrown = std::current_exception();
    }
    in_tx_ = false;
    tx_owner_ = std::thread::id{};
    if (ok && !poisoned_) {
      if (!tx_.out.empty()) {
        pending_bytes_ += tx_.out.size();
        pending_.push_back(std::move(tx_.out));
      }
      throttle();
      return 0;
    }
    // Undo: return to the committed state and re-execute every group that came before.
    auto keep = std::move(pending_);
    poisoned_ = true;  // until the way back has succeeded
    pool_->quiesce();
    load();
    restore_handles(first_new);
    replaying_ = true;
    for (auto& g : keep) {
      Reader r(g);
      while (r.left()) exec(Op::decode(r));
    }
    replaying_ = false;
    pending_.clear();
    purge_orphans();  // a descriptor closed inside the transaction stays closed
    commit_locked();
    poisoned_ = false;
    if (thrown) std::rethrow_exception(thrown);
    throw Error(ECANCELED, "transaction rolled back");
  });
}

// ---------------------------------------------------------------- datasets
Dataset* Volume::find(const Bytes& name) {
  for (auto& [id, d] : sets_)
    if (d->name == name && !d->hidden) return d.get();
  return nullptr;
}
Dataset& Volume::dataset(const Bytes& name) {
  if (Dataset* d = find(name)) return *d;
  throw Error(ENOENT, "no dataset named " + name);
}
Dataset& Volume::dataset(u64 id) {
  auto it = sets_.find(id);
  if (it == sets_.end()) throw Error(ESTALE, "dataset is gone");
  return *it->second;
}
Dataset& Volume::writable(u64 id) {
  Dataset& d = dataset(id);
  if (d.snapshot) throw Error(EROFS, "snapshots are read-only");
  return d;
}

Dataset& Volume::new_dataset(const Bytes& name, bool snapshot) {
  auto d = std::make_unique<Dataset>(pool_.get());
  d->id = next_ds_++;
  d->name = name;
  d->snapshot = snapshot;
  Writer w;
  w.fix64(pool_->guid);
  w.fix64(d->id);
  w.fix64(pool_->open_txg());
  d->guid = load64(blake2b(w.out, 8).data());
  d->created = pool_->open_txg();
  d->changed = true;
  auto& ref = *d;
  sets_[ref.id] = std::move(d);
  return ref;
}

namespace {
void check_name(const Bytes& n) {
  if (n.empty() || n.size() > 200) throw Error(EINVAL, "bad dataset name");
  for (char c : n)
    if (!isalnum(u8(c)) && !strchr("-_.", c)) throw Error(EINVAL, "bad dataset name");
}
}  // namespace

i64 Volume::snapshot(const Bytes& ds, const Bytes& name) {
  return mutate([&]() -> i64 {
    if (in_tx_) throw Error(EINVAL, "snapshot inside a transaction");
    Dataset& d = dataset(ds);
    if (d.snapshot) throw Error(EROFS, "cannot snapshot a snapshot");
    check_name(name);
    if (find(ds + "@" + name)) throw Error(EEXIST, "snapshot exists");
    if (!admit(0, false)) throw Error(ENOSPC, "no space left in pool");
    commit_locked();
    Dataset& s = new_dataset(ds + "@" + name, true);
    s.origin = d.id;
    s.next_ino = d.next_ino, s.used_bytes = d.used_bytes, s.inodes = d.inodes;
    s.tree.set_root(d.tree.root());
    pool_->ref(s.tree.root());
    commit_locked();
    return 0;
  });
}

i64 Volume::clone(const Bytes& snap, const Bytes& name) {
  return mutate([&]() -> i64 {
    if (in_tx_) throw Error(EINVAL, "clone inside a transaction");
    Dataset& s = dataset(snap);
    if (!s.snapshot) throw Error(EINVAL, "only snapshots can be cloned");
    check_name(name);
    if (find(name)) throw Error(EEXIST, "dataset exists");
    if (!admit(0, false)) throw Error(ENOSPC, "no space left in pool");
    commit_locked();
    try {
      Dataset& c = new_dataset(name, false);
      c.origin = s.id;
      c.next_ino = s.next_ino, c.used_bytes = s.used_bytes, c.inodes = s.inodes;
      c.tree.set_root(s.tree.root());
      pool_->ref(c.tree.root());
      purge_orphans();
      commit_locked();
    } catch (...) {
      revert();
      throw;
    }
    return 0;
  });
}

// Drops one reference to a subtree; children are visited only when the last one goes.
void Volume::drop_tree(const Bp& b) {
  if (b.null()) return;
  if (pool_->refs(b) == 1) {
    CNodeP n = pool_->load_node(b);
    for (auto& e : n->e) {
      if (!n->leaf) {
        drop_tree(Bp::decode(e.val));
      } else {
        for (auto& x : leaf_pointers(e.key, e.val)) pool_->unref(x);
      }
    }
  }
  pool_->unref(b);
}

i64 Volume::destroy(const Bytes& name) {
  return mutate([&]() -> i64 {
    if (in_tx_) throw Error(EINVAL, "destroy inside a transaction");
    Dataset& d = dataset(name);
    if (name == "main") throw Error(EBUSY, "the main dataset cannot be destroyed");
    if (!d.open_count.empty()) throw Error(EBUSY, "dataset has open files");
    commit_locked();
    u64 id = d.id;
    try {  // an unreadable node must not leave the tree half released
      drop_tree(d.tree.root());
      mos_->del(ds_key(id));
      sets_.erase(id);
      commit_locked();
    } catch (...) {
      revert();
      throw;
    }
    return 0;
  });
}

i64 Volume::set_quota(const Bytes& ds, u64 bytes, u64 inodes) {
  return mutate([&]() -> i64 {
    Op op;
    op.code = Op::kQuota;
    op.ds = dataset(ds).id;
    op.a = bytes, op.b = inodes;
    return run(op);
  });
}

std::vector<Bytes> Volume::list() {
  auto lock = read_lock();
  std::vector<Bytes> out;
  for (auto& [id, d] : sets_)
    if (!d->hidden) out.push_back(d->name);
  return out;
}

}  // namespace strata
