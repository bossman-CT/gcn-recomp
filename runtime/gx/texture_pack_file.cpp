// Texture packs: the names of files, and what is in them. No threads, no GL, and nothing of
// the rest of the runtime, so that tests/texture_pack_test.cpp can run it alone.
#include "texture_pack.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>

// PNG only, from memory, and no picture over kMaxSide a side.
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_MAX_DIMENSIONS 8192
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "../../third_party/stb/stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#define STBI_WRITE_NO_STDIO
#include "../../third_party/stb/stb_image_write.h"
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace texpack {

static_assert(kMaxSide == STBI_MAX_DIMENSIONS);

// ---------------------------------------------------------------------------
// Names
// ---------------------------------------------------------------------------

static uint64_t rd64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }  // hosts are little-endian
static uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rotl(uint64_t v, int n) { return (v << n) | (v >> (64 - n)); }

// xxHash64, written from the published description of the algorithm.
uint64_t xxh64(const void* data, size_t n, uint64_t seed) {
    constexpr uint64_t P1 = 0x9E3779B185EBCA87ull, P2 = 0xC2B2AE3D27D4EB4Full, P3 = 0x165667B19E3779F9ull,
                       P4 = 0x85EBCA77C2B2AE63ull, P5 = 0x27D4EB2F165667C5ull;
    const uint8_t* p = (const uint8_t*)data;
    const uint8_t* const end = p + n;
    auto round = [](uint64_t acc, uint64_t lane) { return rotl(acc + lane * P2, 31) * P1; };
    uint64_t h;
    if (n >= 32) {
        uint64_t a = seed + P1 + P2, b = seed + P2, c = seed, d = seed - P1;
        for (; end - p >= 32; p += 32) {
            a = round(a, rd64(p));
            b = round(b, rd64(p + 8));
            c = round(c, rd64(p + 16));
            d = round(d, rd64(p + 24));
        }
        h = rotl(a, 1) + rotl(b, 7) + rotl(c, 12) + rotl(d, 18);
        for (uint64_t v : {a, b, c, d}) h = (h ^ round(0, v)) * P1 + P4;
    } else {
        h = seed + P5;
    }
    h += (uint64_t)n;
    for (; end - p >= 8; p += 8) h = rotl(h ^ round(0, rd64(p)), 27) * P1 + P4;
    if (end - p >= 4) {
        h = rotl(h ^ (rd32(p) * P1), 23) * P2 + P3;
        p += 4;
    }
    for (; p < end; p++) h = rotl(h ^ (*p * P5), 11) * P1;
    h = (h ^ (h >> 33)) * P2;
    h = (h ^ (h >> 29)) * P3;
    return h ^ (h >> 32);
}

Name name_of(uint32_t format, uint32_t w, uint32_t h, bool mipmaps, const uint8_t* src, size_t bytes,
             const uint8_t* palette, size_t palette_bytes) {
    Name n;
    n.w = w;
    n.h = h;
    n.format = (uint8_t)format;
    n.mipmaps = mipmaps;
    n.valid = true;
    n.hash = xxh64(src, bytes);
    if (format < 8 || format > 10) return n;
    // CI4, CI8, CI14X2: the entries the texels use, first to last.
    uint32_t lo = UINT32_MAX, hi = 0;
    auto use = [&](uint32_t i) { lo = std::min(lo, i); hi = std::max(hi, i); };
    if (format == 8) for (size_t i = 0; i < bytes; i++) { use(src[i] >> 4); use(src[i] & 15); }
    else if (format == 9) for (size_t i = 0; i < bytes; i++) use(src[i]);
    else for (size_t i = 0; i + 1 < bytes; i += 2) use(((src[i] << 8) | src[i + 1]) & 0x3FFF);
    n.has_palette = true;
    if (lo > hi || (size_t)lo * 2 >= palette_bytes) return n;
    n.palette = xxh64(palette + lo * 2, std::min<size_t>((size_t)(hi - lo + 1) * 2, palette_bytes - lo * 2));
    return n;
}

