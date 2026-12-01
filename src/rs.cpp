#include "rs.hpp"

#include <utility>

namespace strata {
namespace {
struct Gf {
  u8 exp[512], log[256];
  Gf() {
    int x = 1;
    for (int i = 0; i < 255; i++) {
      exp[i] = exp[i + 255] = u8(x);
      log[x] = u8(i);
      x <<= 1;
      if (x & 256) x ^= 0x11d;
    }
    exp[510] = exp[511] = 0;
    log[0] = 0;
  }
};
const Gf& gf() {
  static const Gf g;
  return g;
}
void mul_add(Bytes& dst, const Bytes& src, u8 c) {
  if (!c) return;
  if (c == 1) {
    for (size_t i = 0; i < dst.size(); i++) dst[i] = char(dst[i] ^ src[i]);
    return;
  }
  u8 tab[256];
  for (int i = 0; i < 256; i++) tab[i] = gf_mul(u8(i), c);
  for (size_t i = 0; i < dst.size(); i++) dst[i] = char(u8(dst[i]) ^ tab[u8(src[i])]);
}
}  // namespace

u8 gf_mul(u8 a, u8 b) { return a && b ? gf().exp[gf().log[a] + gf().log[b]] : 0; }
u8 gf_inv(u8 a) { return gf().exp[255 - gf().log[a]]; }
u8 rs_coef(int j, int i) { return gf().exp[(j * i) % 255]; }

std::vector<Bytes> rs_encode(const std::vector<Bytes>& data, int p) {
  std::vector<Bytes> out(size_t(p), Bytes(data.at(0).size(), 0));
  for (int j = 0; j < p; j++)
    for (size_t i = 0; i < data.size(); i++) mul_add(out[size_t(j)], data[i], rs_coef(j, int(i)));
  return out;
}

bool rs_reconstruct(std::vector<Bytes>& cols, std::vector<bool> have, int k) {
  int n = int(cols.size()), p = n - k;
  size_t len = 0;
  std::vector<int> rows;  // k surviving rows; data rows first so the matrix stays sparse
  for (int c = 0; c < n; c++)
    if (have[size_t(c)]) {
      len = cols[size_t(c)].size();
      if (int(rows.size()) < k) rows.push_back(c);
    }
  if (int(rows.size()) < k) return false;
  // Invert the k x k matrix mapping data columns to the surviving rows.
  std::vector<std::vector<u8>> m(size_t(k), std::vector<u8>(size_t(2 * k), 0));
  for (int r = 0; r < k; r++) {
    int c = rows[size_t(r)];
    for (int i = 0; i < k; i++)
      m[size_t(r)][size_t(i)] = c < k ? u8(c == i) : rs_coef(c - k, i);
    m[size_t(r)][size_t(k + r)] = 1;
  }
  for (int i = 0; i < k; i++) {
    int piv = i;
    while (piv < k && !m[size_t(piv)][size_t(i)]) piv++;
    if (piv == k) return false;
    std::swap(m[size_t(i)], m[size_t(piv)]);
    u8 inv = gf_inv(m[size_t(i)][size_t(i)]);
    for (auto& v : m[size_t(i)]) v = gf_mul(v, inv);
    for (int r = 0; r < k; r++) {
      u8 f = m[size_t(r)][size_t(i)];
      if (r == i || !f) continue;
      for (size_t j = 0; j < size_t(2 * k); j++) m[size_t(r)][j] ^= gf_mul(f, m[size_t(i)][j]);
    }
  }
  std::vector<Bytes> data(static_cast<size_t>(k));
  for (int i = 0; i < k; i++) {
    if (have[size_t(i)]) {
      data[size_t(i)] = cols[size_t(i)];
      continue;
    }
    data[size_t(i)].assign(len, 0);
    for (int r = 0; r < k; r++)
      mul_add(data[size_t(i)], cols[size_t(rows[size_t(r)])], m[size_t(i)][size_t(k + r)]);
  }
  for (int i = 0; i < k; i++) cols[size_t(i)] = data[size_t(i)];
  if (p > 0) {
    auto par = rs_encode(data, p);
    for (int j = 0; j < p; j++)
      if (!have[size_t(k + j)]) cols[size_t(k + j)] = par[size_t(j)];
  }
  return true;
}
}  // namespace strata
