// The cryptography behind a netplay join code's secret (netplay.cpp, "the secret"): SHA-256
// (FIPS 180-4), HMAC-SHA-256 (RFC 2104) and PBKDF2 (RFC 8018), and nothing of our own but how
// they are put together. No library: these are short, and self_test() checks them against the
// published vectors.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace netplay_auth {

using Hash = std::array<uint8_t, 32>;

class Sha256 {
public:
    Sha256();
    void add(const void* data, size_t n);
    Hash done();

private:
    void block(const uint8_t* p);
    uint32_t h_[8];
    uint64_t len_ = 0;
    uint8_t tail_[64];
    size_t ntail_ = 0;
};

// HMAC-SHA-256, in parts. The key's two blocks are hashed once, so a copy of a keyed Hmac makes
// one more tag cheaply.
class Hmac {
public:
    Hmac(const void* key, size_t n);
    explicit Hmac(const Hash& key) : Hmac(key.data(), key.size()) {}
    void add(const void* data, size_t n) { inner_.add(data, n); }
    void add(const char* text);  // with its closing zero, so that two texts never run together
    Hash done();

private:
    Sha256 inner_, outer_;
};

// The first 32 bytes of PBKDF2-HMAC-SHA-256.
Hash pbkdf2(const std::string& password, const void* salt, size_t salt_n, uint32_t rounds);

// Whether two tags are equal, in a time that does not say where they part.
bool same(const uint8_t* a, const uint8_t* b, size_t n);

// Random bytes from the system's generator, fit for keys.
void random_bytes(void* out, size_t n);

// The published test vectors. False, with the one that failed on stderr, when one does not hold.
bool self_test();

}  // namespace netplay_auth
