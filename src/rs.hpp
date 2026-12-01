// Reed-Solomon erasure coding over GF(2^8), polynomial 0x11d, up to three parities.
#pragma once
#include <vector>

#include "util.hpp"

namespace strata {
u8 gf_mul(u8 a, u8 b);
u8 gf_inv(u8 a);
// Coefficient of data column `i` in parity `j`: (2^j)^i. With one data column every
// parity is therefore a plain copy, so mirrors are the k = 1 case.
u8 rs_coef(int j, int i);
// All columns have equal length. Returns `p` parity columns.
std::vector<Bytes> rs_encode(const std::vector<Bytes>& data, int p);
// `cols` holds k data then p parity columns; `have[c]` says which are trustworthy.
// Rebuilds every missing column in place. Returns false if more than p are missing.
bool rs_reconstruct(std::vector<Bytes>& cols, std::vector<bool> have, int k);
}  // namespace strata
