// Checksums and hashes, each checked against its published vectors in tests.
#pragma once
#include <array>

#include "util.hpp"

namespace strata {
using Hash = std::array<u8, 32>;

u32 crc32c(std::string_view data, u32 seed = 0);          // RFC 3720 polynomial
u32 adler32(std::string_view data, u32 seed = 1);          // RFC 1950; test listings only
Hash blake2b256(std::string_view data);                   // RFC 7693, 32-byte digest
Bytes blake2b(std::string_view data, size_t outlen);      // RFC 7693, 1..64 bytes
Hash sha256(std::string_view data);                       // FIPS 180-4
Hash hmac_sha256(std::string_view key, std::string_view msg);
Bytes pbkdf2_sha256(std::string_view pass, std::string_view salt, u32 iters, size_t n);

}  // namespace strata
