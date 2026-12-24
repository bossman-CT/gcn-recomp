// Texture packs' names, hashes and decoders (runtime/gx/texture_pack_file.cpp): the published
// xxHash64 values, the forms a file name can take, one picture in every format, and many
// damaged files, smaller levels that are not the picture's, and damaged files, which must be refused or decoded but never read or write out of bounds (build
// with -fsanitize=address to see that they do not).
//
// Build and run (from the gcn-recomp folder):
//   clang++ -std=c++20 -g -Iruntime tests/texture_pack_test.cpp runtime/gx/texture_pack_file.cpp -o t && ./t
// or `ninja gcn_texture_pack_test` in a game's build folder, then run build/gcn_texture_pack_test.
#include "gx/texture_pack.h"
#include <cstdio>
#include <cstring>
#include <random>

using namespace texpack;
static int g_bad = 0;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); g_bad++; } } while (0)

static void put32(std::vector<uint8_t>& v, size_t at, uint32_t x) { memcpy(&v[at], &x, 4); }
static void be32(std::vector<uint8_t>& v, uint32_t x) { for (int s = 24; s >= 0; s -= 8) v.push_back(x >> s); }

// A DDS with every level's bytes set to its number, plus one.
static std::vector<uint8_t> dds(Format f, uint32_t w, uint32_t h, uint32_t levels, const char* fourcc, uint32_t dxgi) {
    std::vector<uint8_t> v(fourcc && !strcmp(fourcc, "DX10") ? 148 : 128);
    memcpy(&v[0], "DDS ", 4);
    put32(v, 4, 124); put32(v, 8, 0x21007); put32(v, 12, h); put32(v, 16, w); put32(v, 28, levels); put32(v, 76, 32);
    if (fourcc) {
        put32(v, 80, 4);
        memcpy(&v[84], fourcc, 4);
        if (v.size() == 148) { put32(v, 128, dxgi); put32(v, 132, 3); put32(v, 140, 1); }
    } else {  // BGRA
        put32(v, 80, 0x41); put32(v, 88, 32); put32(v, 92, 0xFF0000); put32(v, 96, 0xFF00); put32(v, 100, 0xFF); put32(v, 104, 0xFF000000);
    }
    for (uint32_t l = 0; l < levels; l++)
        v.insert(v.end(), level_bytes(f, std::max(w >> l, 1u), std::max(h >> l, 1u)), (uint8_t)(l + 1));
    return v;
}

// A PNG of one colour, stored rather than compressed.
static std::vector<uint8_t> png(uint32_t w, uint32_t h, uint32_t claim_w) {
    std::vector<uint8_t> v{137, 80, 78, 71, 13, 10, 26, 10};
    auto chunk = [&](const char* type, const std::vector<uint8_t>& d) {
        be32(v, (uint32_t)d.size());
        v.insert(v.end(), type, type + 4);
        v.insert(v.end(), d.begin(), d.end());
        be32(v, 0);  // the checksum, which the reader skips
    };
    std::vector<uint8_t> ihdr;
    be32(ihdr, claim_w); be32(ihdr, h);
    for (int b : {8, 6, 0, 0, 0}) ihdr.push_back((uint8_t)b);
    chunk("IHDR", ihdr);
    std::vector<uint8_t> raw;
    for (uint32_t y = 0; y < h; y++) {
        raw.push_back(0);
        for (uint32_t x = 0; x < w; x++) for (int c : {10, 20, 30, 40}) raw.push_back((uint8_t)c);
    }
    std::vector<uint8_t> z{0x78, 1, 1, (uint8_t)raw.size(), (uint8_t)(raw.size() >> 8), (uint8_t)~raw.size(), (uint8_t)(~raw.size() >> 8)};
    z.insert(z.end(), raw.begin(), raw.end());
    be32(z, 0);
    chunk("IDAT", z);
    chunk("IEND", {});
    return v;
}

