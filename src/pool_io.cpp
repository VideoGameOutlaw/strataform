// Block I/O: striping, checksums, encryption, reconstruction and self-healing.
#include <algorithm>
#include <utility>

#include "aead.hpp"
#include "lz.hpp"
#include "pool.hpp"
#include "rs.hpp"

namespace strata {

// Equal stored bytes may be one kind of block today and another tomorrow (a file can hold what a
// node or a compressed block looks like), so everything that shapes the decoded form takes part.
u64 Pool::cache_key(const Bp& b) {
  u64 form = u64(b.kind) << 40 | u64(b.flags & ~Bp::kDedup) << 32 | b.len;
  return load64(b.hash.data()) ^ (b.addr() * 0x9E3779B97F4A7C15ull) ^ Rng(form).next();
}

Bytes Pool::next_nonce() {
  if (nonce_ctr_ == UINT32_MAX) nonce_salt_ = rng_.next(), nonce_ctr_ = 0;
  Writer w;
  w.fix64(nonce_salt_);
  w.fix32(nonce_ctr_++);
  return w.out;
}

bool Pool::dev_write(Dev& d, u32 at, std::string_view data) {
  if (!d.usable()) return false;
  try {
    d.disk->write(at, data);
    return true;
  } catch (const Error&) {
    std::lock_guard lock(err_mu_);
    d.io_errors++;
    return false;
  }
}

void Pool::flush_all() {
  for (auto& d : devs)
    if (d.usable()) {
      try {
        d.disk->flush();
      } catch (const Error&) {
        d.io_errors++;  // a device that cannot flush can no longer be trusted
        d.state = Dev::kMissing;
      }
    }
  int missing = 0;
  for (auto& d : devs) missing += d.state == Dev::kMissing;
  if (missing > layout.parity) throw Error(EIO, "too many devices failed to flush");
}

namespace {
std::vector<Bytes> split_columns(std::string_view stored, int k, u32 cblk) {
  std::vector<Bytes> cols;
  size_t w = size_t(cblk) * kBlock;
  for (int i = 0; i < k; i++) {
    size_t at = std::min(stored.size(), size_t(i) * w);
    Bytes c(stored.substr(at, w));
    c.resize(w, 0);
    cols.push_back(std::move(c));
  }
  return cols;
}
Bytes aad_of(const Bp& b) {
  Writer w;
  w.byte(b.kind);
  w.byte(b.flags & ~Bp::kDedup);
  w.fix32(b.len);
  w.fix64(b.birth);
  return w.out;
}
}  // namespace

void Pool::write_cols(const Bp& b, const std::vector<Bytes>& cols) {
  int good = 0;
  for (size_t c = 0; c < cols.size(); c++)
    good += dev_write(devs[b.cols[c].dev], b.cols[c].blk, cols[c]);
  if (good < b.k) throw Error(EIO, "too few devices accepted a write");
}

// Chooses a stripe shape for `stored`, allocates it and writes data and parity columns.
Bp Pool::place(Bp b, std::string_view stored, int max_k) {
  u32 nblk = std::max<u32>(1, (u32(stored.size()) + kBlock - 1) / kBlock);
  int members = 0, p = layout.parity;
  auto ok = allocatable();
  for (bool m : ok) members += m;
  bool share = false;
  if (p == 0 && layout.meta_dup && b.kind != Bp::kData) p = 1, share = true;
  int width = std::max(1, members - p);
  int k = std::min({layout.max_data, width, int(nblk), kMaxData});
  k = std::min(k, max_k);
  if (b.kind != Bp::kData) k = 1;
  for (; k >= 1; k--) {
    u32 cblk = (nblk + u32(k) - 1) / u32(k);
    std::vector<Col> cols;
    if (!alloc(k, p, cblk, b.kind, share, cols)) continue;
    b.k = u8(k), b.p = u8(p), b.cblk = cblk, b.plen = u32(stored.size());
    b.cols = std::move(cols);
    auto data = split_columns(stored, k, cblk);
    auto par = rs_encode(data, p);
    for (auto& x : par) data.push_back(std::move(x));
    for (size_t c = 0; c < data.size(); c++) b.cols[c].crc = crc32c(data[c]);
    write_cols(b, data);
    return b;
  }
  throw Error(ENOSPC, "no space for an extent of " + std::to_string(nblk) + " blocks");
}

Bp Pool::write_block(u8 kind, std::string_view plain, bool compress, u64 birth) {
  Bp b;
  b.kind = kind;
  b.len = u32(plain.size());
  b.birth = birth;
  Bytes stored(plain);
  if (compress) {
    Bytes z = lz_compress(plain);
    if ((z.size() + kBlock - 1) / kBlock < (plain.size() + kBlock - 1) / kBlock)
      stored = std::move(z), b.flags |= Bp::kLz;
  }
  if (!key_.empty()) {
    b.flags |= Bp::kEnc;
    b.nonce = next_nonce();
    b.tag = aead_seal(key_, b.nonce, aad_of(b), stored);
  }
  b.hash = blake2b256(stored);
  if (kind == Bp::kData)
    stats.data_writes++;
  else
    stats.node_writes++;
  return place(std::move(b), stored);
}

Bp Pool::write_node(const Node& n, u64 birth, bool acct) {
  Bp b = write_block(acct ? Bp::kAcct : Bp::kNode, n.encode(birth), false, birth);
  auto copy = std::make_shared<const Node>(n);
  arc.put(cache_key(b), copy, n.bytes + n.e.size() * 64 + 128);
  return b;
}

// Never wider than before: a pointer with more columns could overfill the node that holds it.
Bp Pool::relocate(const Bp& old) {
  Bytes stored = read_stored(old);
  return place(old, stored, old.k);
}

u32 Pool::check_columns(const Bp& b) {
  u32 bad = 0;
  Bytes buf(size_t(b.cblk) * kBlock, 0);
  for (auto& c : b.cols) {
    bool ok = false;
    if (c.dev < devs.size() && devs[c.dev].usable()) {
      try {
        devs[c.dev].disk->read(c.blk, b.cblk, buf.data());
        ok = crc32c(buf) == c.crc;
      } catch (const Error&) {
      }
    }
    bad += !ok;
  }
  return bad;
}

// Reads the stored bytes. The fast path touches only data columns; any failure pulls in the
// remaining columns, reconstructs, re-verifies against the parent's hash and writes back the
// repaired columns. `deep` verifies every column, including parity.
Bytes Pool::read_stored(const Bp& b, bool deep) {
  if (b.null()) throw Error(EIO, "read through a null pointer");
  bool trust = opt.bug == Bug::kSkipChecksum;
  size_t n = b.cols.size(), width = size_t(b.cblk) * kBlock;
  std::vector<Bytes> cols(n);
  std::vector<bool> have(n, false);
  std::vector<bool> media_bad(n, false);
  auto fetch = [&](size_t c) {
    Col col = b.cols[c];
    if (col.dev >= devs.size() || !devs[col.dev].usable()) return;
    Dev& d = devs[col.dev];
    cols[c].resize(width);
    try {
      d.disk->read(col.blk, b.cblk, cols[c].data());
    } catch (const Error&) {
      std::lock_guard lock(err_mu_);
      d.io_errors++;
      return;
    }
    have[c] = trust || crc32c(cols[c]) == col.crc;
    if (!have[c]) {
      std::lock_guard lock(err_mu_);
      d.bad_columns++;
      media_bad[c] = true;
    }
  };
  auto assemble = [&](Bytes& out) {
    out.clear();
    for (int i = 0; i < b.k; i++) out += cols[size_t(i)];
    out.resize(b.plen);
    return trust || blake2b256(out) == b.hash;
  };
  size_t first = deep ? n : b.k;
  bool all = true;
  for (size_t c = 0; c < first; c++) {
    fetch(c);
    all = all && have[c];
  }
  Bytes out;
  bool data_ok = std::all_of(have.begin(), have.begin() + b.k, [](bool v) { return v; });
  if (data_ok && assemble(out) && all) return out;
  for (size_t c = first; c < n; c++) fetch(c);
  auto rebuilt = cols;
  auto usable = have;
  if (!rs_reconstruct(rebuilt, usable, b.k)) {
    std::lock_guard lock(heal_mu_);
    stats.unrecoverable++;
    throw Error(EIO, "unrecoverable extent at device " + std::to_string(b.cols[0].dev) + " block " +
                         std::to_string(b.cols[0].blk));
  }
  cols = std::move(rebuilt);
  if (!assemble(out)) {
    std::lock_guard lock(heal_mu_);
    stats.unrecoverable++;
    throw Error(EIO, "extent hash mismatch");
  }
  if (!opt.readonly) {
    std::lock_guard lock(heal_mu_);
    for (size_t c = 0; c < n; c++)
      if (media_bad[c] && dev_write(devs[b.cols[c].dev], b.cols[c].blk, cols[c]))
        stats.healed_columns++;
  }
  return out;
}

Bytes Pool::read_block(const Bp& b) {
  Bytes s = read_stored(b);
  if (b.flags & Bp::kEnc) {
    if (key_.empty()) throw Error(EACCES, "pool is encrypted and no key was given");
    if (!aead_open(key_, b.nonce, aad_of(b), b.tag, s)) throw Error(EIO, "authentication failed");
  }
  if (b.flags & Bp::kLz) s = lz_decompress(s, b.len);
  if (s.size() != b.len) throw Error(EIO, "extent length mismatch");
  return s;
}

CNodeP Pool::load_node(const Bp& b) {
  u64 key = cache_key(b);
  if (auto v = arc.get(key)) return std::static_pointer_cast<const Node>(v);
  auto n = std::make_shared<const Node>(Node::decode(read_block(b)));
  arc.put(key, n, n->bytes + n->e.size() * 64 + 128);
  return n;
}

std::shared_ptr<const Bytes> Pool::load_data(const Bp& b) {
  u64 key = cache_key(b);
  if (auto v = arc.get(key)) return std::static_pointer_cast<const Bytes>(v);
  auto d = std::make_shared<const Bytes>(read_block(b));
  arc.put(key, d, d->size() + 64);
  return d;
}

void Pool::load_data_hint(const Bp& b, std::string_view plain) {
  arc.put(cache_key(b), std::make_shared<const Bytes>(plain), plain.size() + 64);
}

// Rewrites every column that lives on `dev`, computing it from the others.
void Pool::resilver_columns(const Bp& b, int dev) {
  bool touches = false;
  for (auto& c : b.cols) touches |= c.dev == dev;
  if (!touches) return;
  Bytes stored = read_stored(b, true);
  auto cols = split_columns(stored, b.k, b.cblk);
  auto par = rs_encode(cols, b.p);
  for (auto& x : par) cols.push_back(std::move(x));
  for (size_t c = 0; c < cols.size(); c++)
    if (b.cols[c].dev == dev) dev_write(devs[size_t(dev)], b.cols[c].blk, cols[c]);
}

}  // namespace strata
