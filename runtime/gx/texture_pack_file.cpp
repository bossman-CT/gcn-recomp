// Texture packs: the names of files, and what is in them. No threads, no GL, and nothing of
// the rest of the runtime, so that tests/texture_pack_test.cpp can run it alone.
#include "texture_pack.h"
#include <algorithm>
#include <climits>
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
    out.data.assign(px, px + (size_t)w * h * 4);
    stbi_image_free(px);
    out.levels = {{(uint32_t)w, (uint32_t)h, 0, out.data.size()}};
    return true;
}

// The layout of a DDS file is Microsoft's: a 124-byte header after the magic, and 20 bytes
// more where the pixel format says "DX10".
static bool decode_dds(const uint8_t* file, size_t n, Image& out, std::string& why) {
    if (n < 128 || rd32(file + 4) != 124) { why = "the file is cut short"; return false; }
    const uint32_t h = rd32(file + 12), w = rd32(file + 16), caps2 = rd32(file + 112);
    uint32_t mips = rd32(file + 28);
    const uint32_t pf_flags = rd32(file + 80), fourcc = rd32(file + 84), bits = rd32(file + 88);
    const uint32_t mask_r = rd32(file + 92), mask_g = rd32(file + 96), mask_b = rd32(file + 100), mask_a = rd32(file + 104);
    size_t at = 128;
    bool bgra = false, opaque = false;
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
    } else if ((pf_flags & 0x40) && bits == 32 && mask_g == 0xFF00 &&
               ((mask_r == 0xFF0000 && mask_b == 0xFF) || (mask_r == 0xFF && mask_b == 0xFF0000))) {
        out.format = Format::RGBA8;
        bgra = mask_r == 0xFF0000;
        opaque = !(pf_flags & 1) || mask_a != 0xFF000000u;
    } else {
        why = "an uncompressed DDS must have 32 bits a pixel, 8 for each channel";
        return false;
    }
    uint32_t full = 1;
    while (std::max(w, h) >> full) full++;
    mips = std::clamp(mips, 1u, full);
    size_t total = 0;
    for (uint32_t l = 0; l < mips; l++) {
        const uint32_t lw = std::max(w >> l, 1u), lh = std::max(h >> l, 1u);
        const size_t size = level_bytes(out.format, lw, lh);
        if (n - at < total + size) {
            if (!l) { why = "the file is cut short"; return false; }
            break;  // the levels that are whole
        }
        out.levels.push_back({lw, lh, total, size});
        total += size;
    }
    out.data.assign(file + at, file + at + total);
    if (bgra || opaque)
        for (size_t i = 0; i < total; i += 4) {
            if (bgra) std::swap(out.data[i], out.data[i + 2]);
            if (opaque) out.data[i + 3] = 255;
        }
    return true;
}

bool drop_empty_levels(Image& im) {
    const auto empty = [&](const Level& l) {
        const auto at = im.data.begin() + (ptrdiff_t)l.offset;
        return std::all_of(at, at + (ptrdiff_t)l.size, [](uint8_t b) { return b == 0; });
    };
    for (size_t l = 1; l < im.levels.size(); l++) {
        if (!empty(im.levels[l])) continue;
        if (empty(im.levels[l - 1])) return false;  // an empty picture, all the way down
        im.data.resize(im.levels[l].offset);
        im.levels.resize(l);
        return true;
    }
    return false;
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
