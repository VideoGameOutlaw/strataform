#include "hash.hpp"

#include <algorithm>
#include <vector>

namespace strata {

namespace {
struct CrcTables {
  u32 t[8][256];
  CrcTables() {
    for (u32 i = 0; i < 256; i++) {
      u32 c = i;
      for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0x82F63B78u : c >> 1;
      t[0][i] = c;
    }
    for (u32 i = 0; i < 256; i++)
      for (int k = 1; k < 8; k++) t[k][i] = (t[k - 1][i] >> 8) ^ t[0][t[k - 1][i] & 255];
  }
};
const CrcTables& crc_tables() {
  static const CrcTables tables;
  return tables;
}
}  // namespace

// Slicing-by-8.
u32 crc32c(std::string_view d, u32 seed) {
  const auto& t = crc_tables().t;
  u32 c = ~seed;
  size_t i = 0;
  for (; i + 8 <= d.size(); i += 8) {
    u64 w = load64(d.data() + i) ^ c;
    c = t[7][w & 255] ^ t[6][(w >> 8) & 255] ^ t[5][(w >> 16) & 255] ^ t[4][(w >> 24) & 255] ^
        t[3][(w >> 32) & 255] ^ t[2][(w >> 40) & 255] ^ t[1][(w >> 48) & 255] ^ t[0][w >> 56];
  }
  for (; i < d.size(); i++) c = (c >> 8) ^ t[0][(c ^ u8(d[i])) & 255];
  return ~c;
}

u32 adler32(std::string_view d, u32 seed) {
  u32 a = seed & 0xffff, b = seed >> 16;
  for (char c : d) {
    a = (a + u8(c)) % 65521;
    b = (b + a) % 65521;
  }
  return b << 16 | a;
}

// ---------------------------------------------------------------- BLAKE2b
namespace {
constexpr u64 kIv[8] = {0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull,
                        0xa54ff53a5f1d36f1ull, 0x510e527fade682d1ull, 0x9b05688c2b3e6c1full,
                        0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull};
constexpr u8 kSigma[12][16] = {
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
    {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
    {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4},
    {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
    {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13},
    {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
    {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11},
    {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
    {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5},
    {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0},
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
    {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3}};
inline u64 rotr(u64 x, int n) { return (x >> n) | (x << (64 - n)); }

void b2_compress(u64 h[8], const char* block, u64 t, bool last) {
  u64 v[16], m[16];
  for (int i = 0; i < 8; i++) {
    v[i] = h[i];
    v[i + 8] = kIv[i];
  }
  v[12] ^= t;
  if (last) v[14] = ~v[14];
  for (int i = 0; i < 16; i++) m[i] = load64(block + 8 * i);
  auto g = [&](int a, int b, int c, int d, u64 x, u64 y) {
    v[a] += v[b] + x;
    v[d] = rotr(v[d] ^ v[a], 32);
    v[c] += v[d];
    v[b] = rotr(v[b] ^ v[c], 24);
    v[a] += v[b] + y;
    v[d] = rotr(v[d] ^ v[a], 16);
    v[c] += v[d];
    v[b] = rotr(v[b] ^ v[c], 63);
  };
  for (const auto& s : kSigma) {
    g(0, 4, 8, 12, m[s[0]], m[s[1]]);
    g(1, 5, 9, 13, m[s[2]], m[s[3]]);
    g(2, 6, 10, 14, m[s[4]], m[s[5]]);
    g(3, 7, 11, 15, m[s[6]], m[s[7]]);
    g(0, 5, 10, 15, m[s[8]], m[s[9]]);
    g(1, 6, 11, 12, m[s[10]], m[s[11]]);
    g(2, 7, 8, 13, m[s[12]], m[s[13]]);
    g(3, 4, 9, 14, m[s[14]], m[s[15]]);
  }
  for (int i = 0; i < 8; i++) h[i] ^= v[i] ^ v[i + 8];
}
}  // namespace

Bytes blake2b(std::string_view d, size_t outlen) {
  u64 h[8];
  for (int i = 0; i < 8; i++) h[i] = kIv[i];
  h[0] ^= 0x01010000u ^ u64(outlen);
  size_t pos = 0;
  while (d.size() - pos > 128) {
    b2_compress(h, d.data() + pos, pos + 128, false);
    pos += 128;
  }
  char last[128] = {};
  if (d.size() > pos) memcpy(last, d.data() + pos, d.size() - pos);
  b2_compress(h, last, d.size(), true);
  char full[64];
  for (int i = 0; i < 8; i++) store64(full + 8 * i, h[i]);
  return Bytes(full, outlen);
}

Hash blake2b256(std::string_view d) {
  Bytes b = blake2b(d, 32);
  Hash h;
  memcpy(h.data(), b.data(), 32);
  return h;
}

// ---------------------------------------------------------------- SHA-256
namespace {
constexpr u32 kSha[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
inline u32 rr(u32 x, int n) { return (x >> n) | (x << (32 - n)); }
void sha_block(u32 h[8], const u8* p) {
  u32 w[64];
  for (int i = 0; i < 16; i++)
    w[i] = u32(p[4 * i]) << 24 | u32(p[4 * i + 1]) << 16 | u32(p[4 * i + 2]) << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; i++) {
    u32 a = rr(w[i - 15], 7) ^ rr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    u32 b = rr(w[i - 2], 17) ^ rr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + a + w[i - 7] + b;
  }
  u32 v[8];
  std::copy(h, h + 8, v);
  for (int i = 0; i < 64; i++) {
    u32 s1 = rr(v[4], 6) ^ rr(v[4], 11) ^ rr(v[4], 25);
    u32 t1 = v[7] + s1 + ((v[4] & v[5]) ^ (~v[4] & v[6])) + kSha[i] + w[i];
    u32 s0 = rr(v[0], 2) ^ rr(v[0], 13) ^ rr(v[0], 22);
    u32 t2 = s0 + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
    for (int k = 7; k > 0; k--) v[k] = v[k - 1];
    v[4] += t1;
    v[0] = t1 + t2;
  }
  for (int i = 0; i < 8; i++) h[i] += v[i];
}
}  // namespace

Hash sha256(std::string_view d) {
  u32 h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
              0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  Bytes m(d);
  m.push_back(char(0x80));
  while (m.size() % 64 != 56) m.push_back(0);
  put_be(m, u64(d.size()) * 8, 8);
  for (size_t i = 0; i < m.size(); i += 64) sha_block(h, reinterpret_cast<const u8*>(m.data()) + i);
  Hash out;
  for (int i = 0; i < 32; i++) out[size_t(i)] = u8(h[i / 4] >> (24 - 8 * (i % 4)));
  return out;
}

Hash hmac_sha256(std::string_view key, std::string_view msg) {
  Bytes k(key);
  if (k.size() > 64) {
    Hash h = sha256(k);
    k.assign(reinterpret_cast<char*>(h.data()), 32);
  }
  k.resize(64, 0);
  Bytes in = k, out = k;
  for (auto& c : in) c = char(c ^ 0x36);
  for (auto& c : out) c = char(c ^ 0x5c);
  in.append(msg);
  Hash h = sha256(in);
  out.append(reinterpret_cast<char*>(h.data()), 32);
  return sha256(out);
}

Bytes pbkdf2_sha256(std::string_view pass, std::string_view salt, u32 iters, size_t n) {
  Bytes out;
  for (u32 block = 1; out.size() < n; block++) {
    Bytes s(salt);
    put_be(s, block, 4);
    Hash u = hmac_sha256(pass, s), t = u;
    for (u32 i = 1; i < iters; i++) {
      u = hmac_sha256(pass, {reinterpret_cast<char*>(u.data()), 32});
      for (size_t j = 0; j < 32; j++) t[j] ^= u[j];
    }
    out.append(reinterpret_cast<char*>(t.data()), std::min<size_t>(32, n - out.size()));
  }
  return out;
}

}  // namespace strata
