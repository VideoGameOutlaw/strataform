// Published vectors and brute-force truths for the building blocks.
#include "aead.hpp"
#include "harness.hpp"
#include "lz.hpp"
#include "rs.hpp"

using namespace strata;

static std::string hex(std::string_view s) {
  std::string o;
  char b[3];
  for (char c : s) snprintf(b, 3, "%02x", u8(c)), o += b;
  return o;
}
static Bytes unhex(std::string_view h) {
  Bytes o;
  for (size_t i = 0; i + 1 < h.size(); i += 2) o.push_back(char(std::stoi(std::string(h.substr(i, 2)), nullptr, 16)));
  return o;
}
static std::string hex(const Hash& h) { return hex({reinterpret_cast<const char*>(h.data()), 32}); }

TEST(crc32c_vectors) {
  CHECK_EQ(crc32c("123456789"), 0xE3069283u);
  // RFC 3720, appendix B.4
  CHECK_EQ(crc32c(Bytes(32, 0)), 0x8A9136AAu);
  CHECK_EQ(crc32c(Bytes(32, char(0xff))), 0x62A8AB43u);
  Bytes up, down;
  for (int i = 0; i < 32; i++) up.push_back(char(i)), down.push_back(char(31 - i));
  CHECK_EQ(crc32c(up), 0x46DD794Eu);
  CHECK_EQ(crc32c(down), 0x113FDB5Cu);
  Bytes b = noise(1, 1000);
  for (size_t cut : {0, 1, 7, 8, 9, 500, 999}) CHECK_EQ(crc32c(b.substr(cut), crc32c(b.substr(0, cut))), crc32c(b));
}

TEST(blake2b_vectors) {
  CHECK_EQ(hex(blake2b("abc", 64)),
           "ba80a53f981c4d0d6a2797b69f12f6e94c212f14685ac4b74b12bb6fdbffa2d1"
           "7d87c5392aab792dc252d5de4533cc9518d38aa8dbf1925ab92386edd4009923");
  CHECK_EQ(hex(blake2b("", 64)),
           "786a02f742015903c6c6fd852552d272912f4740e15847618a86e217f71f5419"
           "d25e1031afee585313896444934eb04b903a685b1448b755d56f701afe9be2ce");
  CHECK_EQ(hex(blake2b256("")), "0e5751c026e543b2e8ab2eb06099daa1d1e5df47778f7787faab45cdf12fe3a8");
  CHECK_EQ(hex(blake2b256("abc")), "bddd813c634239723171ef3fee98579b94964e3bb1cb3e427262c8c068d52319");
}

// Lengths around block boundaries, against values from CPython's hashlib.
TEST(blake2b_block_boundaries) {
  struct {
    size_t n;
    const char* want;
  } rows[] = {
      {0, "0e5751c026e543b2e8ab2eb06099daa1d1e5df47778f7787faab45cdf12fe3a8"},
      {1, "ee155ace9c40292074cb6aff8c9ccdd273c81648ff1149ef36bcea6ebb8a3e25"},
      {127, "f609ab2904b340cd075920018e0e3c6f6a90a3dae3edf03d3cccc0634a81ffe3"},
      {128, "0702c64922fb7635a1b799668a7e89ba9c5fe55ed7bd2fdecb001544073afad9"},
      {129, "490091b32bad7b3380c9e593d341bce9b73ff9d4ebcf0091ff932bdff7279897"},
      {255, "b579b3e762db9a4a9def50ea22419ca669a4875f015a167f52baa86547df7554"},
      {256, "3d0cb2693dfbac42af5a6cc960953fea8714aa39c4bcd054ef61d6b5e98ade4a"},
      {257, "080f7f2ee61cc8ffcf2ad907f7a9824a8445c5e4b194a0106c65f9b9c1ea6787"},
      {4096, "bec24b5a5157c7daa9a7c3ee0c808223bf239840bd071bcf0f68436137217a2a"},
  };
  for (auto& r : rows) {
    Bytes b;
    for (size_t i = 0; i < r.n; i++) b.push_back(char(i * 7 + r.n));
    CHECK_EQ(hex(blake2b256(b)), r.want);
  }
}