// A block of one colour in any format (565 for BC1 to BC3, the top 7 bits for BC7), or 4 texels.
static std::vector<uint8_t> solid(Format f, int cr, int cg, int cb, int ca) {
    if (f == Format::RGBA8) return {(uint8_t)cr, (uint8_t)cg, (uint8_t)cb, (uint8_t)ca};
    std::vector<uint8_t> b(f == Format::BC1 ? 8 : 16);
    if (f == Format::BC7) {  // mode 5
        int at = 0;
        auto put = [&](int v, int n) { for (int i = 0; i < n; i++, at++) b[at / 8] |= (v >> i & 1) << at % 8; };
        put(1 << 5, 8);
        for (int c : {cr, cg, cb}) { put(c >> 1, 7); put(c >> 1, 7); }
        put(ca, 8); put(ca, 8);
        return b;
    }
    const int v = cr >> 3 << 11 | cg >> 2 << 5 | cb >> 3;
    uint8_t* c = &b[b.size() - 8];
    c[0] = c[2] = (uint8_t)v;
    c[1] = c[3] = (uint8_t)(v >> 8);
    if (f == Format::BC2) memset(&b[0], ca >> 4 | ca >> 4 << 4, 8);
    if (f == Format::BC3) b[0] = b[1] = (uint8_t)ca;
    return b;
}
struct Colour { int r, g, b, a; };
// A 32 x 32 picture with a colour for each level.
static Image picture(Format f, std::vector<Colour> levels) {
    Image im;
    im.format = f;
    for (size_t l = 0; l < levels.size(); l++) {
        const uint32_t side = 32u >> l;
        const auto b = solid(f, levels[l].r, levels[l].g, levels[l].b, levels[l].a);
        im.levels.push_back({side, side, im.data.size(), level_bytes(f, side, side)});
        for (size_t n = 0; n < im.levels[l].size; n += b.size()) im.data.insert(im.data.end(), b.begin(), b.end());
    }
    return im;
}
// The levels that are left, and why the rest went.
static size_t left(Image im, const char* want, bool arbitrary = false) {
    const char* why = drop_bad_levels(im, arbitrary);
    CHECK(!why == !want && (!why || !strcmp(why, want)));
    CHECK(im.data.size() == im.levels.back().offset + im.levels.back().size);
    return im.levels.size();
}

