// Space: allocation groups, reference counts and deferred frees.
#include <algorithm>

#include "pool.hpp"

namespace strata {

namespace {
bool bit(const std::vector<u64>& v, u32 i) { return v[i / 64] >> (i % 64) & 1; }
void set_bit(std::vector<u64>& v, u32 i) { v[i / 64] |= 1ull << (i % 64); }
void clear_bit(std::vector<u64>& v, u32 i) { v[i / 64] &= ~(1ull << (i % 64)); }
}  // namespace

std::vector<bool> Pool::allocatable() const {
  std::vector<bool> ok;
  for (size_t i = 0; i < devs.size(); i++) ok.push_back(devs[i].member() && int(i) != forbidden_);
  return ok;
}

// First fit from a roving cursor. Metadata (zone 1) starts searching half way through the
// device, so it clusters in different allocation groups from file data (zone 0).
bool Pool::find_run(Dev& d, u32 n, int zone, u32& out) {
  if (d.free < n) return false;
  u32 start = d.cursor[zone];
  auto search = [&](u32 from, u32 to) {
    u32 run = 0;
    for (u32 i = from; i < to; i++) {
      if (run == 0 && i % 64 == 0 && d.used[i / 64] == ~0ull) {
        i += 63;
        continue;
      }
      run = bit(d.used, i) ? 0 : run + 1;
      if (run == n) {
        out = i + 1 - n;
        return true;
      }
    }
    return false;
  };
  if (start < d.blocks && search(start, d.blocks)) return true;
  return search(0, std::min(d.blocks, start + n));
}

void Pool::mark(u8 dev, u32 blk, u32 n, bool acct) {
  Dev& d = devs[dev];
  for (u32 i = blk; i < blk + n; i++) {
    if (bit(d.used, i)) throw Error(EIO, "allocator: block allocated twice");
    set_bit(d.used, i);
    d.trim.erase(i);
    if (!acct) set_bit(d.live, i), ag_dirty_.insert({dev, i / kAgBlocks});
  }
  d.free -= n;
}

// Places k + p runs on distinct devices, preferring the devices with most free space.
// `may_share` lets duplicated metadata on a single-device pool use the same device twice.
bool Pool::alloc(int k, int p, u32 cblk, u8 kind, bool may_share, std::vector<Col>& out) {
  bool acct = kind == Bp::kAcct;
  std::vector<int> order;
  auto ok = allocatable();
  for (size_t i = 0; i < devs.size(); i++)
    if (ok[i] && devs[i].free >= cblk) order.push_back(int(i));
  std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
    const Dev &x = devs[size_t(a)], &y = devs[size_t(b)];
    if (x.usable() != y.usable()) return x.usable();
    return x.free > y.free;
  });
  int zone = kind == Bp::kData ? 0 : 1;
  out.clear();
  for (int pass = 0; pass < (may_share ? 4 : 1) && int(out.size()) < k + p; pass++)
    for (int i : order) {
      if (int(out.size()) == k + p) break;
      Dev& d = devs[size_t(i)];
      u32 at;
      if (!find_run(d, cblk, zone, at)) continue;
      mark(u8(i), at, cblk, acct);
      d.cursor[zone] = at + cblk;
      out.push_back({u8(i), at, 0});
    }
  if (int(out.size()) == k + p) return true;
  for (auto& c : out) {  // undo the partial placement
    Dev& d = devs[c.dev];
    for (u32 i = c.blk; i < c.blk + cblk; i++) {
      clear_bit(d.used, i);
      if (!acct) clear_bit(d.live, i);
    }
    d.free += cblk;
  }
  out.clear();
  return false;
}

// Blocks freed by the open transaction group stay reserved until that group is durable,
// so the previous uberblock always points at intact blocks.
void Pool::free_extent(const Bp& b, bool acct) {
  for (auto& c : b.cols) {
    Dev& d = devs.at(c.dev);
    if (u64(c.blk) + b.cblk > d.blocks) throw Error(EIO, "allocator: extent beyond device");
    for (u32 i = c.blk; i < c.blk + b.cblk; i++) {
      if (!bit(d.used, i) || (!acct && !bit(d.live, i)))
        throw Error(EIO, "allocator: freeing a free block");
      if (!acct) clear_bit(d.live, i), ag_dirty_.insert({c.dev, i / kAgBlocks});
    }
    if (opt.bug == Bug::kReuseFreed && !acct) {
      for (u32 i = c.blk; i < c.blk + b.cblk; i++) clear_bit(d.used, i);
      d.free += b.cblk;
      d.cursor[0] = d.cursor[1] = c.blk;
      continue;
    }
    freed_.push_back({open_txg(), c.dev, c.blk, b.cblk});
  }
}

