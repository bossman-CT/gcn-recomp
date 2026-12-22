// The quantised paired-single loads and stores (psq_load, psq_store in runtime/recomp.h)
// against the runtime's earlier out-of-line helpers, kept here verbatim as the reference.
// Every GQR type, every scale, both W forms; every 8-bit and 16-bit value for the loads,
// and for the stores the edge values (zeros, infinities, NaNs, denormals, the clamp bounds
// and the halves around them) plus a few million random doubles. A difference in any bit
// of a result, or in any byte of memory, fails.
//
// Build and run (from the gcn-recomp folder), with the flags the generated code uses:
//   clang++ -std=c++17 -O2 -fno-strict-aliasing -fwrapv -ffp-contract=off -Iruntime
//           tests/psq_test.cpp runtime/psq_tables.cpp runtime/mem.cpp -o psq_test && ./psq_test
// or `ninja gcn_psq_test` in a game's build folder, then run build/gcn_psq_test.
#include "recomp.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

// ---- what recomp.h needs from the runtime: plain memory, no MMIO, no page table ----
static std::vector<uint8_t> g_ram(1 << 20);
uint8_t* g_mem;  // guest offset 0 at g_ram[0]; the test only uses 0x80000000 + small offsets
uint8_t g_gp_buf[64];
uint32_t g_gp_len;
extern "C" {
void gp_flush_line(void) { g_gp_len = 0; }
uint32_t vm_translate(uint32_t ea, int) { return ea & 0x3FFFFFFFu; }
uint32_t mmio_read32(uint32_t) { abort(); }
uint16_t mmio_read16(uint32_t) { abort(); }
uint8_t mmio_read8(uint32_t) { abort(); }
void mmio_write32(uint32_t, uint32_t) { abort(); }
void mmio_write16(uint32_t, uint16_t) { abort(); }
void mmio_write8(uint32_t, uint8_t) { abort(); }
}

// ---- the reference: the runtime's helpers before they were made inline ----
namespace ref {
static const float* pow2_table() {
    static float t[128];
    static bool init = [] {
        for (int n = -64; n < 64; n++) t[n + 64] = ldexpf(1.0f, n);
        return true;
    }();
    (void)init;
    return t;
}
static inline float pow2(int n) { return pow2_table()[n + 64]; }

static inline double dequant(uint32_t type, int scale, uint32_t ea, int idx) {
    float s = pow2(-scale);
    switch (type) {
    case 4: return (double)((float)(uint8_t)LD8(ea + idx) * s);
    case 5: return (double)((float)(uint16_t)LD16(ea + idx * 2) * s);
    case 6: return (double)((float)(int8_t)LD8(ea + idx) * s);
    case 7: return (double)((float)(int16_t)LD16(ea + idx * 2) * s);
    default: return LDF32(ea + idx * 4);
    }
}

__attribute__((noinline)) void psq_load_quantised(CPU* c, uint32_t ea, int frd, int w, int gqr) {
    uint32_t g = c->gqr[gqr];
    uint32_t type = (g >> 16) & 7;
    int scale = (int)((g >> 24) & 0x3F);
    if (scale & 0x20) scale -= 64;
    double p0 = dequant(type, scale, ea, 0);
    double p1 = w ? 1.0 : dequant(type, scale, ea, 1);
    c->f[frd].d = p0;
    c->ps1[frd] = p1;
}

static inline void quant_store(uint32_t type, int scale, uint32_t ea, int idx, double v) {
    float f = (float)v * pow2(scale);
    auto clampi = [](float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); };
    switch (type) {
    case 4: ST8(ea + idx, (uint8_t)(int)clampi(f, 0, 255)); break;
    case 5: ST16(ea + idx * 2, (uint16_t)(int)clampi(f, 0, 65535)); break;
    case 6: ST8(ea + idx, (uint8_t)(int8_t)(int)clampi(f, -128, 127)); break;
    case 7: ST16(ea + idx * 2, (uint16_t)(int16_t)(int)clampi(f, -32768, 32767)); break;
    default: STF32(ea + idx * 4, v); break;
    }
}

__attribute__((noinline)) void psq_store_quantised(CPU* c, uint32_t ea, int frs, int w, int gqr) {
    uint32_t g = c->gqr[gqr];
    uint32_t type = g & 7;
    int scale = (int)((g >> 8) & 0x3F);
    if (scale & 0x20) scale -= 64;
    quant_store(type, scale, ea, 0, c->f[frs].d);
    if (!w) quant_store(type, scale, ea, 1, c->ps1[frs]);
}