static void test_levels() {
    for (Format f : {Format::RGBA8, Format::BC1, Format::BC2, Format::BC3, Format::BC7}) {
        const Colour lit{200, 120, 60, 255}, none{0, 0, 0, 0}, dim{12, 8, 8, 255};
        // BC1's black block is all zero, which counts as empty.
        const Colour black = f == Format::BC1 ? Colour{0, 0, 8, 255} : Colour{0, 0, 0, 255};
        CHECK(left(picture(f, {lit, lit, lit, lit, lit, lit}), nullptr) == 6);
        CHECK(left(picture(f, {lit, black, black, black}), "black") == 1);
        CHECK(left(picture(f, {lit, lit, lit, black, black, black}), "black") == 3);
        CHECK(left(picture(f, {lit, black, lit}), "black") == 1);
        CHECK(left(picture(f, {lit, black, black}), nullptr, true) == 3);  // "_arb": as it is
        CHECK(left(picture(f, {black, black, black}), nullptr) == 3);      // a black picture
        CHECK(left(picture(f, {dim, dim, dim, dim}), nullptr) == 4);        // a dark one
        CHECK(left(picture(f, {dim, dim, {8, 4, 8, 255}, {8, 4, 0, 255}}), nullptr) == 4);
        if (f != Format::BC1) CHECK(left(picture(f, {dim, black, black}), "black") == 1);
        CHECK(left(picture(f, {{200, 120, 60, 255}, {140, 84, 42, 255}, {98, 59, 29, 255}, {69, 41, 20, 255}, {48, 29, 14, 255}, {34, 20, 10, 255}}), nullptr) == 6);
        CHECK(left(picture(f, {{16, 16, 200, 255}, {240, 240, 16, 255}}), "of other colours") == 1);
        if (f == Format::RGBA8 || f == Format::BC2 || f == Format::BC3) {
            CHECK(left(picture(f, {lit, none, none}), "empty") == 1);
            CHECK(left(picture(f, {lit, none, none}), "empty", true) == 1);
        }
        if (f == Format::BC1) continue;  // it has no more than one bit of alpha
        CHECK(left(picture(f, {lit, {200, 120, 60, 0}}), "see-through") == 1);
        CHECK(left(picture(f, {{200, 120, 60, 128}, {200, 120, 60, 128}}), nullptr) == 2);
        CHECK(left(picture(f, {{200, 120, 60, 0}, {200, 120, 60, 0}}), nullptr) == 2);
        CHECK(left(picture(f, {{200, 120, 60, 0}, {4, 4, 4, 0}}), "black") == 1);  // a game that ignores alpha
    }
    // Black dots, lines and stars: what a small level makes of them is not a mismatch, and the
    // colour of texels that nobody sees does not count.
    const auto draw = [](auto&& colour) {
        Image im;
        im.format = Format::RGBA8;
        for (uint32_t side = 256, step = 1; side; side /= 2, step *= 2) {
            im.levels.push_back({side, side, im.data.size(), (size_t)side * side * 4});
            for (uint32_t y = 0; y < side; y++)
                for (uint32_t x = 0; x < side; x++) {
                    const Colour c = colour(x * step, y * step, step);
                    for (int v : {c.r, c.g, c.b, c.a}) im.data.push_back((uint8_t)v);
                }
        }
        return im;
    };
    // Every other column, averaged from the second level on.
    CHECK(left(draw([](uint32_t x, uint32_t, uint32_t step) { const int v = step > 1 ? 128 : x & 1 ? 255 : 0; return Colour{v, v, v, 255}; }), nullptr) == 9);
    // Columns 16 apart, which a coarse look can see all of or none of.
    CHECK(left(draw([](uint32_t x, uint32_t, uint32_t step) { const int v = step >= 16 ? 16 : x % 16 < step ? 255 / (int)step : 0; return Colour{v, v, v, 255}; }), nullptr) == 9);
    // A night sky: dark in the mean, with bright stars, and black where the smaller ones should be.
    const auto stars = [](uint32_t x, uint32_t y) { return x % 8 == 5 && y % 8 == 1 ? 255 : 0; };
    CHECK(left(draw([&](uint32_t x, uint32_t y, uint32_t step) { const int v = step == 1 ? stars(x, y) : 4; return Colour{v, v, v, 255}; }), nullptr) == 9);
    CHECK(left(draw([&](uint32_t x, uint32_t y, uint32_t step) { const int v = step == 1 ? stars(x, y) : 0; return Colour{v, v, v, 255}; }), "black") == 1);
    // Fewer of them: the mean is next to nothing.
    const auto few = [](uint32_t x, uint32_t y, uint32_t step) { return step == 1 && x % 32 == 5 && y % 32 == 9 ? 255 : 0; };
    CHECK(left(draw([&](uint32_t x, uint32_t y, uint32_t step) { const int v = few(x, y, step); return Colour{v, v, v, 255}; }), "black") == 1);
    CHECK(left(draw([&](uint32_t x, uint32_t y, uint32_t step) { const int v = std::max(few(x, y, step), 1); return Colour{v, v, v, 255}; }), nullptr) == 9);
    // A dark picture with nothing bright, and black below it.
    CHECK(left(draw([](uint32_t x, uint32_t, uint32_t step) { const int v = step == 1 && x % 32 == 5 ? 40 : 0; return Colour{v, v, v, 255}; }), nullptr) == 9);
    // A cut-out: white where nobody sees it in the first level, black there in the others.
    CHECK(left(draw([](uint32_t x, uint32_t, uint32_t step) { return x < 64 ? Colour{40, 160, 40, 255} : step > 1 ? Colour{0, 0, 0, 0} : Colour{255, 255, 255, 0}; }), nullptr) == 9);

    // The last levels, a texel or two, as they come.
    CHECK(left(draw([](uint32_t, uint32_t, uint32_t step) { const int v = step < 128 ? 200 : 0; return Colour{v, v, v, 255}; }), nullptr) == 9);
    CHECK(left(draw([](uint32_t, uint32_t, uint32_t step) { const int v = step < 64 ? 200 : 0; return Colour{v, v, v, 255}; }), "black") == 6);

    // Texels: BC1's see-through one, BC2's and BC3's alpha, and what probe_levels takes.
    uint8_t t[16][4];
    const uint8_t holes[8] = {0, 0, 0xFF, 0xFF, 0xE4, 0, 0, 0};  // black, white, grey, nothing
    decode_block(Format::BC1, holes, t);
    CHECK(t[0][0] == 0 && t[0][3] == 255 && t[1][0] == 255 && t[2][0] == 127 && t[2][3] == 255 && t[3][0] == 0 && t[3][3] == 0);
    uint8_t deep[16] = {200, 100, 0x88, 0xC6, 0xFA, 0x88, 0xC6, 0xFA};  // alpha 0, 1, 2, 3, 4, 5, 6, 7 twice
    decode_block(Format::BC3, deep, t);
    CHECK(t[0][3] == 200 && t[1][3] == 100 && t[2][3] == 186 && t[7][3] == 114 && t[8][3] == 200);
    decode_block(Format::BC7, std::vector<uint8_t>(16).data(), t);  // no mode: nothing
    CHECK(t[5][0] == 0 && t[5][3] == 0);
    Image im = picture(Format::BC7, {{200, 120, 60, 255}, {40, 50, 60, 70}, {0, 0, 0, 255}});
    probe_levels(im);
    CHECK(im.probes.size() == 3 * kProbes && im.probes[3].rgba[0] >> 1 == 100 && im.probes[kProbes + 5].rgba[3] == 70 && im.probes[2 * kProbes].rgba[1] == 0);
}

