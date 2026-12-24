// Texture packs: a player's own pictures in place of the game's textures, from files named
// the way Dolphin names custom textures; and the dump that writes the game's textures under
// those names, for whoever makes a pack. See graphics.md, "Texture packs".
//
// A pack is a folder in textures/, beside the executable or in the working directory. The
// player picks one in Graphics > Textures; the default, Original, leaves the renderer as it
// was. This part has no GL: it finds the packs, names textures, and reads and decodes files
// on its own threads. The renderer (render_gl.cpp, "Texture packs") asks for a file when a
// draw needs it, uploads it a slice at a time, and draws the game's texture until then.
//
// A mod (mods.h) can have textures too, with the same names. They go into the same index, so all
// of this applies to them. A mod's texture wins over the pack's, and a later mod's over an
// earlier one's. They change the picture only: they are no part of what a run is.
#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace gx { struct TexData; }

namespace texpack {

// ---- names ----
// tex1_<w>x<h>[_m]_<texels>[_<palette>]_<format>, the hashes as 16 hex digits.
struct Name {
    uint32_t w = 0, h = 0;
    uint64_t hash = 0;     // xxHash64 (seed 0) of the top level as the game holds it
    uint64_t palette = 0;  // the same of the palette, from the lowest entry the top level uses to the highest
    uint8_t format = 0;    // the GX texture format's number
    bool has_palette = false;
    bool mipmaps = false;  // the "_m"
    bool valid = false;    // false for what no pack can replace: an EFB copy, a palette
};
// The name of a texture in guest memory: `bytes` of its top level at `src`, and for an indexed
// format the palette it is drawn with, of which `palette_bytes` can be read.
Name name_of(uint32_t format, uint32_t w, uint32_t h, bool mipmaps, const uint8_t* src, size_t bytes,
             const uint8_t* palette, size_t palette_bytes);
std::string stem_of(const Name& n);  // the file name, without mip level and extension
uint64_t xxh64(const void* data, size_t n, uint64_t seed = 0);
// What a file is looked up by: its name's parts without the "_m", which two emulators can
// decide differently for one texture. With any_texels or any_palette, a "$" in that hash's
// place, which in a file's name stands for any.
std::string key_of(const Name& n, bool any_texels, bool any_palette);
// A file's name, lowercase and without its extension, as that key, with its mip level (0 the
// texture itself) and whether it ends in "_arb". False if it is not a texture's name.
bool parse_stem(const std::string& stem, std::string& key, int& mip, bool& arb);

// ---- images ----
enum class Format : uint8_t { RGBA8, BC1, BC2, BC3, BC7 };
const char* format_name(Format f);
struct Level {
    uint32_t w, h;
    size_t offset, size;  // into Image::data
};
// What one texel must be on the GPU: how the renderer sees that a driver's upload worked.
struct Probe { uint8_t rgba[4]; };
constexpr uint32_t kProbes = 16;  // of each level
struct Image {
    Format format = Format::RGBA8;
    bool png = false;           // from a PNG, for the report
    std::vector<Level> levels;  // the largest first, each half the one before; row 0 the top
    std::vector<uint8_t> data;
    std::vector<Probe> probes;  // probe_levels: kProbes for each level
};
size_t level_bytes(Format f, uint32_t w, uint32_t h);
constexpr uint32_t kMaxSide = 8192;  // a larger picture is refused before it is decoded
// A PNG (one level) or a DDS (BC1, BC2, BC3, BC7 or 32-bit RGBA/BGRA, with its mipmaps) from
// memory. False, with why, for anything else and for a file that is cut short.
bool decode(const uint8_t* file, size_t n, Image& out, std::string& why);
// The 4x4 texels of a block of a compressed format, row by row.
void decode_block(Format f, const uint8_t* block, uint8_t out[16][4]);
// Drops the first smaller level that cannot be a smaller size of the level before it, and the
// ones after it, and says why; null if there is none. That is:
//   - a level with nothing in it: its bytes are all zero, and those of the level before it are
//     not. The file has room for the level and no picture in it;
//   - unless `arbitrary` (the name says "_arb": the levels are pictures of their own), a level
//     that is black or see-through where the level before it is not, or of other colours. A
//     dark picture has dark smaller levels and keeps them, and so does a picture that gets
//     darker level by level. Levels under 4 texels a side are not looked at.
const char* drop_bad_levels(Image& im, bool arbitrary);
// Fills im.probes.
void probe_levels(Image& im);

// ---- the textures of mods ----
struct ModFolder {
    std::string mod;            // the mod's folder, for messages
    std::filesystem::path dir;  // its textures folder, not a link
};
// The ones in use, the first applied first. At most once, before the first frame.
void set_mods(std::vector<ModFolder> v);
struct ModTextures {
    bool read = false;      // false: the folder has not been read yet
    int files = 0;          // textures it has
    int lost = 0;           // of them, the ones that a later mod has too
    int refused = 0;        // files that are not used
    std::string why;        // the first of those, and why
};
ModTextures mod_textures(size_t i);  // of set_mods' folder i. Any thread

// ---- the files in use: the pack's and the mods' (render thread) ----
// Follows the menu's choice. True when what find() answers has changed: a pack was picked or
// dropped, or the folders have been read. Every id from before is then void.
bool poll();
bool active();                    // there is a pack or a mod with textures, and it has been read
int find(const Name& n);          // the file for a texture, or -1
std::string file_name(int id);    // for messages, relative to the pack or to mods/
bool arbitrary_mips(int id);      // the file's name ends in _arb
void request(int id);             // read and decode it, off this thread
struct Loaded {
    int id = -1;
    bool ok = false;              // false: the reason is in the log, and the game's texture stays
    Image image;
    double ms = 0;                // reading and decoding took
};
bool take(Loaded& out);           // the next one that is done
void release(const Image& image); // its memory is free again: call once for each one taken
size_t memory_limit();            // what the pack's textures may take on the GPU, in bytes
bool logging();                   // GCN_TEXPACK_LOG
struct Stats {
    int shown = 0, loading = 0, failed = 0, no_room = 0;
    int resent = 0;               // compressed files that went up a level at a time, since the driver's
                                  // first answer was an error or a wrong picture
    int kinds[6] = {};            // of `shown`: PNG, then DDS by Format
    bool storage = false;         // the driver has glTexStorage2D
    size_t bytes = 0;
};
void set_stats(const Stats& s);   // for the performance overlay and the report
// Counts why a file is not drawn as it should be, for the report: a few words with no name in them.
void count_reason(const std::string& why);

// ---- the dump (Developer > Textures) ----
bool dumping();
// Writes a texture's levels as PNG under the save folder, once for each name, on another thread.
void dump(const std::shared_ptr<gx::TexData>& tex);
bool encode_png(const char* path, const void* rgba, uint32_t w, uint32_t h);  // compressed, unlike png.cpp's

}  // namespace texpack