void psq_load(CPU* c, uint32_t ea, int frd, int w, int gqr) {
    if (LIKELY(((c->gqr[gqr] >> 16) & 7) < 4)) {
        c->f[frd].d = LDF32(ea);
        c->ps1[frd] = w ? 1.0 : LDF32(ea + 4);
        return;
    }
    psq_load_quantised(c, ea, frd, w, gqr);
}
void psq_store(CPU* c, uint32_t ea, int frs, int w, int gqr) {
    if (LIKELY((c->gqr[gqr] & 7) < 4)) {
        STF32(ea, c->f[frs].d);
        if (!w) STF32(ea + 4, c->ps1[frs]);
        return;
    }
    psq_store_quantised(c, ea, frs, w, gqr);
}
}  // namespace ref

// The new ones, kept out of line so each test call goes through the real inline body once.
__attribute__((noinline)) static void new_load(CPU* c, uint32_t ea, int frd, int w, int gqr) { psq_load(c, ea, frd, w, gqr); }
__attribute__((noinline)) static void new_store(CPU* c, uint32_t ea, int frs, int w, int gqr) { psq_store(c, ea, frs, w, gqr); }

static uint64_t bits(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static uint64_t g_checks, g_fails;
static void fail(const char* what, uint32_t gqr, uint64_t in, uint64_t a, uint64_t b) {
    if (g_fails++ < 20)
        fprintf(stderr, "FAIL %s gqr %08X input %016llX: old %016llX new %016llX\n", what, gqr, (unsigned long long)in,
                (unsigned long long)a, (unsigned long long)b);
}

constexpr uint32_t kEa = 0x80001000u;    // where the element pair sits
constexpr uint32_t kOff = kEa & 0x3FFFFFFFu;
constexpr int kGuard = 16;               // bytes around it that must stay untouched

// One load of 8 bytes of memory through GQR value g, old against new.
static void check_load(uint32_t g, const uint8_t* bytes, int w, uint64_t tag) {
    CPU a{}, b{};
    a.gqr[3] = b.gqr[3] = g;
    memcpy(&g_ram[kOff], bytes, 8);
    ref::psq_load(&a, kEa, 5, w, 3);
    new_load(&b, kEa, 5, w, 3);
    g_checks++;
    if (bits(a.f[5].d) != bits(b.f[5].d)) fail("load ps0", g, tag, bits(a.f[5].d), bits(b.f[5].d));
    if (bits(a.ps1[5]) != bits(b.ps1[5])) fail("load ps1", g, tag, bits(a.ps1[5]), bits(b.ps1[5]));
}

// One store of the pair (v0, v1) through GQR value g, old against new; the memory around
// the pair is compared too.
static void check_store(uint32_t g, double v0, double v1, int w) {
    uint8_t ma[8 + 2 * kGuard], mb[8 + 2 * kGuard];
    for (int k = 0; k < 2; k++) {
        CPU c{};
        c.gqr[6] = g;
        c.f[9].d = v0;
        c.ps1[9] = v1;
        memset(&g_ram[kOff - kGuard], 0xA5, sizeof ma);
        if (k == 0) ref::psq_store(&c, kEa, 9, w, 6);
        else new_store(&c, kEa, 9, w, 6);
        memcpy(k == 0 ? ma : mb, &g_ram[kOff - kGuard], sizeof ma);
    }
    g_checks++;
    if (memcmp(ma, mb, sizeof ma)) {
        uint64_t a, b;
        memcpy(&a, ma + kGuard, 8);
        memcpy(&b, mb + kGuard, 8);
        fail(w ? "store w1" : "store", g, bits(v0) ^ (bits(v1) * 3), a, b);
    }
}

int main() {
    g_mem = g_ram.data();
    std::mt19937_64 rng(189192);

    // Loads: every type and scale, both W forms. The integer types see every value of an
    // element (both elements vary); the float types see edge and random patterns.
    for (uint32_t type = 0; type < 8; type++)
        for (uint32_t scale = 0; scale < 64; scale++)
            for (int w = 0; w < 2; w++) {
                const uint32_t g = (scale << 24) | (type << 16) | 0x0000A5A5u;  // the store half is noise
                uint8_t m[8];
                if (type == 4 || type == 6) {
                    for (uint32_t v = 0; v < 256; v++) {
                        m[0] = (uint8_t)v; m[1] = (uint8_t)(255 - v); m[2] = m[3] = 0x77;
                        check_load(g, m, w, v);
                    }
                } else if (type == 5 || type == 7) {
                    for (uint32_t v = 0; v < 65536; v++) {
                        m[0] = (uint8_t)(v >> 8); m[1] = (uint8_t)v;
                        m[2] = (uint8_t)~v; m[3] = (uint8_t)(v >> 3);
                        check_load(g, m, w, v);
                    }
                } else {
                    static const uint32_t edges[] = {0, 0x80000000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFC00001u,
                                                     0x7F800001u, 0x00000001u, 0x807FFFFFu, 0x00800000u, 0x3F800000u, 0x4B7FFFFFu};
                    for (uint32_t x : edges)
                        for (uint32_t y : edges) {
                            m[0] = x >> 24; m[1] = x >> 16; m[2] = x >> 8; m[3] = x;
                            m[4] = y >> 24; m[5] = y >> 16; m[6] = y >> 8; m[7] = y;
                            check_load(g, m, w, ((uint64_t)x << 32) | y);
                        }
                    for (int i = 0; i < 2000; i++) {
                        const uint64_t r = rng();
                        memcpy(m, &r, 8);
                        check_load(g, m, w, r);
                    }
                }
            }

    // Stores: every type and scale, both W forms, over edge values and random doubles.
    std::vector<double> vals = {0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 1.5, -1.5, 2.5, -2.5, 0.49999997, 0.99999994,
                                127.0, 127.5, 127.99999, 128.0, 128.5, -128.0, -128.5, -129.0, -127.5,
                                255.0, 255.5, 255.99998, 256.0, 256.5, 32767.0, 32767.5, 32768.0, -32768.0, -32768.5,
                                -32769.0, 65535.0, 65535.5, 65536.0, 65537.0, 1e10, -1e10, 3.4e38, -3.4e38, 1e39, -1e39,
                                1e300, -1e300, 1e-39, -1e-39, 1e-45, 4.9e-324, -4.9e-324, 2.2250738585072014e-308,
                                std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
                                std::numeric_limits<double>::quiet_NaN(), -std::numeric_limits<double>::quiet_NaN()};
    {
        const uint64_t snan = 0x7FF0000000000001ull, nan_pay = 0xFFF8DEADBEEF0001ull;
        double d;
        memcpy(&d, &snan, 8); vals.push_back(d);
        memcpy(&d, &nan_pay, 8); vals.push_back(d);
        // Every clamp bound and its float neighbours, at every power-of-two scale.
        const float bounds[] = {0.0f, 127.0f, 128.0f, 255.0f, 256.0f, 32767.0f, 32768.0f, 65535.0f, 65536.0f};
        for (float bnd : bounds)
            for (float s : {1.0f, -1.0f}) {
                const float x = bnd * s;
                vals.push_back(nextafterf(x, -1e30f));
                vals.push_back(nextafterf(x, 1e30f));
                vals.push_back(x - 0.5f);
                vals.push_back(x + 0.5f);
            }
    }
    for (uint32_t type = 0; type < 8; type++)
        for (uint32_t scale = 0; scale < 64; scale++) {
            const uint32_t g = (scale << 8) | type | 0xA5A50000u;  // the load half is noise
            for (int w = 0; w < 2; w++) {
                for (double v0 : vals)
                    for (double v1 : {vals[0], vals[5], vals[12], vals[vals.size() - 1], v0})
                        check_store(g, v0, v1, w);
                // Random doubles in the range the scaled values land in, and random bits.
                for (int i = 0; i < 4000; i++) {
                    std::uniform_real_distribution<double> u(-70000.0, 70000.0);
                    const double s = ldexp(1.0, -(int)((scale & 0x20) ? scale - 64 : scale));
                    check_store(g, u(rng) * s, u(rng) * s, w);
                    uint64_t r0 = rng(), r1 = rng();
                    double d0, d1;
                    memcpy(&d0, &r0, 8);
                    memcpy(&d1, &r1, 8);
                    check_store(g, d0, d1, w);
                }
            }
        }

    printf("psq_test: %llu checks, %llu failed\n", (unsigned long long)g_checks, (unsigned long long)g_fails);
    return g_fails ? 1 : 0;
}
