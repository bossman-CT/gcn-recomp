// The texture cache's palettes (runtime/gx/texture.cpp). A lookup keeps the hash of a CI4 or CI8
// palette for as long as the palette memory holds the same, so a change that it missed would draw
// a texture with an old palette. Named cases first, then random palette loads (whole, in part, the
// same again, over two lines), texel changes and lookups: each picture must be the one that the
// same texels give at an address the cache has never seen, which has nothing kept.
//
// Build and run (from the gcn-recomp folder):
//   clang++ -std=c++20 -O1 -g -Iruntime tests/texture_cache_test.cpp runtime/gx/texture.cpp
//     runtime/gx/texture_pack_file.cpp -o t && ./t
// or `ninja gcn_texture_cache_test` in a game's build folder, then run build/gcn_texture_cache_test.
#include "runtime.h"
#include "gx/render.h"
#include "gx/texture.h"
#include "gx/texture_pack.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>

// What texture.cpp needs of the rest of the runtime.
static std::vector<uint8_t> g_ram(0x02000000);
uint8_t* g_mem = g_ram.data();
uint32_t vm_translate(uint32_t, int) { abort(); }
namespace texpack {
bool dumping() { return false; }
void dump(const std::shared_ptr<gx::TexData>&) {}
}  // namespace texpack

