// Strata-LZ: a small byte-oriented LZ77 format (see docs/FORMAT.md).
#pragma once
#include "util.hpp"

namespace strata {
Bytes lz_compress(std::string_view in);
// Throws Error(EIO) on any malformed input; the result is always exactly `outlen` bytes.
Bytes lz_decompress(std::string_view in, size_t outlen);
}  // namespace strata
