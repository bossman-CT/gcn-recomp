// Mods: folders whose files the game reads in place of the disc's.
//
//     mods/<folder>/mod.txt             the description (mods_file.h)
//     mods/<folder>/files/<disc path>   a file of the disc, replaced as a whole
//     mods/<folder>/files/<disc path>/  what is in a packed file, in the way the game's project
//                                       gives (mods_pack.h); without that, refused
//     mods/<folder>/<name>/...          for a folder that the game's project has a use for (mods_pack.h)
//     mods/<folder>/textures/...        pictures in place of the game's (gx/texture_pack.h)
//
// mods/ is looked for beside the executable and in the working directory, once, by start(). The
// setting mods.enabled names the folders that are on, the first applied first: where two mods
// replace one file, the later wins. A change applies at the next start, since a game reads its
// file table, and much else, only once.
//
// How a file is replaced: the game finds its files through the disc's file table, which the boot
// puts in memory. start() makes a copy of the table in which each replaced file has its own
// length and an offset past the end of the disc, and iso_read (hw/di.cpp) answers reads of the
// table and of those offsets from here. The game's own reads do the rest, so a file can have
// another size, and the disc image is never written. A file can also be made of parts of the disc
// and of mods. With no mod on, active() is false and iso_read is what it was.
//
// A mod is data. Nothing in it is loaded into this program or run, and a file of the disc that
// holds code (.rel, .dol) is refused: the recompiled program could not run a changed copy.
//
// Mods change what the guest reads, so they are part of what a run is. digest() covers the paths
// and the contents of every replaced file, and of each part of a made one. The input log records it
// with the mods' names, a replay starts the mods its log names, and netplay compares it
// (netplay::add_check).
//
// Textures do not: the guest never sees them. So they are in neither the digest nor the log, and
// they come from the mods that the player has on, in a replay too, as a texture pack does.
#pragma once
#include "mods_file.h"
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace mods {

struct Mod {
    std::string folder;              // its name in mods.enabled
    std::filesystem::path dir;
    Description about;
    std::string problem;             // why it cannot be used, or empty
    bool running = false;            // on in this run
    int used = 0;                    // files of it the game gets in this run, as a whole or in a pack
    int textures = -1;               // its place in texpack::set_mods, or -1: none in this run
    std::vector<std::string> notes;  // what was refused, and what another mod replaces
    std::vector<std::string> warnings;  // what is used, but the game may have no room for
};

// Finds the mods and sets up the ones that are on. Once, on the main thread, before the input log
// starts, before a netplay handshake and before boot_load. During a replay (input_replay_load was
// called), the log's mods are the ones that are on, unless the command line gives mods.enabled.
void start(const char* iso_path);

// Whether the game gets any file from a mod in this run.
bool active();
// iso_read while active(): `disc` reads the image itself.
bool read(uint64_t offset, void* dst, uint32_t len, bool (*disc)(uint64_t, void*, uint32_t));

// The replaced files, as one number; 0 with none.
uint64_t digest();
// The digest and the names of the mods in use, for a comparison and for people: "none" with none.
std::string summary();
// The lines the input log gets for the mods whose files are used, each with its newline; empty with none.
std::string log_lines();

// ---- for the menu (mods_page.cpp, main thread) ----
const std::vector<Mod>& all();                  // sorted by folder
const std::vector<std::string>& running();      // the folders this run started with, in order
std::vector<std::string> chosen();              // mods.enabled as it is now
void choose(const std::vector<std::string>& v);  // for the next start

}  // namespace mods
