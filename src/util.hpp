// Shared byte-level helpers: errors, bounds-checked codecs and a small PRNG.
#pragma once
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

namespace strata {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using i64 = int64_t;
using Bytes = std::string;

constexpr u32 kBlock = 4096;

// Internal failures travel as exceptions carrying an errno value. The public
// file API turns them into negative return codes.
struct Error : std::runtime_error {
  int code;
  Error(int c, const std::string& what) : std::runtime_error(what), code(c) {}
};

inline u64 load64(const void* p) {
  const u8* b = static_cast<const u8*>(p);
  u64 v = 0;
  for (int i = 7; i >= 0; i--) v = v << 8 | b[i];
  return v;
}
inline u32 load32(const void* p) {
  const u8* b = static_cast<const u8*>(p);
  return u32(b[0]) | u32(b[1]) << 8 | u32(b[2]) << 16 | u32(b[3]) << 24;
}
inline void store32(void* p, u32 v) {
  u8* b = static_cast<u8*>(p);
  for (int i = 0; i < 4; i++) b[i] = u8(v >> (8 * i));
}
inline void store64(void* p, u64 v) {
  u8* b = static_cast<u8*>(p);
  for (int i = 0; i < 8; i++) b[i] = u8(v >> (8 * i));
}

struct Writer {
  Bytes out;
  void byte(u8 v) { out.push_back(char(v)); }
  void fix32(u32 v) {
    char b[4];
    store32(b, v);
    out.append(b, 4);
  }
  void fix64(u64 v) {
    char b[8];
    store64(b, v);
    out.append(b, 8);
  }
  void var(u64 v) {
    while (v >= 128) {
      out.push_back(char(v | 128));
      v >>= 7;
    }
    out.push_back(char(v));
  }
  void raw(std::string_view s) { out.append(s); }
  void blob(std::string_view s) {
    var(s.size());
    raw(s);
  }
};

// Every read is bounds checked: decoding a corrupt block throws, never overruns.
struct Reader {
  std::string_view in;
  size_t pos = 0;
  explicit Reader(std::string_view s) : in(s) {}
  size_t left() const { return in.size() - pos; }
  std::string_view raw(size_t n) {
    if (n > left()) throw Error(EIO, "decode: short input");
    auto r = in.substr(pos, n);
    pos += n;
    return r;
  }
  u8 byte() { return u8(raw(1)[0]); }
  u32 fix32() { return load32(raw(4).data()); }
  u64 fix64() { return load64(raw(8).data()); }
  u64 var() {
    u64 v = 0;
    for (int s = 0; s < 64; s += 7) {
      u8 b = byte();
      v |= u64(b & 127) << s;
      if (!(b & 128)) return v;
    }
    throw Error(EIO, "decode: varint too long");
  }
  Bytes blob() {
    u64 n = var();
    if (n > left()) throw Error(EIO, "decode: short blob");
    return Bytes(raw(size_t(n)));
  }
};

inline void put_be(Bytes& s, u64 v, int n) {
  for (int i = n - 1; i >= 0; i--) s.push_back(char(v >> (8 * i)));
}
inline u64 get_be(std::string_view s, size_t at, int n) {
  if (at + size_t(n) > s.size()) throw Error(EIO, "decode: short key");
  u64 v = 0;
  for (int i = 0; i < n; i++) v = v << 8 | u8(s[at + size_t(i)]);
  return v;
}

// splitmix64: deterministic, seedable, good enough for tests and simulation.
struct Rng {
  u64 s;
  explicit Rng(u64 seed) : s(seed) {}
  u64 next() {
    u64 z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  u64 below(u64 n) { return n ? next() % n : 0; }
};

}  // namespace strata
