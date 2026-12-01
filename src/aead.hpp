// ChaCha20-Poly1305 (RFC 8439). Written for study; unaudited, see docs/GUARANTEES.md.
#pragma once
#include "util.hpp"

namespace strata {
// Encrypts in place and returns the 16-byte tag. key: 32 bytes, nonce: 12 bytes.
Bytes aead_seal(std::string_view key, std::string_view nonce, std::string_view aad, Bytes& text);
// Verifies in constant time, then decrypts in place. Returns false if the tag is wrong.
bool aead_open(std::string_view key, std::string_view nonce, std::string_view aad,
               std::string_view tag, Bytes& text);
Bytes poly1305(std::string_view key, std::string_view msg);
}  // namespace strata
