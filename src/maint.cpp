// Scrub, resilver, device administration, defragmentation and trim.
#include <algorithm>
#include <utility>

#include "volume.hpp"

namespace strata {

// Visits every distinct extent below `b`, metadata before the things it points at.
void Volume::walk_tree(const Bp& b, std::set<u64>& seen, const std::function<void(const Bp&)>& fn) {
  if (b.null() || !seen.insert(b.addr()).second) return;
  fn(b);
  CNodeP n = pool_->load_node(b);
  for (auto& e : n->e) {
    if (!n->leaf) {
      walk_tree(Bp::decode(e.val), seen, fn);
    } else if (n->tree == Tree::kFs) {
      for (auto& x : leaf_pointers(e.key, e.val))
        if (seen.insert(x.addr()).second) fn(x);
    }
  }
}

// Every extent the committed state can reach: pool tree, datasets, accounting trees.
void Volume::for_each_extent(const std::function<void(const Bp&)>& fn) {
  std::set<u64> seen;
  walk_tree(mos_->root(), seen, fn);
  for (auto& [id, d] : sets_) walk_tree(d->tree.root(), seen, fn);
  pool_->walk_acct(fn);
}

ScrubReport Volume::scrub() {
  ScrubReport r;
  mutate([&]() -> i64 {
    commit_locked();
    u64 healed = pool_->stats.healed_columns;
    for_each_extent([&](const Bp& b) {
      r.extents++;
      u32 bad = pool_->check_columns(b);
      r.bad_columns += bad;
      if (!bad) return;
      try {
        pool_->read_stored(b, true);
      } catch (const Error&) {
        r.unrecoverable++;
      }
    });
    r.healed = pool_->stats.healed_columns - healed;
    return 0;
  });
  return r;
}

i64 Volume::resilver() {
  return mutate([&]() -> i64 {
    commit_locked();
    i64 n = 0;
    std::vector<int> slots;
    // A hot spare that is large enough takes over for a missing device.
    for (size_t i = 0; i < pool_->devs.size(); i++)
      for (size_t s = 0; s < pool_->devs.size() && pool_->devs[i].state == Dev::kMissing; s++) {
        Dev& sp = pool_->devs[s];
        if (sp.state != Dev::kSpare || !sp.disk || sp.blocks < pool_->devs[i].blocks) continue;
        pool_->quiesce();
        pool_->replace_device(int(i), int(s));
        commit_locked();
      }
    for (size_t i = 0; i < pool_->devs.size(); i++)
      if (pool_->devs[i].state == Dev::kResilver && pool_->devs[i].disk) slots.push_back(int(i));
    if (slots.empty()) return 0;
    for_each_extent([&](const Bp& b) {
      n++;
      for (int s : slots) pool_->resilver_columns(b, s);
    });
    for (int s : slots) pool_->devs[size_t(s)].state = Dev::kOnline;
    commit_locked();
    return n;
  });
}

i64 Volume::add_device(DiskP d, bool spare) {
  return mutate([&]() -> i64 {
    commit_locked();
    pool_->quiesce();
    int slot = pool_->add_device(d, spare);
    disks_.push_back(d);
    commit_locked();
    return slot;
  });
}

i64 Volume::replace(int slot, int spare) {
  i64 r = mutate([&]() -> i64 {
    int n = int(pool_->devs.size());
    if (slot < 0 || spare < 0 || slot >= n || spare >= n) throw Error(EINVAL, "no such slot");
    commit_locked();
    pool_->quiesce();
    pool_->replace_device(slot, spare);
    commit_locked();
    return 0;
  });
  return r < 0 ? r : resilver();
}

i64 Volume::grow(int slot) {
  return mutate([&]() -> i64 {
    if (slot < 0 || slot >= int(pool_->devs.size())) throw Error(EINVAL, "no such slot");
    commit_locked();
    pool_->quiesce();
    pool_->grow_device(slot);
    commit_locked();
    return i64(pool_->devs[size_t(slot)].blocks);
  });
}

Bp Volume::move_extent(const Bp& b, Memo& memo) {
  auto it = memo.find(b.addr());
  if (it != memo.end()) return it->second.now;
  Bp n = pool_->relocate(b);
  memo[b.addr()] = {b, n};
  return n;
}

// Returns a tree equal to `b` in content whose extents satisfying `move` live elsewhere.
// The memo maps every replaced extent to its one replacement, so sharing is preserved.
Bp Volume::rewrite_tree(const Bp& b, const std::function<bool(const Bp&)>& move, Memo& memo) {
  if (b.null()) return b;
  auto it = memo.find(b.addr());
  if (it != memo.end()) return it->second.now;
  Node n = *pool_->load_node(b);
  bool changed = move(b);
  for (auto& e : n.e) {
    if (!n.leaf) {
      Bp old = Bp::decode(e.val), now = rewrite_tree(old, move, memo);
      if (!now.same(old)) e.val = now.encode(), changed = true;
    } else if (n.tree == Tree::kFs && !leaf_pointers(e.key, e.val).empty()) {
      Extent x = Extent::decode(e.val);
      bool hit = false;
      for (auto& p : x.bps)
        if (move(p) || memo.count(p.addr())) p = move_extent(p, memo), hit = true;
      if (hit) e.val = x.encode(), changed = true;
    }
  }
  Bp out = changed ? pool_->write_node(n, b.birth, false) : b;
  // An unchanged node is remembered too, so a shared subtree is examined once.
  memo[b.addr()] = {b, out};
  return out;
}

void Volume::rewrite_all(const std::function<bool(const Bp&)>& move, bool everything) {
  Memo memo;
  for (auto& [id, d] : sets_) {
    Bp root = rewrite_tree(d->tree.root(), move, memo);
    if (!root.same(d->tree.root())) {
      d->tree.set_root(root);
      save(*d);
    }
  }
  // Every reference to an old extent has been redirected: transfer its count and free it.
  std::vector<std::pair<Bytes, Bytes>> dedup;
  mos_->scan("H", [&](const Bytes& k, const Bytes& v) {
    if (k[0] != 'H') return false;
    Bp b = Bp::decode(v);
    auto it = memo.find(b.addr());
    if (it != memo.end()) dedup.push_back({k, it->second.now.encode()});
    return true;
  });
  for (auto& [k, v] : dedup) mos_->put(k, v);
  for (auto& [addr, m] : memo)
    if (m.now.addr() != addr) pool_->transfer(m.old, m.now);
  if (everything) {
    mos_->own_all();
    pool_->own_accounting();
  }
}

i64 Volume::remove_device(int slot) {
  return mutate([&]() -> i64 {
    auto& devs = pool_->devs;
    if (slot < 0 || slot >= int(devs.size()) || !devs[size_t(slot)].member())
      throw Error(EINVAL, "no such member");
    int members = 0;
    for (auto& d : devs) members += d.member();
    if (members - 1 < pool_->layout.parity + 1)
      throw Error(EINVAL, "too few devices would remain for this layout");
    commit_locked();
    pool_->quiesce();
    u64 used = devs[size_t(slot)].blocks - devs[size_t(slot)].free, room = 0;
    for (size_t i = 0; i < devs.size(); i++)
      if (int(i) != slot && devs[i].member()) room += devs[i].free;
    if (!devs[size_t(slot)].disk) throw Error(EINVAL, "device is missing; replace it instead");
    if (room < 2 * used + pool_->slop()) throw Error(ENOSPC, "remaining devices cannot hold the data");
    auto on_slot = [&](const Bp& b) {
      for (auto& c : b.cols)
        if (c.dev == slot) return true;
      return false;
    };
    pool_->forbid(slot);
    try {
      rewrite_all(on_slot, true);
      commit_locked();  // the data has moved; the slot is now empty
    } catch (...) {
      revert();
      throw;
    }
    for (u64 w : devs[size_t(slot)].live)
      if (w) throw Error(EIO, "device still holds live blocks");
    // Accounting frees from that commit are still charged to the slot; drop it and commit again.
    pool_->mark_removed(slot);
    pool_->forbid(-1);
    commit_locked();
    // Wipe the removed image's label and uberblocks so it can never be mistaken for the pool.
    Bytes zero(kBlock, 0);
    for (u32 i = 0; i < kLogStart; i++) devs[size_t(slot)].disk->write(i, zero);
    devs[size_t(slot)].disk = nullptr;
    return 0;
  });
}

namespace {
// Follows one file's extents and counts the places where a device has to seek.
struct RunTracker {
  std::map<u8, u32> end;
  bool step(const Bp& b) {
    bool jump = false;
    for (auto& c : b.cols) {
      auto it = end.find(c.dev);
      jump |= it != end.end() && it->second != c.blk;
      end[c.dev] = c.blk + b.cblk;
    }
    return jump;
  }
};
}  // namespace

// Counts discontiguities between consecutive records, over all live datasets.
u64 Volume::fragments() {
  auto lock = read_lock();
  u64 n = 0;
  for (auto& [id, d] : sets_) {
    if (d->snapshot) continue;
    u64 ino = 0;
    RunTracker run;
    d->tree.scan({}, [&](const Bytes& k, const Bytes& v) {
      for (auto& b : leaf_pointers(k, v)) {
        u64 i = get_be(k, 0, 8);
        if (i != ino) run = {}, ino = i;
        n += run.step(b);
      }
      return true;
    });
  }
  return n;
}

// Rewrites the data extents of fragmented files in file order. Snapshots and reflinks are
// redirected together with the live file, so nothing that was shared becomes unshared.
i64 Volume::defrag() {
  return mutate([&]() -> i64 {
    commit_locked();
    pool_->quiesce();
    std::set<u64> moving;
    u64 blocks = 0;
    for (auto& [id, d] : sets_) {
      if (d->snapshot) continue;
      std::vector<Bp> file;
      u64 ino = 0;
      auto done = [&] {
        RunTracker run;
        bool broken = false;
        for (auto& b : file) broken |= run.step(b);
        if (broken)
          for (auto& b : file)
            if (moving.insert(b.addr()).second) blocks += b.blocks();
        file.clear();
      };
      d->tree.scan({}, [&](const Bytes& k, const Bytes& v) {
        auto bps = leaf_pointers(k, v);
        if (bps.empty()) return true;
        if (get_be(k, 0, 8) != ino) done(), ino = get_be(k, 0, 8);
        file.insert(file.end(), bps.begin(), bps.end());
        return true;
      });
      done();
    }
    if (moving.empty()) return 0;
    if (pool_->free_blocks() < blocks + pool_->slop() * 2) throw Error(ENOSPC, "not enough free space");
    pool_->rewind_cursors();
    try {  // fragmented free space may not offer a long enough run for every extent
      rewrite_all([&](const Bp& b) { return b.kind == Bp::kData && moving.count(b.addr()); }, false);
      commit_locked();
    } catch (...) {
      revert();
      throw;
    }
    return i64(moving.size());
  });
}

i64 Volume::trim() {
  return mutate([&]() -> i64 {
    commit_locked();
    return i64(pool_->trim());
  });
}

}  // namespace strata
