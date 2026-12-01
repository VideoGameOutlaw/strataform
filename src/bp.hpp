// Block pointers: the edges of the Merkle tree.
#pragma once
#include <vector>

#include "hash.hpp"

namespace strata {

struct Col {
  u8 dev = 0;
  u32 blk = 0;
  u32 crc = 0;  // CRC32C of this column, so a bad column is identified without guessing
};

constexpr int kMaxParity = 3, kMaxData = 8;
constexpr u32 kMaxRecord = 1u << 20;

// Points at one extent: `k` data columns and `p` parity columns, each a run of `cblk`
// consecutive blocks on one device. The payload hash covers the stored (compressed,
// possibly encrypted) bytes, so a child cannot change without its parent changing.
struct Bp {
  enum Kind : u8 { kNone = 0, kNode = 1, kData = 2, kAcct = 3 };
  enum Flags : u8 { kLz = 1, kEnc = 2, kDedup = 4 };
  u8 kind = kNone, flags = 0, k = 0, p = 0;
  u32 len = 0;   // logical bytes
  u32 plen = 0;  // stored payload bytes
  u32 cblk = 0;  // blocks per column
  u64 birth = 0;
  Hash hash{};
  Bytes nonce, tag;  // present when kEnc
  std::vector<Col> cols;

  bool null() const { return kind == kNone; }
  u64 addr() const { return u64(cols[0].dev) << 32 | cols[0].blk; }
  u32 blocks() const { return cblk * u32(cols.size()); }
  bool same(const Bp& o) const {
    return kind == o.kind && !null() && addr() == o.addr() && hash == o.hash;
  }
  Bytes encode() const {
    Writer w;
    encode(w);
    return w.out;
  }
  void encode(Writer& w) const {
    w.byte(kind);
    if (null()) return;
    w.byte(flags);
    w.byte(u8(k << 4 | p));
    w.var(len);
    w.var(plen);
    w.var(cblk);
    w.var(birth);
    w.raw({reinterpret_cast<const char*>(hash.data()), 32});
    if (flags & kEnc) w.raw(nonce), w.raw(tag);
    for (auto& c : cols) {
      w.byte(c.dev);
      w.fix32(c.blk);
      w.fix32(c.crc);
    }
  }
  static Bp decode(Reader& r) {
    Bp b;
    b.kind = r.byte();
    if (b.kind > kAcct) throw Error(EIO, "bp: bad kind");
    if (b.null()) return b;
    b.flags = r.byte();
    u8 kp = r.byte();
    b.k = kp >> 4;
    b.p = kp & 15;
    u64 len = r.var(), plen = r.var(), cblk = r.var();
    if (!b.k || b.k > kMaxData || b.p > kMaxParity || len > kMaxRecord || !cblk ||
        cblk > 2 * kMaxRecord / kBlock || plen > u64(b.k) * cblk * kBlock)
      throw Error(EIO, "bp: bad geometry");
    b.len = u32(len), b.plen = u32(plen), b.cblk = u32(cblk);
    b.birth = r.var();
    memcpy(b.hash.data(), r.raw(32).data(), 32);
    if (b.flags & kEnc) b.nonce = Bytes(r.raw(12)), b.tag = Bytes(r.raw(16));
    for (int i = 0; i < b.k + b.p; i++) {
      Col c;
      c.dev = r.byte();
      c.blk = r.fix32();
      c.crc = r.fix32();
      b.cols.push_back(c);
    }
    return b;
  }
  static Bp decode(std::string_view s) {
    Reader r(s);
    return decode(r);
  }
};

}  // namespace strata
