#include "lz.hpp"

#include <algorithm>
#include <vector>

namespace strata {
// Stream: repeated { varint literal_count, literals, varint (match_len - 4), varint distance }.
// The final group may stop after its literals when the output is complete.
Bytes lz_compress(std::string_view in) {
  constexpr int kBits = 13, kMaxChain = 16;
  Writer w;
  size_t n = in.size();
  std::vector<int> head(1u << kBits, -1), prev(n, -1);
  auto hash = [&](size_t i) { return (load32(in.data() + i) * 2654435761u) >> (32 - kBits); };
  auto insert = [&](size_t i) {
    if (i + 4 > n) return;
    u32 h = hash(i);
    prev[i] = head[h];
    head[h] = int(i);
  };
  size_t lit = 0, i = 0;
  while (i + 4 <= n) {
    size_t best = 0, dist = 0;
    int c = head[hash(i)];
    for (int chain = 0; c >= 0 && chain < kMaxChain; chain++, c = prev[size_t(c)]) {
      size_t p = size_t(c), len = 0;
      while (i + len < n && in[p + len] == in[i + len]) len++;
      if (len > best) best = len, dist = i - p;
    }
    if (best < 5) {
      insert(i++);
      continue;
    }
    w.blob(in.substr(lit, i - lit));
    w.var(best - 4);
    w.var(dist);
    // Long matches are indexed sparsely so runs of one byte stay linear.
    for (size_t j = 0; j < best; j += best > 64 ? 16 : 1) insert(i + j);
    i += best;
    lit = i;
  }
  if (lit < n || n == 0) w.blob(in.substr(lit));
  return w.out;
}

Bytes lz_decompress(std::string_view in, size_t outlen) {
  Bytes out;
  out.reserve(std::min<size_t>(outlen, 1u << 24));
  Reader r(in);
  while (out.size() < outlen) {
    u64 nlit = r.var();
    if (nlit > outlen - out.size()) throw Error(EIO, "lz: literal overrun");
    out.append(r.raw(size_t(nlit)));
    if (out.size() == outlen) break;
    u64 len = r.var(), dist = r.var();
    if (len > outlen || len + 4 > outlen - out.size()) throw Error(EIO, "lz: match overrun");
    if (dist == 0 || dist > out.size()) throw Error(EIO, "lz: bad distance");
    len += 4;
    size_t from = out.size() - size_t(dist);
    for (u64 k = 0; k < len; k++) out.push_back(out[from + size_t(k)]);
  }
  if (out.size() != outlen) throw Error(EIO, "lz: short output");
  return out;
}
}  // namespace strata