std::string stem_of(const Name& n) {
    char s[96];
    int at = snprintf(s, sizeof s, "tex1_%ux%u%s_%016llx", n.w, n.h, n.mipmaps ? "_m" : "", (unsigned long long)n.hash);
    if (n.has_palette) at += snprintf(s + at, sizeof s - at, "_%016llx", (unsigned long long)n.palette);
    snprintf(s + at, sizeof s - at, "_%u", n.format);
    return s;
}

std::string key_of(const Name& n, bool any_texels, bool any_palette) {
    char s[96];
    int at = any_texels ? snprintf(s, sizeof s, "%ux%u_$", n.w, n.h)
                        : snprintf(s, sizeof s, "%ux%u_%016llx", n.w, n.h, (unsigned long long)n.hash);
    if (n.has_palette) {
        if (any_palette) at += snprintf(s + at, sizeof s - at, "_$");
        else at += snprintf(s + at, sizeof s - at, "_%016llx", (unsigned long long)n.palette);
    }
    snprintf(s + at, sizeof s - at, "_%u", n.format);
    return s;
}

static bool all_of(const std::string& s, bool (*ok)(char)) {
    return !s.empty() && std::all_of(s.begin(), s.end(), ok);
}
static bool is_digit(char c) { return c >= '0' && c <= '9'; }
static bool is_hex(char c) { return is_digit(c) || (c >= 'a' && c <= 'f'); }

