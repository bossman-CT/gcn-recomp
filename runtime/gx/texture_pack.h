// Texture packs: a player's own pictures in place of the game's textures, from files named
// the way Dolphin names custom textures; and the dump that writes the game's textures under
// those names, for whoever makes a pack. See graphics.md, "Texture packs".
//
// A pack is a folder in textures/, beside the executable or in the working directory. The
// player picks one in Graphics > Textures; the default, Original, leaves the renderer as it
// was. This part has no GL: it finds the packs, names textures, and reads and decodes files
// on its own threads. The renderer (render_gl.cpp, "Texture packs") asks for a file when a
// draw needs it, uploads it a slice at a time, and draws the game's texture until then.
#pragma once
#include <cstddef>
#include <cstdint>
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
struct Image {
    Format format = Format::RGBA8;
    std::vector<Level> levels;  // the largest first, each half the one before; row 0 the top
    std::vector<uint8_t> data;
};
size_t level_bytes(Format f, uint32_t w, uint32_t h);
constexpr uint32_t kMaxSide = 8192;  // a larger picture is refused before it is decoded
// A PNG (one level) or a DDS (BC1, BC2, BC3, BC7 or 32-bit RGBA/BGRA, with its mipmaps) from
// memory. False, with why, for anything else and for a file that is cut short.
bool decode(const uint8_t* file, size_t n, Image& out, std::string& why);

// ---- the pack in use (render thread) ----
// Follows the menu's choice. True when what find() answers has changed: a pack was picked or
// dropped, or its folder has been read. Every id from before is then void.
bool poll();
bool active();                    // a pack is picked and its folder has been read
int find(const Name& n);          // the pack's file for a texture, or -1
std::string file_name(int id);    // for messages, relative to the pack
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
struct Stats { int shown = 0, loading = 0; size_t bytes = 0; };
void set_stats(const Stats& s);   // for the performance overlay

// ---- the dump (Developer > Textures) ----
bool dumping();
// Writes a texture's levels as PNG under the save folder, once for each name, on another thread.
void dump(const std::shared_ptr<gx::TexData>& tex);
bool encode_png(const char* path, const void* rgba, uint32_t w, uint32_t h);  // compressed, unlike png.cpp's

}  // namespace texpack
