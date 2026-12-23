// Texture packs' names, hashes and decoders (runtime/gx/texture_pack_file.cpp): the published
// xxHash64 values, the forms a file name can take, one picture in every format, and many
// damaged files, which must be refused or decoded but never read or write out of bounds (build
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

int main() {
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
    // A smaller level with nothing in it goes, and the ones after it. A picture that is
    // empty from the top stays as it is.
    CHECK(decode(files[0].data(), files[0].size(), im, why) && !drop_empty_levels(im) && im.levels.size() == 5);
    std::fill_n(im.data.begin() + (ptrdiff_t)im.levels[2].offset, im.levels[2].size, (uint8_t)0);
    const size_t kept = im.levels[2].offset;
    CHECK(drop_empty_levels(im) && im.levels.size() == 2 && im.data.size() == kept && !drop_empty_levels(im));
    CHECK(decode(files[0].data(), files[0].size(), im, why));
    std::fill(im.data.begin(), im.data.end(), (uint8_t)0);
    CHECK(!drop_empty_levels(im) && im.levels.size() == 5);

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
    printf("%llu damaged files, %llu of them still a picture\n", tried, read);
    printf(g_bad ? "%d FAILED\n" : "all passed\n", g_bad);
    return g_bad != 0;
}
