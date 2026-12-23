// SHA-256, HMAC and PBKDF2 for netplay. See netplay_auth.h.
#include "netplay_auth.h"
#include <cstdio>
#include <cstring>
#include <random>

namespace netplay_auth {
namespace {

constexpr uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
inline uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
inline void put32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

}  // namespace

Sha256::Sha256()
    : h_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19} {}

void Sha256::block(const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = be32(p + 4 * i);
    for (int i = 16; i < 64; i++) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; i++) {
        const uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
}

void Sha256::add(const void* data, size_t n) {
    const uint8_t* p = (const uint8_t*)data;
    len_ += n;
    if (ntail_) {
        const size_t k = n < 64 - ntail_ ? n : 64 - ntail_;
        memcpy(tail_ + ntail_, p, k);
        ntail_ += k; p += k; n -= k;
        if (ntail_ < 64) return;
        block(tail_);
        ntail_ = 0;
    }
    for (; n >= 64; p += 64, n -= 64) block(p);
    if (n) memcpy(tail_, p, n);
    ntail_ = n;
}

Hash Sha256::done() {
    const uint64_t bits = len_ * 8;
    static const uint8_t pad[64] = {0x80};
    add(pad, ntail_ < 56 ? 56 - ntail_ : 120 - ntail_);
    uint8_t n[8];
    put32(n, (uint32_t)(bits >> 32));
    put32(n + 4, (uint32_t)bits);
    add(n, 8);
    Hash out;
    for (int i = 0; i < 8; i++) put32(out.data() + 4 * i, h_[i]);
    return out;
}

Hmac::Hmac(const void* key, size_t n) {
    uint8_t k[64] = {};
    if (n > 64) {
        Sha256 s;
        s.add(key, n);
        const Hash h = s.done();
        memcpy(k, h.data(), h.size());
    } else if (n) {
        memcpy(k, key, n);
    }
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; i++) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5c; }
    inner_.add(ipad, 64);
    outer_.add(opad, 64);
}
void Hmac::add(const char* text) { add(text, strlen(text) + 1); }
Hash Hmac::done() {
    const Hash in = inner_.done();
    outer_.add(in.data(), in.size());
    return outer_.done();
}

Hash pbkdf2(const std::string& password, const void* salt, size_t salt_n, uint32_t rounds) {
    const Hmac keyed(password.data(), password.size());
    Hmac first = keyed;
    first.add(salt, salt_n);
    const uint8_t one[4] = {0, 0, 0, 1};
    first.add(one, 4);
    Hash u = first.done(), out = u;
    for (uint32_t i = 1; i < rounds; i++) {
        Hmac h = keyed;
        h.add(u.data(), u.size());
        u = h.done();
        for (size_t k = 0; k < out.size(); k++) out[k] ^= u[k];
    }
    return out;
}

bool same(const uint8_t* a, const uint8_t* b, size_t n) {
    volatile uint8_t d = 0;
    for (size_t i = 0; i < n; i++) d = (uint8_t)(d | (a[i] ^ b[i]));
    return d == 0;
}

// std::random_device is the system's generator in the C++ libraries this is built with
// (rand_s on Windows, getrandom or /dev/urandom elsewhere).
void random_bytes(void* out, size_t n) {
    static std::random_device dev;
    uint8_t* p = (uint8_t*)out;
    while (n) {
        const uint32_t v = dev();
        const size_t k = n < 4 ? n : 4;
        memcpy(p, &v, k);
        p += k;
        n -= k;
    }
}

bool self_test() {
    auto hex = [](const Hash& h) {
        std::string s;
        char b[3];
        for (uint8_t x : h) { snprintf(b, sizeof b, "%02x", x); s += b; }
        return s;
    };
    bool ok = true;
    auto expect = [&](const char* what, const Hash& got, const char* want) {
        if (hex(got) == want) return;
        fprintf(stderr, "[netplay auth] FAILED: %s gives %s, not %s\n", what, hex(got).c_str(), want);
        ok = false;
    };
    // FIPS 180-4's examples, and a million 'a's (added in uneven pieces).
    { Sha256 s; expect("SHA-256 of nothing", s.done(), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"); }
    { Sha256 s; s.add("abc", 3); expect("SHA-256 of abc", s.done(), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"); }
    {
        const char* t = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
        Sha256 s; s.add(t, strlen(t));
        expect("SHA-256 of 56 letters", s.done(), "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    }
    {
        const std::string a(997, 'a');
        Sha256 s;
        size_t left = 1000000;
        while (left) { const size_t k = left < a.size() ? left : a.size(); s.add(a.data(), k); left -= k; }
        expect("SHA-256 of a million a", s.done(), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    }
    // RFC 4231, cases 1, 2 and 6 (a key longer than a block).
    { uint8_t k[20]; memset(k, 0x0b, 20); Hmac h(k, 20); h.add("Hi There", 8); expect("HMAC case 1", h.done(), "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"); }
    { Hmac h("Jefe", 4); h.add("what do ya want for nothing?", 28); expect("HMAC case 2", h.done(), "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"); }
    {
        uint8_t k[131]; memset(k, 0xaa, 131);
        const char* t = "Test Using Larger Than Block-Size Key - Hash Key First";
        Hmac h(k, 131); h.add(t, strlen(t));
        expect("HMAC case 6", h.done(), "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    }
    // RFC 7914, section 11: the first 32 of the 64 bytes.
    expect("PBKDF2 passwd, 1 round", pbkdf2("passwd", "salt", 4, 1), "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc");
    expect("PBKDF2 Password, 80000 rounds", pbkdf2("Password", "NaCl", 4, 80000), "4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56");
    return ok;
}

}  // namespace netplay_auth
