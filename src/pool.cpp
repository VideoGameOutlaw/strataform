// Pool lifecycle: format, open, uberblocks, commits, intent log, device administration.
#include "pool.hpp"

#include <algorithm>
#include <random>
#include <utility>

#include "aead.hpp"

namespace strata {

namespace {
constexpr u64 kUberMagic = 0x314d524f46415254ull;   // "TRAFORM1"
constexpr u64 kLabelMagic = 0x4c424c4154525453ull;
constexpr u32 kLogMagic = 0x474f4c53;
constexpr u32 kVersion = 1;

std::string_view hash_view(const Hash& h) { return {reinterpret_cast<const char*>(h.data()), 32}; }

Bytes seal_block(Bytes body) {
  if (body.size() > kBlock - 32) throw Error(EOVERFLOW, "configuration does not fit one block");
  body.resize(kBlock - 32, 0);
  Hash h = blake2b256(body);
  body.append(hash_view(h));
  return body;
}
bool open_block(Bytes& b) {
  Hash h = blake2b256(std::string_view(b).substr(0, kBlock - 32));
  if (memcmp(h.data(), b.data() + kBlock - 32, 32) != 0) return false;
  b.resize(kBlock - 32);
  return true;
}
Bytes label_block(u64 pool, u64 dev) {
  Writer w;
  w.fix64(kLabelMagic);
  w.fix64(pool);
  w.fix64(dev);
  return seal_block(std::move(w.out));
}
u64 os_seed() {
  std::random_device rd;
  return u64(rd()) << 32 ^ rd();
}

// One bit per block, run-length coded when that is smaller than the raw 128 bytes.
Bytes encode_ag(const std::vector<u64>& live, u32 first, u32 blocks) {
  auto get = [&](u32 i) { return i < blocks && (live[i / 64] >> (i % 64) & 1); };
  Writer runs;
  runs.byte(1);
  bool cur = false, any = false;
  for (u32 i = 0; i < kAgBlocks;) {
    u32 n = 0;
    while (i + n < kAgBlocks && get(first + i + n) == cur) n++;
    runs.var(n);
    any |= cur;
    cur = !cur;
    i += n;
  }
  if (!any) return {};
  if (runs.out.size() <= 129) return runs.out;
  Writer raw;
  raw.byte(0);
  for (u32 i = 0; i < kAgBlocks; i += 8) {
    u8 v = 0;
    for (u32 j = 0; j < 8; j++) v |= u8(get(first + i + j)) << j;
    raw.byte(v);
  }
  return raw.out;
}
void decode_ag(std::string_view s, std::vector<u64>& live, u32 first, u32 blocks) {
  auto set = [&](u32 i) {
    if (i >= blocks) throw Error(EIO, "space map: block beyond device");
    live[i / 64] |= 1ull << (i % 64);
  };
  Reader r(s);
  if (r.byte() == 0) {
    for (u32 i = 0; i < kAgBlocks; i += 8) {
      u8 v = r.byte();
      for (u32 j = 0; j < 8; j++)
        if (v >> j & 1) set(first + i + j);
    }
    return;
  }
  bool cur = false;
  for (u32 i = 0; i < kAgBlocks; cur = !cur) {
    u64 n = r.var();
    if (n > kAgBlocks - i) throw Error(EIO, "space map: bad run");
    if (cur)
      for (u32 j = 0; j < n; j++) set(first + i + j);
    i += u32(n);
  }
}
}  // namespace

Pool::Pool(const Layout& l, u64 new_guid)
    : layout(l), arc(0), guid(new_guid), node_cap(l.node_cap), max_entries(0),
      space_(this, Tree::kSpace), reft_(this, Tree::kRefs), rng_(new_guid) {}

void Pool::check_layout(const Layout& l, size_t devices, u32 blocks) {
  if (l.parity < 0 || l.parity > kMaxParity || l.max_data < 1 || l.max_data > kMaxData)
    throw Error(EINVAL, "unsupported redundancy layout");
  if (int(devices) < l.parity + 1) throw Error(EINVAL, "not enough devices for this layout");
  if (l.record < kBlock || l.record > kMaxRecord || (l.record & (l.record - 1)))
    throw Error(EINVAL, "record size must be a power of two from 4096 to 1048576");
  if (l.log_blocks < 4 || l.log_blocks > 4096) throw Error(EINVAL, "log size out of range");
  if (l.dedup && !l.passphrase.empty())
    throw Error(EINVAL, "deduplication and encryption cannot be combined");
  if (devices > 32) throw Error(EINVAL, "at most 32 devices");
  if (blocks < kLogStart + 2 * l.log_blocks + 64) throw Error(EINVAL, "device too small for this layout");
}

std::vector<DiskP> Pool::format(std::vector<DiskP> disks, const Layout& l, u64 seed) {
  u32 smallest = UINT32_MAX;
  for (auto& d : disks) smallest = std::min(smallest, d->blocks());
  check_layout(l, disks.size(), smallest);
  Rng rng(seed ? seed : os_seed());
  Pool p(l, rng.next());
  if (!l.passphrase.empty()) {
    Writer w;
    w.fix64(rng.next());
    w.fix64(rng.next());
    p.salt_ = w.out;
    p.key_ = pbkdf2_sha256(l.passphrase, p.salt_, l.kdf_iters, 32);
  }
  for (auto& d : disks) {
    Dev v;
    v.disk = d;
    v.guid = rng.next();
    v.blocks = d->blocks();
    p.devs.push_back(std::move(v));
  }
  Bytes ub = p.encode_config(1, rng.next(), {});
  Bytes zero(kBlock, 0);
  for (auto& d : p.devs) {
    for (u32 i = kRingA; i < kLogStart; i++) d.disk->write(i, zero);
    d.disk->write(0, label_block(p.guid, d.guid));
    d.disk->write(kRingA + 1, ub);
    d.disk->write(kRingB + 1, ub);
    d.disk->flush();
  }
  return disks;
}

Bytes Pool::encode_config(u64 txg, u64 nonce, const Bp& mos) const {
  Writer w;
  w.fix64(kUberMagic);
  w.fix32(kVersion);
  w.fix64(guid);
  w.fix64(txg);
  w.fix64(nonce);
  w.byte(u8(layout.parity));
  w.byte(u8(layout.max_data));
  w.fix32(layout.record);
  w.byte(u8(layout.compress | layout.dedup << 1 | layout.meta_dup << 2));
  w.fix32(layout.log_blocks);
  w.fix32(layout.node_cap);
  w.fix32(layout.kdf_iters);
  w.blob(salt_);
  w.blob(key_.empty() ? Bytes() : blake2b(key_ + "strataform key check", 16));
  w.byte(u8(devs.size()));
  for (auto& d : devs) {
    w.fix64(d.guid);
    // A member that missed this commit must be resilvered if it comes back.
    w.byte(d.state == Dev::kMissing ? u8(Dev::kResilver) : d.state);
    w.fix32(d.blocks);
  }
  mos.encode(w);
  space_.root().encode(w);
  reft_.root().encode(w);
  return seal_block(std::move(w.out));
}

std::vector<Pool::Uber> Pool::scan_ubers(const std::vector<DiskP>& disks) {
  std::vector<Uber> out;
  for (auto& d : disks)
    for (u32 i = kRingA; i < kRingB + kRing && i < d->blocks(); i++) {
      Bytes b(kBlock, 0);
      try {
        d->read(i, 1, b.data());
        if (!open_block(b)) continue;
        Reader r(b);
        if (r.fix64() != kUberMagic || r.fix32() != kVersion) continue;
        Uber u;
        u.guid = r.fix64();
        u.txg = r.fix64();
        u.nonce = r.fix64();
        u.body = b;
        out.push_back(std::move(u));
      } catch (const Error&) {
      }
    }
  std::stable_sort(out.begin(), out.end(), [](const Uber& a, const Uber& b) { return a.txg > b.txg; });
  return out;
}

void Pool::decode_config(const Uber& u, const std::vector<DiskP>& disks) {
  Reader r(u.body);
  r.raw(12);
  guid = r.fix64();
  txg_ = r.fix64();
  nonce_ = r.fix64();
  layout.parity = r.byte();
  layout.max_data = r.byte();
  layout.record = r.fix32();
  u8 f = r.byte();
  layout.compress = f & 1, layout.dedup = f >> 1 & 1, layout.meta_dup = f >> 2 & 1;
  layout.log_blocks = r.fix32();
  layout.node_cap = r.fix32();
  layout.kdf_iters = r.fix32();
  salt_ = r.blob();
  Bytes check = r.blob();
  node_cap = layout.node_cap;
  if (layout.parity > kMaxParity || layout.max_data < 1 || layout.max_data > kMaxData ||
      layout.record < kBlock || layout.record > kMaxRecord || (layout.record & (layout.record - 1)) ||
      layout.log_blocks < 4 || layout.log_blocks > 4096 || layout.node_cap < 1024 ||
      layout.node_cap > kMaxRecord || layout.kdf_iters > 100000000)
    throw Error(EIO, "configuration out of range");
  if (!salt_.empty() && !opt.passphrase.empty()) {
    key_ = pbkdf2_sha256(opt.passphrase, salt_, layout.kdf_iters, 32);
    if (blake2b(key_ + "strataform key check", 16) != check) throw Error(EACCES, "wrong passphrase");
  } else if (!salt_.empty()) {
    throw Error(EACCES, "pool is encrypted: a passphrase is required");
  }
  int n = r.byte(), missing = 0;
  for (int i = 0; i < n; i++) {
    Dev d;
    d.guid = r.fix64();
    d.state = r.byte();
    d.blocks = r.fix32();
    if (d.state < Dev::kOnline || d.state > Dev::kResilver ||
        (d.state != Dev::kRemoved && d.blocks < kLogStart + 2 * layout.log_blocks))
      throw Error(EIO, "configuration out of range");
    for (auto& disk : disks) {
      if (d.state == Dev::kRemoved) break;
      Bytes b(kBlock, 0);
      try {
        disk->read(0, 1, b.data());
      } catch (const Error&) {
        continue;
      }
      bool labelled = open_block(b) && load64(b.data()) == kLabelMagic;
      // A damaged label is survivable: fall back to the image's position on the command line.
      bool match = labelled ? load64(b.data() + 8) == guid && load64(b.data() + 16) == d.guid
                            : disks.size() == size_t(n) && disk == disks[size_t(i)];
      if (!match || disk->blocks() < d.blocks) continue;
      d.disk = disk;
      if (!labelled && !opt.readonly) disk->write(0, label_block(guid, d.guid));
      if (d.state == Dev::kOnline) {
        u64 best = 0;
        for (auto& v : scan_ubers({disk}))
          if (v.guid == guid) best = std::max(best, v.txg);
        if (!opt.max_txg && best + 1 < txg_) d.state = Dev::kResilver;
      }
    }
    if (!d.disk && d.member()) d.state = Dev::kMissing, missing++;
    devs.push_back(std::move(d));
  }
  if (missing > layout.parity && !opt.readonly)
    throw Error(ENXIO, std::to_string(missing) + " devices are missing; this layout tolerates " +
                           std::to_string(layout.parity));
  mos_ = Bp::decode(r);
  space_.set_root(Bp::decode(r));
  reft_.set_root(Bp::decode(r));
}

Pool::Pool(std::vector<DiskP> disks, const OpenOptions& o)
    : opt(o), arc(o.arc_bytes), node_cap(3900), max_entries(o.max_entries),
      space_(this, Tree::kSpace), reft_(this, Tree::kRefs), rng_(o.seed ? o.seed : os_seed()) {
  auto ubers = scan_ubers(disks);
  std::erase_if(ubers, [&](const Uber& u) { return opt.max_txg && u.txg > opt.max_txg; });
  if (ubers.empty()) throw Error(EIO, "no valid uberblock found");
  decode_config(ubers.front(), disks);
  nonce_salt_ = rng_.next() ^ nonce_;
  load_space();
}

void Pool::walk_acct(const std::function<void(const Bp&)>& fn) const {
  for (const Tree* t : {&space_, &reft_}) {
    std::function<void(const Bp&)> walk = [&](const Bp& b) {
      fn(b);
      CNodeP n = const_cast<Pool*>(this)->load_node(b);
      if (!n->leaf)
        for (auto& e : n->e) walk(Bp::decode(e.val));
    };
    if (!t->root().null()) walk(t->root());
  }
}

// Rebuilds the in-memory maps: live blocks from the space tree, plus the blocks of the two
// accounting trees themselves, which are deliberately not recorded in the space tree.
void Pool::load_space() {
  for (auto& d : devs) {
    d.used.assign((d.blocks + 63) / 64, 0);
    d.live.assign((d.blocks + 63) / 64, 0);
  }
  space_.scan({}, [&](const Bytes& k, const Bytes& v) {
    u64 dev = get_be(k, 0, 1), ag = get_be(k, 1, 4);
    if (dev >= devs.size()) throw Error(EIO, "space map: bad device");
    if (devs[dev].member()) decode_ag(v, devs[dev].live, u32(ag) * kAgBlocks, devs[dev].blocks);
    return true;
  });
  u32 reserved = kLogStart + 2 * layout.log_blocks;
  for (auto& d : devs) {
    d.used = d.live;
    for (u32 i = 0; i < std::min(reserved, d.blocks); i++) d.used[i / 64] |= 1ull << (i % 64);
    for (u32 i = d.blocks; i < d.used.size() * 64; i++) d.used[i / 64] |= 1ull << (i % 64);
  }
  walk_acct([&](const Bp& b) {
    for (auto& c : b.cols)
      for (u32 i = c.blk; i < c.blk + b.cblk; i++) {
        if (c.dev >= devs.size() || i >= devs[c.dev].blocks) throw Error(EIO, "bad accounting block");
        devs[c.dev].used[i / 64] |= 1ull << (i % 64);
      }
  });
  for (auto& d : devs) {
    d.free = 0;
    for (u64 w : d.used) d.free += u32(64 - __builtin_popcountll(w));
    d.cursor[0] = reserved;
    d.cursor[1] = reserved + (d.blocks - reserved) / 2;
  }
  refs_.clear();
  reft_.scan({}, [&](const Bytes& k, const Bytes& v) {
    Reader r(v);
    refs_[get_be(k, 0, 1) << 32 | get_be(k, 1, 4)] = u32(r.var());
    return true;
  });
}

// The commit sequence: content is already on its way to the devices. Write the accounting
// trees, wait for everything, then publish the new root in a fresh uberblock slot.
void Pool::finish_commit(const Bp& mos) {
  u64 next = open_txg();
  for (u64 a : refs_dirty_) {
    Bytes k;
    put_be(k, a >> 32, 1);
    put_be(k, a & 0xffffffff, 4);
    auto it = refs_.find(a);
    if (it == refs_.end()) {
      reft_.del(k);
    } else {
      Writer w;
      w.var(it->second);
      reft_.put(k, w.out);
    }
  }
  reft_.flush(next);
  for (auto [dev, ag] : ag_dirty_) {
    Bytes k;
    put_be(k, dev, 1);
    put_be(k, ag, 4);
    Bytes v = devs[dev].member() ? encode_ag(devs[dev].live, ag * kAgBlocks, devs[dev].blocks) : Bytes();
    if (v.empty())
      space_.del(k);
    else
      space_.put(k, v);
  }
  space_.flush(next);
  if (opt.bug != Bug::kNoFlushBeforeUber) flush_all();
  // Mixing in the previous identity keeps epochs distinct even when a test fixes the seed.
  u64 nonce = Rng(rng_.next() ^ nonce_ ^ next * 0x9E3779B97F4A7C15ull).next();
  Bytes ub = encode_config(next, nonce, mos);
  int written = 0;
  for (auto& d : devs) {
    if (!d.usable()) continue;
    u32 slot = u32(next % kRing);
    if (opt.bug == Bug::kInPlaceUber) {
      written += dev_write(d, kRingA, ub);
      continue;
    }
    bool a = dev_write(d, kRingA + slot, ub), b = dev_write(d, kRingB + slot, ub);
    written += a || b;
  }
  if (!written) throw Error(EIO, "no device accepted the uberblock");
  flush_all();
  txg_ = next;
  nonce_ = nonce;
  mos_ = mos;
  log_pos_ = log_seq_ = 0;
  dirty_nodes = 0;
  refs_dirty_.clear();
  ag_dirty_.clear();
  release_freed();
  stats.commits++;
}

// ---------------------------------------------------------------- intent log
bool Pool::log_append(std::string_view payload, bool flush) {
  Bytes body(payload), nonce, tag;
  Writer w;
  w.fix32(kLogMagic);
  w.fix64(nonce_);
  w.fix32(log_seq_);
  w.fix32(u32(body.size()));
  if (!key_.empty()) {
    nonce = next_nonce();
    tag = aead_seal(key_, nonce, w.out, body);
  }
  w.byte(!key_.empty());
  w.raw(nonce);
  w.raw(tag);
  Hash h = blake2b256(w.out + body);
  w.raw(hash_view(h));
  w.raw(body);
  u32 n = u32((w.out.size() + kBlock - 1) / kBlock);
  if (log_pos_ + n > layout.log_blocks) return false;
  w.out.resize(size_t(n) * kBlock, 0);
  u32 at = kLogStart + u32(txg_ & 1) * layout.log_blocks + log_pos_;
  int copies = std::max(2, layout.parity + 1), done = 0;
  for (auto& d : devs)
    if (done < copies && d.state == Dev::kOnline) done += dev_write(d, at, w.out);
  if (done < std::min(copies, layout.parity + 1)) return false;  // fall back to a full commit
  if (flush && opt.bug != Bug::kNoLogFlush) flush_all();
  log_pos_ += n;
  log_seq_++;
  stats.log_writes++;
  return true;
}

// Returns the longest run of intact records that belong to the current uberblock.
std::vector<Bytes> Pool::log_read() {
  std::vector<Bytes> out;
  u32 pos = 0, seq = 0, half = kLogStart + u32(txg_ & 1) * layout.log_blocks;
  while (pos < layout.log_blocks) {
    bool found = false;
    for (auto& d : devs) {
      if (!d.usable() || found) continue;
      try {
        Bytes b(kBlock, 0);
        d.disk->read(half + pos, 1, b.data());
        Reader r(b);
        if (r.fix32() != kLogMagic || r.fix64() != nonce_) continue;
        u32 s = r.fix32(), len = r.fix32();
        if (s != seq && !(opt.bug == Bug::kReorderLog && s > seq)) continue;
        size_t head = 20 + 1 + (key_.empty() ? 0 : 28);
        u64 total = head + 32 + u64(len);
        u32 n = u32((total + kBlock - 1) / kBlock);
        if (n == 0 || n > layout.log_blocks - pos) continue;
        Bytes rec(size_t(n) * kBlock, 0);
        d.disk->read(half + pos, n, rec.data());
        Bytes hdr = rec.substr(0, head), hash = rec.substr(head, 32), body = rec.substr(head + 32, len);
        Hash h = blake2b256(hdr + body);
        if (hash_view(h) != hash && opt.bug != Bug::kSkipChecksum) continue;
        if (!key_.empty() &&
            !aead_open(key_, hdr.substr(21, 12), hdr.substr(0, 20), hdr.substr(33, 16), body))
          continue;
        out.push_back(std::move(body));
        pos += n;
        seq = s + 1;
        found = true;
      } catch (const Error&) {
      }
    }
    if (!found && opt.bug == Bug::kReorderLog && pos + 1 < layout.log_blocks) {
      pos++;
      continue;
    }
    if (!found) break;
  }
  return out;
}

// ---------------------------------------------------------------- administration
int Pool::add_device(DiskP d, bool spare) {
  if (d->blocks() < kLogStart + 2 * layout.log_blocks + 64) throw Error(EINVAL, "device too small");
  size_t slot = 0;
  while (slot < devs.size() && devs[slot].state != Dev::kRemoved) slot++;
  if (slot == devs.size()) {
    if (slot == 32) throw Error(EINVAL, "at most 32 devices");
    devs.emplace_back();
  }
  Dev v;
  v.disk = d;
  v.guid = Rng(rng_.next() ^ nonce_ ^ slot).next();  // unique even under a fixed test seed
  v.blocks = d->blocks();
  v.state = spare ? Dev::kSpare : Dev::kOnline;
  v.used.assign((v.blocks + 63) / 64, 0);
  v.live.assign((v.blocks + 63) / 64, 0);
  u32 reserved = kLogStart + 2 * layout.log_blocks;
  for (u32 i = 0; i < reserved; i++) v.used[i / 64] |= 1ull << (i % 64);
  for (u32 i = v.blocks; i < v.used.size() * 64; i++) v.used[i / 64] |= 1ull << (i % 64);
  v.free = v.blocks - reserved;
  v.cursor[0] = reserved;
  v.cursor[1] = reserved + v.free / 2;
  Bytes zero(kBlock, 0);
  for (u32 i = kRingA; i < kLogStart; i++) d->write(i, zero);
  d->write(0, label_block(guid, v.guid));
  devs[slot] = std::move(v);
  return int(slot);
}

void Pool::replace_device(int slot, int spare) {
  Dev &d = devs.at(size_t(slot)), &s = devs.at(size_t(spare));
  if (s.state != Dev::kSpare || !s.disk) throw Error(EINVAL, "not a spare");
  if (!d.member()) throw Error(EINVAL, "slot is not a member");
  if (s.blocks < d.blocks) throw Error(ENOSPC, "spare is smaller than the device it replaces");
  d.disk = s.disk;
  d.guid = s.guid;
  d.state = Dev::kResilver;
  d.bad_columns = d.io_errors = 0;
  s = Dev{};
  s.state = Dev::kRemoved;
}

void Pool::grow_device(int slot) {
  Dev& d = devs.at(size_t(slot));
  if (!d.usable()) throw Error(EINVAL, "device is not online");
  u32 old = d.blocks, now = d.disk->blocks();
  if (now < old) throw Error(EINVAL, "devices cannot shrink");
  d.used.resize((now + 63) / 64, 0);
  d.live.resize((now + 63) / 64, 0);
  for (u32 i = old; i < d.used.size() * 64; i++) {
    if (i < now)
      d.used[i / 64] &= ~(1ull << (i % 64));
    else
      d.used[i / 64] |= 1ull << (i % 64);
  }
  d.free += now - old;
  d.blocks = now;
}

void Pool::detach(int slot) {
  Dev& d = devs.at(size_t(slot));
  if (!d.member()) throw Error(EINVAL, "slot is not a member");
  d.disk = nullptr;
  d.state = Dev::kMissing;
}

void Pool::mark_removed(int slot) {
  Dev& d = devs.at(size_t(slot));
  for (u32 ag = 0; ag * kAgBlocks < d.blocks; ag++) ag_dirty_.insert({u8(slot), ag});
  d.state = Dev::kRemoved;
}

}  // namespace strata