using namespace gx;
static int g_bad = 0, g_checks = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { if (g_bad++ < 20) printf("line %d: %s\n", __LINE__, #c); } } while (0)

constexpr uint32_t kPal = 0x1000, kTex = 0x10000, kFresh = 0x100000;  // guest addresses
static std::mt19937 rng(1);
static uint32_t rnd(uint32_t n) { return rng() % n; }

static std::map<uint32_t, std::vector<std::vector<uint32_t>>> g_pictures;  // by texture id
static uint32_t lookup(const TexParams& p, size_t* made = nullptr) {
    std::vector<std::shared_ptr<TexData>> fresh;
    const TexLookup r = texture_lookup(p, fresh);
    for (const auto& t : fresh) g_pictures[t->id] = t->levels;
    if (made) *made = fresh.size();
    return r.id;
}
static uint32_t bytes_of(const TexParams& p) {
    uint32_t n = 0;
    for (uint32_t l = 0; l < p.levels; l++)
        n += texture_size_bytes(p.fmt, std::max(p.width >> l, 1u), std::max(p.height >> l, 1u));
    return n;
}
// Whether texture `id` shows what `p` holds now.
static bool shows(uint32_t id, const TexParams& p) {
    static uint32_t next = kFresh;
    TexParams f = p;
    f.addr = next;
    memcpy(g_mem + f.addr, g_mem + p.addr, bytes_of(p));
    next += (bytes_of(p) + 31) & ~31u;
    if (next > RAM_SIZE - 0x10000) { printf("the test ran out of fresh addresses\n"); exit(1); }
    return g_pictures[id] == g_pictures[lookup(f)];
}
static void put_palette(uint32_t bytes) { for (uint32_t i = 0; i < bytes; i++) g_mem[kPal + i] = (uint8_t)rng(); }

static void named_cases(uint32_t fmt) {
    const uint32_t entries = fmt == TF_CI4 ? 16 : 256, off = 512 * 6;
    const TexParams p{kTex, fmt, 32, 32, 1, off, 2};
    // Texels that use every entry but the last.
    for (uint32_t i = 0; i < bytes_of(p); i++)
        g_mem[kTex + i] = fmt == TF_CI4 ? (uint8_t)((i % 15) << 4 | (i + 7) % 15) : (uint8_t)(i % 255);
    g_frame_counter++;
    put_palette(entries * 2);
    size_t made;
    tlut_load(kPal, off, entries * 2);
    const uint32_t first = lookup(p, &made);
    CHECK(made == 1);
    CHECK(shows(first, p));
    CHECK(lookup(p, &made) == first && made == 0);  // nothing changed
    tlut_load(kPal, off, entries * 2);
    CHECK(lookup(p, &made) == first && made == 0);  // the same palette again

    // One used entry changes: a new hash, so another picture.
    const std::vector<uint8_t> old(g_mem + kPal, g_mem + kPal + entries * 2);
    g_mem[kPal + 2 * 5] ^= 0x55;
    CHECK(lookup(p) == first);  // not loaded yet: the palette memory is what counts
    tlut_load(kPal, off, entries * 2);
    const uint32_t second = lookup(p, &made);
    CHECK(second != first && made == 1);
    CHECK(shows(second, p));

    // Another change, through a load of that entry's 32 bytes only.
    g_mem[kPal + 2 * 5 + 1] ^= 0x2A;
    tlut_load(kPal, off, 32);
    const uint32_t third = lookup(p);
    CHECK(third != first && third != second);
    CHECK(shows(third, p));

    // The first palette again: its picture is still there.
    memcpy(g_mem + kPal, old.data(), old.size());
    tlut_load(kPal, off, entries * 2);
    CHECK(lookup(p, &made) == first && made == 0);

    // An entry that no texel uses changes: the same picture.
    g_mem[kPal + 2 * (entries - 1)] ^= 0xFF;
    tlut_load(kPal, off, entries * 2);
    CHECK(lookup(p, &made) == first && made == 0);
    // Then the texels begin to use it, with no palette load between.
    g_mem[kTex] = 0xFF;
    g_frame_counter++;
    const uint32_t uses = lookup(p);
    CHECK(uses != first);
    CHECK(shows(uses, p));
    // And it changes: the hash must follow the entries that are used now.
    g_mem[kPal + 2 * (entries - 1)] ^= 0x3C;
    tlut_load(kPal, off, entries * 2);
    const uint32_t last = lookup(p);
    CHECK(last != uses);
    CHECK(shows(last, p));

    // The next line's palette is another one.
    put_palette(512);
    tlut_load(kPal, off + 512, 512);
    CHECK(lookup(p, &made) == last && made == 0);
}

static void random_cases() {
    TexParams tex[12];
    for (uint32_t i = 0; i < 12; i++) {
        const uint32_t fmt = i % 6 == 5 ? TF_CI14X2 : i % 2 ? TF_CI8 : TF_CI4;
        tex[i] = {kTex + i * 0x1000, fmt, 8u << rnd(3), 8u << rnd(3), 1 + rnd(2), 512 * rnd(3), rnd(3)};
        for (uint32_t b = 0; b < bytes_of(tex[i]); b++) g_mem[tex[i].addr + b] = fmt == TF_CI14X2 && !(b & 1) ? rnd(4) : rng();
    }
    put_palette(0x2000);
    for (int step = 0; step < 6000; step++) {
        switch (rnd(4)) {
        case 0:  // a load: from one of a few palettes, so that old ones come back
            tlut_load(kPal + 32 * rnd(12), 32 * rnd(40), 32 << rnd(6));
            break;
        case 1:  // the palette in RAM changes, by one byte
            g_mem[kPal + rnd(0x400)] = (uint8_t)rng();
            break;
        case 2: {  // texels change; the cache reads them once a frame
            const TexParams& t = tex[rnd(12)];
            if (t.fmt != TF_CI14X2) g_mem[t.addr + rnd(bytes_of(t))] = (uint8_t)rng();
            g_frame_counter++;
            break;
        }
        default: break;
        }
        const TexParams& t = tex[rnd(12)];
        CHECK(shows(lookup(t), t));
        if (step % 64 == 0) texture_evict();
    }
}

int main() {
    named_cases(TF_CI4);
    named_cases(TF_CI8);
    random_cases();
    // A load at and past the end of the palette memory writes nothing outside it.
    tlut_load(kPal, 0x80000 - 32, 0x4000);
    tlut_load(kPal, 0x80000 + 512, 32);
    printf("%d checks, %d failed\n", g_checks, g_bad);
    return g_bad != 0;
}