int main() {
    test_levels();
    auto hash = [](const char* s) { return xxh64(s, strlen(s)); };
    CHECK(hash("") == 0xEF46DB3751D8E999ull);
    CHECK(hash("a") == 0xD24EC4F1A98C6E5Bull);
    CHECK(hash("abc") == 0x44BC2CF5AD770999ull);
    CHECK(hash("Nobody inspects the spammish repetition") == 0xFBCEA83C8A378BF1ull);

    std::string key;
    int mip;
    bool arb;
    CHECK(parse_stem("tex1_256x256_m_efef240984783a47_14", key, mip, arb) && key == "256x256_efef240984783a47_14" && !mip && !arb);
    CHECK(parse_stem("tex1_256x256_m_efef240984783a47_14_mip3", key, mip, arb) && mip == 3);
    CHECK(parse_stem("tex1_128x32_m_acb0eea2ba61e548_2_arb", key, mip, arb) && arb && key == "128x32_acb0eea2ba61e548_2");
    CHECK(parse_stem("tex1_48x51_53403146169829a2_$_9", key, mip, arb) && key == "48x51_53403146169829a2_$_9");
    CHECK(parse_stem("tex1_48x51_53403146169829a2_00000000000000ff_9", key, mip, arb) && key == "48x51_53403146169829a2_00000000000000ff_9");
    for (const char* bad : {"", "tex1", "tex1_", "tex1_8x8", "tex1_8x8_m", "tex1_8x8_m_", "tex1_8x_53403146169829a2_9", "tex1_x8_53403146169829a2_9",
                            "tex1_8x8_5340_9", "tex1_8x8_53403146169829a2", "tex1_8x8_53403146169829a2_", "tex1_8x8_53403146169829a2_9_mip",
                            "tex1_8x8_53403146169829a2_9_mipx", "tex1_8x8_53403146169829a2_9_copy", "tex1_99999x8_53403146169829a2_9", "tex2_8x8_53403146169829a2_9"})
        CHECK(!parse_stem(bad, key, mip, arb));

    // An indexed texture: the palette's part from the lowest entry used to the highest.
    const uint8_t texels[4] = {0x35, 0x55, 0x43, 0x33};
    uint8_t palette[32];
    for (int i = 0; i < 32; i++) palette[i] = (uint8_t)(i * 7);
    const Name n = name_of(8, 8, 1, false, texels, 4, palette, 32);
    CHECK(n.has_palette && n.hash == xxh64(texels, 4) && n.palette == xxh64(palette + 6, 6));
    CHECK(parse_stem(stem_of(n), key, mip, arb) && key == key_of(n, false, false));
    const Name m = name_of(14, 64, 32, true, texels, 4, nullptr, 0);
    CHECK(!m.has_palette && stem_of(m).compare(0, 13, "tex1_64x32_m_") == 0);
    CHECK(parse_stem(stem_of(m), key, mip, arb) && key == key_of(m, false, false));

    Image im;
    std::string why;
    struct { Format f; const char* cc; uint32_t dxgi; } forms[] = {{Format::BC1, "DXT1", 0}, {Format::BC2, "DXT3", 0}, {Format::BC3, "DXT5", 0},
        {Format::BC1, "DX10", 71}, {Format::BC3, "DX10", 77}, {Format::BC7, "DX10", 98}, {Format::BC7, "DX10", 99}, {Format::RGBA8, "DX10", 28}, {Format::RGBA8, nullptr, 0}};
    std::vector<std::vector<uint8_t>> files;
    for (auto& f : forms) {
        files.push_back(dds(f.f, 20, 12, 5, f.cc, f.dxgi));
        const bool ok = decode(files.back().data(), files.back().size(), im, why);
        CHECK(ok && im.format == f.f && im.levels.size() == 5 && im.levels[4].w == 1 && im.levels[2].h == 3);
        if (ok) for (size_t l = 0; l < 5; l++) CHECK(im.data[im.levels[l].offset] == l + 1 && im.data[im.levels[l].offset + im.levels[l].size - 1] == l + 1);
    }
    auto cut = files[0];
    cut.resize(cut.size() - 1);  // the last level is not whole
    CHECK(decode(cut.data(), cut.size(), im, why) && im.levels.size() == 4);
    cut.resize(140);
    CHECK(!decode(cut.data(), cut.size(), im, why));
    CHECK(!decode(dds(Format::BC1, 8, 8, 1, "ATI2", 0).data(), 160, im, why));
    // Without the header's flag for smaller levels there is one, whatever the count says; with
    // the flag and no count, a full set.
    auto odd = files[0];
    put32(odd, 8, 0x1007);
    CHECK(decode(odd.data(), odd.size(), im, why) && im.levels.size() == 1);
    odd = files[0];
    put32(odd, 28, 0);
    CHECK(decode(odd.data(), odd.size(), im, why) && im.levels.size() == 5);
    // 24 bits a pixel, blue first and red first, with a second level.
    for (bool red_first : {false, true}) {
        auto v = dds(Format::RGBA8, 3, 2, 0, nullptr, 0);
        put32(v, 28, 2); put32(v, 80, 0x40); put32(v, 88, 24); put32(v, 104, 0);
        if (red_first) { put32(v, 92, 0xFF); put32(v, 100, 0xFF0000); }
        for (int i = 1; i <= 21; i++) v.push_back((uint8_t)i);
        CHECK(decode(v.data(), v.size(), im, why) && im.format == Format::RGBA8 && im.levels.size() == 2 && im.data.size() == 28);
        CHECK(im.data[red_first ? 0 : 2] == 1 && im.data[1] == 2 && im.data[3] == 255 && im.data[24 + (red_first ? 0 : 2)] == 19);
        v.pop_back();
        CHECK(decode(v.data(), v.size(), im, why) && im.levels.size() == 1);
        files.push_back(v);
    }

    auto big = files[0];
    put32(big, 16, 60000);
    CHECK(!decode(big.data(), big.size(), im, why) && why.find("over the limit") != std::string::npos);

    files.push_back(png(9, 5, 9));
    CHECK(decode(files.back().data(), files.back().size(), im, why) && im.levels.size() == 1 && im.levels[0].w == 9 && im.levels[0].h == 5 &&
          im.data[0] == 10 && im.data[im.data.size() - 1] == 40);
    const auto huge = png(9, 5, 2000000000);
    CHECK(!decode(huge.data(), huge.size(), im, why) && why.find("over the limit") != std::string::npos);
    CHECK(!decode(nullptr, 0, im, why));
    CHECK(!decode((const uint8_t*)"GIF89a..", 8, im, why));

    // A dumped picture reads back as it was.
    std::vector<uint8_t> art(37 * 21 * 4);
    for (size_t i = 0; i < art.size(); i++) art[i] = (uint8_t)(i * i >> 5);
    CHECK(encode_png("texture_pack_test.png", art.data(), 37, 21));
    std::vector<uint8_t> back(1 << 16);
    if (FILE* f = fopen("texture_pack_test.png", "rb")) {
        back.resize(fread(back.data(), 1, back.size(), f));
        fclose(f);
    }
    remove("texture_pack_test.png");
    CHECK(decode(back.data(), back.size(), im, why) && im.data == art);

    // Damage: cut at every length, and random bytes changed.
    std::mt19937 rng(1);
    unsigned long long tried = 0, read = 0;
    for (const auto& f : files) {
        for (size_t len = 0; len < f.size(); len++) {
            const std::vector<uint8_t> part(f.begin(), f.begin() + len);
            read += decode(part.data(), part.size(), im, why), tried++;
        }
        for (int i = 0; i < 20000; i++) {
            auto x = f;
            for (int k = 1 + rng() % 4; k > 0; k--) x[rng() % (rng() & 1 ? x.size() : std::min<size_t>(x.size(), 160))] = (uint8_t)rng();
            read += decode(x.data(), x.size(), im, why), tried++;
        }
    }
    // Damage in the blocks: every picture that decodes can be looked at.
    for (int i = 0; i < 4000; i++) {
        auto x = files[i % files.size()];
        for (size_t k = 148; k < x.size(); k++) x[k] = (uint8_t)rng();
        if (!decode(x.data(), x.size(), im, why)) continue;
        drop_bad_levels(im, false);
        probe_levels(im);
        CHECK(im.probes.size() == im.levels.size() * kProbes);
    }
    printf("%llu damaged files, %llu of them still a picture\n", tried, read);
    printf(g_bad ? "%d FAILED\n" : "all passed\n", g_bad);
    return g_bad != 0;
}