// Frees become reusable once their group is committed and no reader pinned before it remains.
void Pool::release_freed() {
  u64 oldest = UINT64_MAX;
  {
    std::lock_guard lock(pin_mu_);
    if (!pins_.empty()) oldest = *pins_.begin();
  }
  std::erase_if(freed_, [&](const Freed& f) {
    if (f.txg > txg_ || f.txg >= oldest) return false;
    Dev& d = devs[f.dev];
    if (d.state == Dev::kRemoved) return true;
    for (u32 i = f.blk; i < f.blk + f.n; i++) clear_bit(d.used, i), d.trim.insert(i);
    d.free += f.n;
    return true;
  });
}

u64 Pool::pin() {
  std::lock_guard lock(pin_mu_);
  pins_.insert(open_txg());
  return open_txg();
}

void Pool::unpin(u64 token) {
  std::lock_guard lock(pin_mu_);
  pins_.erase(pins_.find(token));
  pin_cv_.notify_all();
}

void Pool::quiesce() {
  std::unique_lock lock(pin_mu_);
  pin_cv_.wait(lock, [&] { return pins_.empty(); });
}

u64 Pool::trim() {
  u64 n = 0;
  for (auto& d : devs) {
    if (!d.usable()) continue;
    for (auto it = d.trim.begin(); it != d.trim.end();) {
      u32 start = *it, end = start;
      while (it != d.trim.end() && *it == end) end++, ++it;
      d.disk->trim(start, end - start);
      n += end - start;
    }
    d.trim.clear();
  }
  return n;
}

u32 Pool::refs(const Bp& b) const {
  auto it = refs_.find(b.addr());
  return it == refs_.end() ? 1 : it->second;
}

void Pool::ref(const Bp& b) {
  refs_[b.addr()] = refs(b) + 1;
  refs_dirty_.insert(b.addr());
}

void Pool::unref(const Bp& b) {
  u32 n = refs(b);
  if (n == 1) {
    if ((b.flags & Bp::kDedup) && on_free_dedup) on_free_dedup(b);
    free_extent(b, false);
    return;
  }
  if (n == 2)
    refs_.erase(b.addr());
  else
    refs_[b.addr()] = n - 1;
  refs_dirty_.insert(b.addr());
}

// A tree made a private copy of `n`. If the original is shared it keeps its children, so the
// copy must hold references of its own; otherwise the children simply change parents.
void Pool::release_for_cow(const Bp& b, const Node& n) {
  if (b.kind == Bp::kAcct) {
    free_extent(b, true);
    return;
  }
  if (refs(b) > 1)
    for (auto& x : n.e) {
      if (!n.leaf)
        ref(Bp::decode(x.val));
      else if (n.tree == Tree::kFs)
        for (auto& c : leaf_pointers(x.key, x.val)) ref(c);
    }
  unref(b);
}

void Pool::transfer(const Bp& old, const Bp& now) {
  auto it = refs_.find(old.addr());
  if (it != refs_.end()) {
    refs_[now.addr()] = it->second;
    refs_.erase(old.addr());
    refs_dirty_.insert(old.addr());
    refs_dirty_.insert(now.addr());
  }
  free_extent(old, false);
}

// Points the data cursor of every device at its longest run of free blocks, and metadata at
// the middle of that run so that it does not interleave.
void Pool::rewind_cursors() {
  for (auto& d : devs) {
    u32 best = 0, run = 0;
    for (u32 i = 0; i < d.blocks; i++) {
      run = bit(d.used, i) ? 0 : run + 1;
      if (run > best) best = run, d.cursor[0] = i + 1 - run;
    }
    d.cursor[1] = d.cursor[0] + best / 2;
  }
}

u64 Pool::free_blocks() const {
  u64 n = 0;
  for (auto& d : devs)
    if (d.member()) n += d.free;
  return n;
}

u64 Pool::total_blocks() const {
  u64 n = 0;
  for (auto& d : devs)
    if (d.member()) n += d.blocks;
  return n;
}

u64 Pool::slop() const { return std::max<u64>(64, total_blocks() / 32); }

// Would `data_bytes` of new file data plus all pending metadata fit, worst case?
bool Pool::fits(u64 data_bytes) const {
  u64 members = 0;
  for (auto& d : devs) members += d.member();
  u64 copies = u64(layout.parity) + 1;
  u64 meta = layout.parity == 0 && layout.meta_dup ? 2 : copies;
  u64 k = layout.parity ? 1 : std::max<u64>(1, members);
  u64 data = data_bytes / kBlock * (layout.parity ? copies : 1) + (data_bytes ? k * copies : 0);
  return free_blocks() >= data + dirty_nodes * meta + slop();
}

}  // namespace strata
