#include "aead.hpp"

#include <algorithm>

namespace strata {
namespace {
inline u32 rotl(u32 x, int n) { return (x << n) | (x >> (32 - n)); }

void chacha_block(const u32 key[8], u32 counter, const u32 nonce[3], u8 out[64]) {
  u32 s[16] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
  for (int i = 0; i < 8; i++) s[4 + i] = key[i];
  s[12] = counter;
  for (int i = 0; i < 3; i++) s[13 + i] = nonce[i];
  u32 x[16];
  std::copy(s, s + 16, x);
  auto q = [&](int a, int b, int c, int d) {
    x[a] += x[b], x[d] = rotl(x[d] ^ x[a], 16);
    x[c] += x[d], x[b] = rotl(x[b] ^ x[c], 12);
    x[a] += x[b], x[d] = rotl(x[d] ^ x[a], 8);
    x[c] += x[d], x[b] = rotl(x[b] ^ x[c], 7);
  };
  for (int i = 0; i < 10; i++) {
    q(0, 4, 8, 12), q(1, 5, 9, 13), q(2, 6, 10, 14), q(3, 7, 11, 15);
    q(0, 5, 10, 15), q(1, 6, 11, 12), q(2, 7, 8, 13), q(3, 4, 9, 14);
  }
  for (int i = 0; i < 16; i++) store32(out + 4 * i, x[i] + s[i]);
}

void load_words(std::string_view key, std::string_view nonce, u32 k[8], u32 n[3]) {
  if (key.size() != 32 || nonce.size() != 12) throw Error(EINVAL, "aead: bad key or nonce size");
  for (int i = 0; i < 8; i++) k[i] = load32(key.data() + 4 * i);
  for (int i = 0; i < 3; i++) n[i] = load32(nonce.data() + 4 * i);
}

void chacha_xor(const u32 k[8], const u32 n[3], Bytes& text) {
  u8 ks[64];
  u32 counter = 1;
  for (size_t i = 0; i < text.size(); i += 64) {
    chacha_block(k, counter++, n, ks);
    size_t m = std::min<size_t>(64, text.size() - i);
    for (size_t j = 0; j < m; j++) text[i + j] = char(u8(text[i + j]) ^ ks[j]);
  }
}

Bytes make_tag(const u32 k[8], const u32 n[3], std::string_view aad, std::string_view ct) {
  u8 ks[64];
  chacha_block(k, 0, n, ks);
  Bytes m(aad);
  m.resize((m.size() + 15) / 16 * 16, 0);
  m.append(ct);
  m.resize((m.size() + 15) / 16 * 16, 0);
  char len[16];
  store64(len, aad.size());
  store64(len + 8, ct.size());
  m.append(len, 16);
  return poly1305({reinterpret_cast<char*>(ks), 32}, m);
}
}  // namespace

// 26-bit limbs, 64-bit products.
Bytes poly1305(std::string_view key, std::string_view msg) {
  u64 r0 = load32(key.data()) & 0x3ffffff, r1 = (load32(key.data() + 3) >> 2) & 0x3ffff03,
      r2 = (load32(key.data() + 6) >> 4) & 0x3ffc0ff, r3 = (load32(key.data() + 9) >> 6) & 0x3f03fff,
      r4 = (load32(key.data() + 12) >> 8) & 0x00fffff;
  u64 s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
  u64 h0 = 0, h1 = 0, h2 = 0, h3 = 0, h4 = 0;
  for (size_t i = 0; i < msg.size(); i += 16) {
    u8 b[17] = {};
    size_t m = std::min<size_t>(16, msg.size() - i);
    memcpy(b, msg.data() + i, m);
    b[m] = 1;
    h0 += load32(b) & 0x3ffffff;
    h1 += (load32(b + 3) >> 2) & 0x3ffffff;
    h2 += (load32(b + 6) >> 4) & 0x3ffffff;
    h3 += (load32(b + 9) >> 6) & 0x3ffffff;
    h4 += (load32(b + 12) >> 8) | u64(b[16]) << 24;
    u64 d0 = h0 * r0 + h1 * s4 + h2 * s3 + h3 * s2 + h4 * s1;
    u64 d1 = h0 * r1 + h1 * r0 + h2 * s4 + h3 * s3 + h4 * s2;
    u64 d2 = h0 * r2 + h1 * r1 + h2 * r0 + h3 * s4 + h4 * s3;
    u64 d3 = h0 * r3 + h1 * r2 + h2 * r1 + h3 * r0 + h4 * s4;
    u64 d4 = h0 * r4 + h1 * r3 + h2 * r2 + h3 * r1 + h4 * r0;
    d1 += d0 >> 26, h0 = d0 & 0x3ffffff;
    d2 += d1 >> 26, h1 = d1 & 0x3ffffff;
    d3 += d2 >> 26, h2 = d2 & 0x3ffffff;
    d4 += d3 >> 26, h3 = d3 & 0x3ffffff;
    h0 += (d4 >> 26) * 5, h4 = d4 & 0x3ffffff;
    h1 += h0 >> 26, h0 &= 0x3ffffff;
  }
  h2 += h1 >> 26, h1 &= 0x3ffffff;
  h3 += h2 >> 26, h2 &= 0x3ffffff;
  h4 += h3 >> 26, h3 &= 0x3ffffff;
  h0 += (h4 >> 26) * 5, h4 &= 0x3ffffff;
  h1 += h0 >> 26, h0 &= 0x3ffffff;
  u64 g0 = h0 + 5, g1 = h1 + (g0 >> 26), g2 = h2 + (g1 >> 26), g3 = h3 + (g2 >> 26),
      g4 = h4 + (g3 >> 26);
  u64 mask = 0 - (g4 >> 26 & 1);  // all ones when h >= p
  auto pick = [mask](u64 h, u64 g) { return (h & ~mask) | (g & 0x3ffffff & mask); };
  h0 = pick(h0, g0), h1 = pick(h1, g1), h2 = pick(h2, g2), h3 = pick(h3, g3), h4 = pick(h4, g4);
  u64 w0 = (h0 | h1 << 26) & 0xffffffff, w1 = (h1 >> 6 | h2 << 20) & 0xffffffff,
      w2 = (h2 >> 12 | h3 << 14) & 0xffffffff, w3 = (h3 >> 18 | h4 << 8) & 0xffffffff;
  u64 c = w0 + load32(key.data() + 16);
  char out[16];
  store32(out, u32(c));
  c = w1 + load32(key.data() + 20) + (c >> 32);
  store32(out + 4, u32(c));
  c = w2 + load32(key.data() + 24) + (c >> 32);
  store32(out + 8, u32(c));
  c = w3 + load32(key.data() + 28) + (c >> 32);
  store32(out + 12, u32(c));
  return Bytes(out, 16);
}

Bytes aead_seal(std::string_view key, std::string_view nonce, std::string_view aad, Bytes& text) {
  u32 k[8], n[3];
  load_words(key, nonce, k, n);
  chacha_xor(k, n, text);
  return make_tag(k, n, aad, text);
}

bool aead_open(std::string_view key, std::string_view nonce, std::string_view aad,
               std::string_view tag, Bytes& text) {
  u32 k[8], n[3];
  load_words(key, nonce, k, n);
  Bytes want = make_tag(k, n, aad, text);
  if (tag.size() != 16) return false;
  u8 diff = 0;
  for (size_t i = 0; i < 16; i++) diff |= u8(want[i]) ^ u8(tag[i]);
  if (diff) return false;
  chacha_xor(k, n, text);
  return true;
}

}  // namespace strata