bool parse_stem(const std::string& stem, std::string& key, int& mip, bool& arb) {
    std::vector<std::string> t;
    for (size_t at = 0; at <= stem.size();) {
        const size_t e = std::min(stem.find('_', at), stem.size());
        t.push_back(stem.substr(at, e - at));
        at = e + 1;
    }
    size_t i = 0;
    if (t.size() < 4 || t[i++] != "tex1") return false;
    const std::string size = t[i++];
    const size_t x = size.find('x');
    if (x == std::string::npos || x > 4 || size.size() - x > 5 || !all_of(size.substr(0, x), is_digit) ||
        !all_of(size.substr(x + 1), is_digit))
        return false;
    if (t[i] == "m") i++;
    auto hash = [&](size_t k) { return k < t.size() && (t[k] == "$" || (t[k].size() == 16 && all_of(t[k], is_hex))); };
    if (!hash(i)) return false;
    key = size + "_" + t[i++];
    if (hash(i)) key += "_" + t[i++];
    if (i >= t.size() || t[i].size() > 2 || !all_of(t[i], is_digit)) return false;
    key += "_" + t[i++];
    mip = 0;
    arb = false;
    for (; i < t.size(); i++) {
        if (t[i] == "arb") arb = true;
        else if (t[i].size() >= 4 && t[i].size() <= 5 && t[i].compare(0, 3, "mip") == 0 && all_of(t[i].substr(3), is_digit))
            mip = atoi(t[i].c_str() + 3);
        else return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Images
// ---------------------------------------------------------------------------

const char* format_name(Format f) {
    static const char* const names[] = {"RGBA8", "BC1", "BC2", "BC3", "BC7"};
    return names[(int)f];
}

size_t level_bytes(Format f, uint32_t w, uint32_t h) {
    if (f == Format::RGBA8) return (size_t)w * h * 4;
    return (size_t)((w + 3) / 4) * ((h + 3) / 4) * (f == Format::BC1 ? 8 : 16);
}

static bool check_size(uint32_t w, uint32_t h, std::string& why) {
    char s[96];
    if (w && h && w <= kMaxSide && h <= kMaxSide) return true;
    snprintf(s, sizeof s, "%ux%u is over the limit of %u a side", w, h, kMaxSide);
    why = w && h ? s : "it has no size";
    return false;
}

static bool decode_png(const uint8_t* file, size_t n, Image& out, std::string& why) {
    int w = 0, h = 0, comp = 0;
    // The size is read first, so that a file that claims to be huge costs nothing.
    if (n < 24) { why = "the file is cut short"; return false; }
    auto be32 = [](const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; };
    if (!check_size(be32(file + 16), be32(file + 20), why)) return false;
    uint8_t* px = n > INT32_MAX ? nullptr : stbi_load_from_memory(file, (int)n, &w, &h, &comp, 4);
    if (!px) {
        const char* r = n > INT32_MAX ? "too large" : stbi_failure_reason();
        why = std::string("not a PNG that can be read (") + (r ? r : "?") + ")";
        return false;
    }
    out.format = Format::RGBA8;
    out.png = true;
    out.data.assign(px, px + (size_t)w * h * 4);
    stbi_image_free(px);
    out.levels = {{(uint32_t)w, (uint32_t)h, 0, out.data.size()}};
    return true;
}

// The layout of a DDS file is Microsoft's: a 124-byte header after the magic, and 20 bytes
// more where the pixel format says "DX10".
static bool decode_dds(const uint8_t* file, size_t n, Image& out, std::string& why) {
    if (n < 128 || rd32(file + 4) != 124) { why = "the file is cut short"; return false; }
    const uint32_t flags = rd32(file + 8), h = rd32(file + 12), w = rd32(file + 16), caps2 = rd32(file + 112);
    // The count of levels counts only with its flag (DDSD_MIPMAPCOUNT), as in an emulator: a file
    // without it has one level, whatever stands there. With it, 0 is a full set.
    uint32_t mips = flags & 0x20000 ? rd32(file + 28) : 1;
    const uint32_t pf_flags = rd32(file + 80), fourcc = rd32(file + 84), bits = rd32(file + 88);
    const uint32_t mask_r = rd32(file + 92), mask_g = rd32(file + 96), mask_b = rd32(file + 100), mask_a = rd32(file + 104);
    size_t at = 128;
    bool bgra = false, opaque = false;
    uint32_t pixel = 4;  // bytes of one in the file, uncompressed
    char s[96];
    if (!check_size(w, h, why)) return false;
    if (caps2 & 0x200200) { why = "a cube map or a volume is not a texture's picture"; return false; }
    auto cc = [](const char* c) { return rd32((const uint8_t*)c); };
    if (pf_flags & 4) {
        if (fourcc == cc("DXT1")) out.format = Format::BC1;
        else if (fourcc == cc("DXT2") || fourcc == cc("DXT3")) out.format = Format::BC2;
        else if (fourcc == cc("DXT4") || fourcc == cc("DXT5")) out.format = Format::BC3;
        else if (fourcc == cc("DX10")) {
            if (n < 148) { why = "the file is cut short"; return false; }
            const uint32_t dxgi = rd32(file + 128);
            at = 148;
            // The typeless, linear and sRGB forms of a format hold the same bytes, and the
            // game blends in the values as they are.
            if (rd32(file + 132) != 3 || rd32(file + 140) > 1) { why = "it is not one 2D picture"; return false; }
            if (dxgi >= 27 && dxgi <= 29) out.format = Format::RGBA8;
            else if (dxgi >= 70 && dxgi <= 72) out.format = Format::BC1;
            else if (dxgi >= 73 && dxgi <= 75) out.format = Format::BC2;
            else if (dxgi >= 76 && dxgi <= 78) out.format = Format::BC3;
            else if (dxgi == 87 || dxgi == 90 || dxgi == 91) out.format = Format::RGBA8, bgra = true;
            else if (dxgi == 88 || dxgi == 92 || dxgi == 93) out.format = Format::RGBA8, bgra = opaque = true;
            else if (dxgi >= 97 && dxgi <= 99) out.format = Format::BC7;
            else {
                snprintf(s, sizeof s, "DXGI format %u is not BC1, BC2, BC3, BC7 or 32-bit RGBA", dxgi);
                why = s;
                return false;
            }
        } else {
            why = "its compression is not BC1, BC2, BC3 or BC7";
            return false;
        }
    } else if ((pf_flags & 0x40) && (bits == 32 || bits == 24) && mask_g == 0xFF00 &&
               ((mask_r == 0xFF0000 && mask_b == 0xFF) || (mask_r == 0xFF && mask_b == 0xFF0000))) {
        out.format = Format::RGBA8;
        bgra = mask_r == 0xFF0000;
        opaque = bits == 24 || !(pf_flags & 1) || mask_a != 0xFF000000u;
        pixel = bits / 8;
    } else {
        why = "an uncompressed DDS must have 24 or 32 bits a pixel, 8 for each channel";
        return false;
    }
    uint32_t full = 1;
    while (std::max(w, h) >> full) full++;
    mips = mips ? std::min(mips, full) : full;
    size_t total = 0, read = 0;  // bytes as decoded, and in the file
    for (uint32_t l = 0; l < mips; l++) {
        const uint32_t lw = std::max(w >> l, 1u), lh = std::max(h >> l, 1u);
        const size_t size = level_bytes(out.format, lw, lh);
        const size_t held = size / 4 * pixel;  // a compressed size is one of 4 x 2 bytes or more
        if (n - at < read + held) {
            if (!l) { why = "the file is cut short"; return false; }
            break;  // the levels that are whole
        }
        out.levels.push_back({lw, lh, total, size});
        total += size;
        read += held;
    }
    if (pixel == 3) {  // its rows have no padding
        out.data.resize(total);
        for (size_t i = 0, k = at; i < total; i += 4, k += 3) memcpy(&out.data[i], file + k, 3);
    } else {
        out.data.assign(file + at, file + at + total);
    }
    if (bgra || opaque)
        for (size_t i = 0; i < total; i += 4) {
            if (bgra) std::swap(out.data[i], out.data[i + 2]);
            if (opaque) out.data[i + 3] = 255;
        }
    return true;
}

// ---- blocks ----
//
// The published layouts of BC1, BC2, BC3 and BC7, decoded here only to look at a picture: the
// GPU takes the blocks as they are.

static void block_colours(const uint8_t* p, bool holes, uint8_t out[16][4]) {
    const uint32_t a = p[0] | p[1] << 8, b = p[2] | p[3] << 8;
    int c[4][4];
    const auto wide = [](uint32_t v, int* o) {
        const int r = v >> 11, g = v >> 5 & 63, bl = v & 31;
        o[0] = r << 3 | r >> 2; o[1] = g << 2 | g >> 4; o[2] = bl << 3 | bl >> 2; o[3] = 255;
    };
    wide(a, c[0]);
    wide(b, c[1]);
    const bool four = a > b || !holes;
    for (int k = 0; k < 3; k++) {
        c[2][k] = four ? (2 * c[0][k] + c[1][k] + 1) / 3 : (c[0][k] + c[1][k]) / 2;
        c[3][k] = four ? (c[0][k] + 2 * c[1][k] + 1) / 3 : 0;
    }
    c[2][3] = 255;
    c[3][3] = four ? 255 : 0;
    const uint32_t bits = rd32(p + 4);
    for (int i = 0; i < 16; i++) for (int k = 0; k < 4; k++) out[i][k] = (uint8_t)c[bits >> (2 * i) & 3][k];
}

// BC7: which of 2 or 3 parts each texel is in, one and two bits a texel from the lowest, and
// in each part the texel whose index is a bit shorter (it is texel 0 in the first part).
static const uint16_t kParts2[64] = {
    0xCCCC, 0x8888, 0xEEEE, 0xECC8, 0xC880, 0xFEEC, 0xFEC8, 0xEC80, 0xC800, 0xFFEC, 0xFE80, 0xE800, 0xFFE8, 0xFF00, 0xFFF0, 0xF000,
    0xF710, 0x008E, 0x7100, 0x08CE, 0x008C, 0x7310, 0x3100, 0x8CCE, 0x088C, 0x3110, 0x6666, 0x366C, 0x17E8, 0x0FF0, 0x718E, 0x399C,
    0xAAAA, 0xF0F0, 0x5A5A, 0x33CC, 0x3C3C, 0x55AA, 0x9696, 0xA55A, 0x73CE, 0x13C8, 0x324C, 0x3BDC, 0x6996, 0xC33C, 0x9966, 0x0660,
    0x0272, 0x04E4, 0x4E40, 0x2720, 0xC936, 0x936C, 0x39C6, 0x639C, 0x9336, 0x9CC6, 0x817E, 0xE718, 0xCCF0, 0x0FCC, 0x7744, 0xEE22};
static const uint32_t kParts3[64] = {
    0xAA685050, 0x6A5A5040, 0x5A5A4200, 0x5450A0A8, 0xA5A50000, 0xA0A05050, 0x5555A0A0, 0x5A5A5050, 0xAA550000, 0xAA555500, 0xAAAA5500,
    0x90909090, 0x94949494, 0xA4A4A4A4, 0xA9A59450, 0x2A0A4250, 0xA5945040, 0x0A425054, 0xA5A5A500, 0x55A0A0A0, 0xA8A85454, 0x6A6A4040,
    0xA4A45000, 0x1A1A0500, 0x0050A4A4, 0xAAA59090, 0x14696914, 0x69691400, 0xA08585A0, 0xAA821414, 0x50A4A450, 0x6A5A0200, 0xA9A58000,
    0x5090A0A8, 0xA8A09050, 0x24242424, 0x00AA5500, 0x24924924, 0x24499224, 0x50A50A50, 0x500AA550, 0xAAAA4444, 0x66660000, 0xA5A0A5A0,
    0x50A050A0, 0x69286928, 0x44AAAA44, 0x66666600, 0xAA444444, 0x54A854A8, 0x95809580, 0x96969600, 0xA85454A8, 0x80959580, 0xAA141414,
    0x96960000, 0xAAAA1414, 0xA05050A0, 0xA0A5A5A0, 0x96000000, 0x40804080, 0xA9A8A9A8, 0xAAAAAA44, 0x2A4A5254};
static const uint8_t kShort2[64] = {15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 2, 8, 2, 2, 8, 8, 15, 2, 8, 2, 2, 8, 8, 2, 2,
                                    15, 15, 6, 8, 2, 8, 15, 15, 2, 8, 2, 2, 2, 15, 15, 6, 6, 2, 6, 8, 15, 15, 2, 2, 15, 15, 15, 15, 15, 2, 2, 15};
static const uint8_t kShort3[2][64] = {
    {3, 3, 15, 15, 8, 3, 15, 15, 8, 8, 6, 6, 6, 5, 3, 3, 3, 3, 8, 15, 3, 3, 6, 10, 5, 8, 8, 6, 8, 5, 15, 15,
     8, 15, 3, 5, 6, 10, 8, 15, 15, 3, 15, 5, 15, 15, 15, 15, 3, 15, 5, 5, 5, 8, 5, 10, 5, 10, 8, 13, 15, 12, 3, 3},
    {15, 8, 8, 3, 15, 15, 3, 8, 15, 15, 15, 15, 15, 15, 15, 8, 15, 8, 15, 3, 15, 8, 15, 8, 3, 15, 6, 10, 15, 15, 10, 8,
     15, 3, 15, 10, 10, 8, 9, 10, 6, 15, 8, 15, 3, 6, 6, 8, 15, 3, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 3, 15, 15, 8}};

static void decode_bc7(const uint8_t* p, uint8_t out[16][4]) {
    // Of each mode: parts, bits of the part number, rotation and index choice, bits of a colour
    // and an alpha end, a last bit for each end or each part's pair, and bits of the two indices.
    static const struct { uint8_t parts, part_bits, rot, sel, col, alpha, end_p, pair_p, ib, ib2; } modes[8] = {
        {3, 4, 0, 0, 4, 0, 1, 0, 3, 0}, {2, 6, 0, 0, 6, 0, 0, 1, 3, 0}, {3, 6, 0, 0, 5, 0, 0, 0, 2, 0}, {2, 6, 0, 0, 7, 0, 1, 0, 2, 0},
        {1, 0, 2, 1, 5, 6, 0, 0, 2, 3}, {1, 0, 2, 0, 7, 8, 0, 0, 2, 2}, {1, 0, 0, 0, 7, 7, 1, 0, 4, 0}, {2, 6, 0, 0, 5, 5, 1, 0, 2, 0}};
    int mode = 0;
    while (mode < 8 && !(p[0] >> mode & 1)) mode++;
    if (mode == 8) { memset(out, 0, 64); return; }  // reserved: nothing
    const auto& m = modes[mode];
    int at = mode + 1;
    const auto get = [&](int n) {
        int v = 0;
        for (int i = 0; i < n; i++, at++) v |= (p[at >> 3] >> (at & 7) & 1) << i;
        return v;
    };
    const int part = get(m.part_bits), rot = get(m.rot), sel = get(m.sel), ends = m.parts * 2;
    int e[6][4];
    for (int k = 0; k < 3; k++) for (int i = 0; i < ends; i++) e[i][k] = get(m.col);
    for (int i = 0; i < ends; i++) e[i][3] = m.alpha ? get(m.alpha) : 255;
    if (m.end_p || m.pair_p) {
        int last[6];
        if (m.end_p) for (int i = 0; i < ends; i++) last[i] = get(1);
        else for (int i = 0; i < ends; i += 2) last[i] = last[i + 1] = get(1);
        for (int i = 0; i < ends; i++) for (int k = 0; k < (m.alpha ? 4 : 3); k++) e[i][k] = e[i][k] << 1 | last[i];
    }
    const int extra = m.end_p | m.pair_p, cb = m.col + extra, ab = m.alpha + extra;
    for (int i = 0; i < ends; i++) {
        for (int k = 0; k < 3; k++) e[i][k] = e[i][k] << (8 - cb), e[i][k] |= e[i][k] >> cb;
        if (m.alpha) e[i][3] = e[i][3] << (8 - ab), e[i][3] |= e[i][3] >> ab;
    }
    uint8_t of[16], one[16], two[16];
    for (int i = 0; i < 16; i++) {
        of[i] = m.parts == 1 ? 0 : m.parts == 2 ? kParts2[part] >> i & 1 : kParts3[part] >> (2 * i) & 3;
        const bool brief = i == 0 || (m.parts == 2 && i == kShort2[part]) ||
                           (m.parts == 3 && (i == kShort3[0][part] || i == kShort3[1][part]));
        one[i] = (uint8_t)get(m.ib - brief);
    }
    for (int i = 0; i < 16 && m.ib2; i++) two[i] = (uint8_t)get(m.ib2 - (i == 0));
    static const uint8_t w2[4] = {0, 21, 43, 64}, w3[8] = {0, 9, 18, 27, 37, 46, 55, 64},
                         w4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
    const auto weight = [&](int bits, int v) { return bits == 2 ? w2[v] : bits == 3 ? w3[v] : w4[v]; };
    for (int i = 0; i < 16; i++) {
        const int *lo = e[of[i] * 2], *hi = e[of[i] * 2 + 1];
        int wc = weight(m.ib, one[i]), wa = wc;
        if (m.ib2) {
            wa = weight(m.ib2, two[i]);
            if (sel) std::swap(wc, wa);
        }
        for (int k = 0; k < 4; k++) {
            const int w = k == 3 ? wa : wc;
            out[i][k] = (uint8_t)(((64 - w) * lo[k] + w * hi[k] + 32) >> 6);
        }
        if (rot) std::swap(out[i][3], out[i][rot - 1]);
    }
}

void decode_block(Format f, const uint8_t* p, uint8_t out[16][4]) {
    switch (f) {
    case Format::RGBA8: memcpy(out, p, 64); return;
    case Format::BC1: block_colours(p, true, out); return;
    case Format::BC2:
        block_colours(p + 8, false, out);
        for (int i = 0; i < 16; i++) out[i][3] = (uint8_t)((p[i / 2] >> (i & 1) * 4 & 15) * 17);
        return;
    case Format::BC3: {
        block_colours(p + 8, false, out);
        int a[8] = {p[0], p[1]};
        for (int i = 2; i < 8; i++)
            a[i] = a[0] > a[1] ? ((8 - i) * a[0] + (i - 1) * a[1] + 3) / 7 : i < 6 ? ((6 - i) * a[0] + (i - 1) * a[1] + 2) / 5 : i == 6 ? 0 : 255;
        uint64_t bits = 0;
        memcpy(&bits, p + 2, 6);
        for (int i = 0; i < 16; i++) out[i][3] = (uint8_t)a[bits >> (3 * i) & 7];
        return;
    }
    case Format::BC7: decode_bc7(p, out); return;
    }
}

static void texel(const Image& im, const Level& l, uint32_t x, uint32_t y, uint8_t out[4]) {
    const uint8_t* const p = im.data.data() + l.offset;
    if (im.format == Format::RGBA8) { memcpy(out, p + ((size_t)y * l.w + x) * 4, 4); return; }
    uint8_t t[16][4];
    decode_block(im.format, p + ((size_t)(y / 4) * ((l.w + 3) / 4) + x / 4) * (im.format == Format::BC1 ? 8 : 16), t);
    memcpy(out, t[y % 4 * 4 + x % 4], 4);
}

// The renderer's shader works out the same places (render_gl.cpp, pack_look).
void probe_levels(Image& im) {
    im.probes.clear();
    for (const Level& l : im.levels)
        for (uint32_t i = 0; i < kProbes; i++) {
            Probe p;
            texel(im, l, (2 * i + 1) * l.w / (2 * kProbes), (2 * (i * 7 % kProbes) + 1) * l.h / (2 * kProbes), p.rgba);
            im.probes.push_back(p);
        }
}

// The means of a level's parts: its colours as they count in a blend (times alpha), as they are,
// and its alpha, 0 to 255; and the share of its texels that are bright, both ways.
struct Mean { float seen[3], raw[3], alpha, bright[2]; };
constexpr uint32_t kCells = 8;  // a side
static std::vector<Mean> means(const Image& im, const Level& l, bool all_texels) {
    std::vector<Mean> all(kCells * kCells);
    // Without all_texels, about 16 x 16 for each of 8 x 8 parts, spread over it: the picture can be large.
    const auto step = [&](uint32_t n, uint32_t most) { return all_texels ? 1u : std::max(n / most, 1u); };
    for (uint32_t cy = 0; cy < kCells; cy++)
        for (uint32_t cx = 0; cx < kCells; cx++) {
            const auto span = [](uint32_t c, uint32_t n, uint32_t& lo, uint32_t& hi) {
                lo = c * n / kCells;
                hi = std::max((c + 1) * n / kCells, lo + 1);
            };
            uint32_t x0, x1, y0, y1;
            span(cx, l.w, x0, x1);
            span(cy, l.h, y0, y1);
            double sum[7] = {};
            int count = 0, bright[2] = {};
            const auto add = [&](const uint8_t* t) {
                for (int k = 0; k < 3; k++) sum[k] += t[k] * t[3] / 255.0, sum[3 + k] += t[k];
                sum[6] += t[3];
                const int top = std::max({t[0], t[1], t[2]});
                bright[0] += top * t[3] >= 64 * 255;
                bright[1] += top >= 64;
                count++;
            };
            if (im.format == Format::RGBA8) {
                const uint32_t sx = step(x1 - x0, 16), sy = step(y1 - y0, 16);
                for (uint32_t y = y0; y < y1; y += sy)
                    for (uint32_t x = x0; x < x1; x += sx) add(im.data.data() + l.offset + ((size_t)y * l.w + x) * 4);
            } else {
                const uint32_t bx0 = x0 / 4, bx1 = (x1 + 3) / 4, by0 = y0 / 4, by1 = (y1 + 3) / 4;
                const uint32_t sx = step(bx1 - bx0, 4), sy = step(by1 - by0, 4);
                for (uint32_t by = by0; by < by1; by += sy)
                    for (uint32_t bx = bx0; bx < bx1; bx += sx) {
                        uint8_t t[16][4];
                        decode_block(im.format, im.data.data() + l.offset +
                                     ((size_t)by * ((l.w + 3) / 4) + bx) * (im.format == Format::BC1 ? 8 : 16), t);
                        for (uint32_t i = 0; i < 16; i++) {
                            const uint32_t x = bx * 4 + i % 4, y = by * 4 + i / 4;
                            if (x >= x0 && x < x1 && y >= y0 && y < y1) add(t[i]);
                        }
                    }
            }
            Mean& m = all[cy * kCells + cx];
            for (int k = 0; k < 3; k++) m.seen[k] = (float)(sum[k] / count), m.raw[k] = (float)(sum[3 + k] / count);
            m.alpha = (float)(sum[6] / count);
            for (int k = 0; k < 2; k++) m.bright[k] = (float)bright[k] / (float)count;
        }
    return all;
}

// Why `small` cannot be `big` at half the size, or null.
static const char* unlike(const std::vector<Mean>& big, const std::vector<Mean>& small) {
    // A smaller level has the means of the one before it, a little sharper or softer. Each limit is
    // far from that: what they let through can look a little wrong, and what they drop costs a
    // picture only its smaller sizes.
    // kLit is low, and one bright texel in 2000 is enough over a level with nothing in it, because a
    // picture can be dark in the mean and still have much to see: stars.
    constexpr float kLit = 2, kGone = 0.25f, kOther = 80, kBlind = 16, kBright = 1 / 2000.0f, kNothing = 0.5f;
    float a[3] = {}, b[3] = {}, bright[2] = {}, off = 0;  // means of seen, raw, alpha
    const auto light = [](const float* c) { return (c[0] + c[1] + c[2]) / 3; };
    for (size_t i = 0; i < big.size(); i++) {
        a[0] += light(big[i].seen); a[1] += light(big[i].raw); a[2] += big[i].alpha;
        for (int k = 0; k < 2; k++) bright[k] += big[i].bright[k];
        b[0] += light(small[i].seen); b[1] += light(small[i].raw); b[2] += small[i].alpha;
    }
    const float n = (float)big.size();
    for (int k = 0; k < 3; k++) a[k] /= n, b[k] /= n;
    const auto gone = [&](int k) { return a[k] >= kLit && b[k] < a[k] * kGone; };
    // Colours that nobody sees can differ, unless the picture has next to no alpha: then the game
    // cannot be using it, and the colours count as they are.
    const bool blind = a[2] < kBlind;
    if (!blind && gone(2)) return "see-through";
    if (gone(blind) || (bright[blind] >= kBright * n && b[blind] < kNothing)) return "black";
    for (size_t i = 0; i < big.size(); i++) {
        float d = std::fabs(big[i].alpha - small[i].alpha);
        for (int k = 0; k < 3; k++)
            d = std::max(d, std::fabs(blind ? big[i].raw[k] - small[i].raw[k] : big[i].seen[k] - small[i].seen[k]));
        off += d;
    }
    return off / n > kOther ? "of other colours" : nullptr;
}

static bool dark(const std::vector<Mean>& v) {
    float sum = 0;
    for (const Mean& m : v) sum += m.raw[0] + m.raw[1] + m.raw[2];
    return sum / 3 < 2 * (float)v.size();
}

const char* drop_bad_levels(Image& im, bool arbitrary) {
    const auto empty = [&](const Level& l) {
        const auto at = im.data.begin() + (ptrdiff_t)l.offset;
        return std::all_of(at, at + (ptrdiff_t)l.size, [](uint8_t b) { return b == 0; });
    };
    std::vector<Mean> before;
    if (im.levels.size() < 2 || empty(im.levels[0])) return nullptr;  // an empty picture stays as it is
    for (size_t l = 1; l < im.levels.size(); l++) {
        const char* why = empty(im.levels[l]) ? "empty" : nullptr;
        // A level of 1 to 3 texels is one or two texels of the level before it to some tools, so it says nothing.
        if (!why && !arbitrary && std::max(im.levels[l].w, im.levels[l].h) >= 4) {
            if (before.empty()) before = means(im, im.levels[l - 1], false);
            std::vector<Mean> now = means(im, im.levels[l], false);
            why = unlike(before, now);
            // The quick look can miss what a dark picture has to show, so a dark level gets the full one too.
            if (why || dark(now)) why = unlike(means(im, im.levels[l - 1], true), means(im, im.levels[l], true));
            before = std::move(now);
        }
        if (!why) continue;
        im.data.resize(im.levels[l].offset);
        im.levels.resize(l);
        return why;
    }
    return nullptr;
}

bool encode_png(const char* path, const void* rgba, uint32_t w, uint32_t h) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    bool ok = true;
    struct To { FILE* f; bool* ok; } to{f, &ok};
    auto put = [](void* t, void* data, int n) {
        const To& to = *(const To*)t;
        *to.ok &= fwrite(data, 1, (size_t)n, to.f) == (size_t)n;
    };
    ok &= stbi_write_png_to_func(put, &to, (int)w, (int)h, 4, rgba, (int)w * 4) != 0;
    ok &= fclose(f) == 0;
    if (!ok) remove(path);
    return ok;
}

bool decode(const uint8_t* file, size_t n, Image& out, std::string& why) {
    static const uint8_t png[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    out = Image();
    if (n >= 8 && !memcmp(file, png, 8)) return decode_png(file, n, out, why);
    if (n >= 4 && !memcmp(file, "DDS ", 4)) return decode_dds(file, n, out, why);
    why = n ? "it is neither a PNG nor a DDS" : "the file is empty";
    return false;
}

}  // namespace texpack