TEST(sha256_hmac_pbkdf2_vectors) {
  CHECK_EQ(hex(sha256("abc")), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK_EQ(hex(sha256("")), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK_EQ(hex(sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
           "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  // RFC 4231 cases 1 and 2
  CHECK_EQ(hex(hmac_sha256(Bytes(20, 0x0b), "Hi There")),
           "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
  CHECK_EQ(hex(hmac_sha256("Jefe", "what do ya want for nothing?")),
           "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
  // RFC 7914 section 11
  CHECK_EQ(hex(pbkdf2_sha256("passwd", "salt", 1, 64)),
           "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc"
           "49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783");
}

TEST(chacha20_poly1305_vectors) {
  // RFC 8439 2.5.2
  CHECK_EQ(hex(poly1305(unhex("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b"),
                        "Cryptographic Forum Research Group")),
           "a8061dc1305136c6c22b8baf0c0127a9");
  // RFC 8439 A.3 #7 to #9: carries and the final reduction
  CHECK_EQ(hex(poly1305(unhex("0200000000000000000000000000000000000000000000000000000000000000"),
                        unhex("ffffffffffffffffffffffffffffffff"))),
           "03000000000000000000000000000000");
  CHECK_EQ(hex(poly1305(unhex("02000000000000000000000000000000ffffffffffffffffffffffffffffffff"),
                        unhex("02000000000000000000000000000000"))),
           "03000000000000000000000000000000");
  CHECK_EQ(hex(poly1305(unhex("0100000000000000000000000000000000000000000000000000000000000000"),
                        unhex("fffffffffffffffffffffffffffffffff0ffffffffffffffffffffffffffffff"
                              "11000000000000000000000000000000"))),
           "05000000000000000000000000000000");
  // RFC 8439 2.8.2
  Bytes text = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the "
               "future, sunscreen would be it.";
  Bytes key = unhex("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f");
  Bytes nonce = unhex("070000004041424344454647"), aad = unhex("50515253c0c1c2c3c4c5c6c7");
  Bytes ct = text;
  Bytes tag = aead_seal(key, nonce, aad, ct);
  CHECK_EQ(hex(tag), "1ae10b594f09e26a7e902ecbd0600691");
  CHECK_EQ(hex(ct.substr(0, 16)), "d31a8d34648e60db7b86afbc53ef7ec2");
  Bytes back = ct;
  CHECK(aead_open(key, nonce, aad, tag, back));
  CHECK_EQ(back, text);
  for (size_t i = 0; i < ct.size(); i++) {
    Bytes bad = ct;
    bad[i] = char(bad[i] ^ 1);
    CHECK(!aead_open(key, nonce, aad, tag, bad));
  }
  Bytes t2 = tag;
  t2[15] = char(t2[15] ^ 0x80);
  CHECK(!aead_open(key, nonce, aad, t2, ct));
}

TEST(lz_round_trip_and_hostile_input) {
  Rng rng(7);
  for (int i = 0; i < 3000; i++) {
    size_t n = rng.below(i % 10 ? 300 : 9000);
    Bytes b;
    u64 kind = rng.below(4);
    while (b.size() < n) {
      if (kind == 0) b.push_back(char(rng.next()));
      else if (kind == 1) b.push_back(char(rng.below(3)));
      else if (kind == 2 || b.empty() || rng.below(5) == 0) b.append(noise(rng.next(), 1 + rng.below(20)));
      else b.append(b.substr(rng.below(b.size()), 1 + rng.below(60)));
    }
    b.resize(n);
    Bytes z = lz_compress(b);
    CHECK(lz_decompress(z, n) == b);
    // Mutated streams either throw or produce output of the promised length.
    for (int k = 0; k < 4 && !z.empty(); k++) {
      Bytes m = z;
      m[rng.below(m.size())] = char(rng.next());
      if (rng.below(3) == 0) m.resize(rng.below(m.size()));
      try {
        CHECK_EQ(lz_decompress(m, n).size(), n);
      } catch (const Error& e) {
        CHECK_EQ(e.code, EIO);
      }
    }
  }
  CHECK(lz_compress(Bytes(100000, 'a')).size() < 20);
}

TEST(galois_field_axioms) {
  for (int a = 1; a < 256; a++) {
    CHECK_EQ(int(gf_mul(u8(a), gf_inv(u8(a)))), 1);
    for (int b = 0; b < 256; b++) {
      // Schoolbook multiplication modulo x^8+x^4+x^3+x^2+1.
      int r = 0, x = a;
      for (int y = b; y; y >>= 1, x = x & 128 ? (x << 1) ^ 0x11d : x << 1)
        if (y & 1) r ^= x;
      CHECK_EQ(int(gf_mul(u8(a), u8(b))), r);
    }
  }
}

// Every erasure pattern of every geometry the pool can create, up to one more than tolerable.
TEST(reed_solomon_all_erasures) {
  u64 patterns = 0;
  for (int k = 1; k <= kMaxData; k++)
    for (int p = 0; p <= kMaxParity; p++) {
      std::vector<Bytes> data;
      for (int i = 0; i < k; i++) data.push_back(noise(u64(k * 100 + p * 10 + i), 64));
      auto all = data;
      for (auto& c : rs_encode(data, p)) all.push_back(c);
      if (k == 1)
        for (auto& c : all) CHECK(c == data[0]);
      int n = k + p;
      for (int mask = 0; mask < 1 << n; mask++) {
        int lost = __builtin_popcount(unsigned(mask));
        if (lost > p + 1) continue;
        auto cols = all;
        std::vector<bool> have(size_t(n), true);
        for (int c = 0; c < n; c++)
          if (mask >> c & 1) have[size_t(c)] = false, cols[size_t(c)] = noise(99, 64);
        bool ok = rs_reconstruct(cols, have, k);
        CHECK_EQ(ok, lost <= p);
        if (ok) CHECK(cols == all);
        patterns++;
      }
    }
  note("%llu erasure patterns", (unsigned long long)patterns);
}

TEST(arc_prefers_frequent_entries) {
  Arc arc(100);
  auto val = std::make_shared<const int>(1);
  for (int r = 0; r < 3; r++)
    for (u64 k = 0; k < 5; k++) {
      if (!arc.get(k)) arc.put(k, val, 10);
    }
  for (u64 k = 1000; k < 1100; k++) arc.put(k, val, 10);  // a scan
  int kept = 0;
  for (u64 k = 0; k < 5; k++) kept += arc.get(k) != nullptr;
  CHECK_EQ(kept, 5);  // LRU would have lost all five
  CHECK(arc.stats().bytes <= 100);
}
