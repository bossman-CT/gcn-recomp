// What the game gets for the files that mods change: the step of the mod loader (mods.h) between
// the files found in the mods' folders and the disc that the game reads.
//
// A maker looks at every change and answers with the files of the disc that differ, each as a list
// of parts: bytes in memory, a range of a file of the disc, a range of a mod's file. The loader
// lays them out past the end of the disc and reads each part from where it is.
//
// make_whole_files, the one used by default, knows no formats: a mod's file replaces the disc's
// file with its path. A game whose disc packs many files into one gives its own (set_maker). It
// can then take `files/<path of the pack>/<entry>`, put it in the pack, and refuse what the game
// has no room for, before the game starts.
//
// A maker can also have a folder of its own beside `files`, for what is not in the form of a file of
// the disc. Every file in it is a change too, with kNoFile as the disc's file.
//
// No state but the maker, and nothing of the runtime, so that a test can run a maker on its own.
#pragma once
#include "mods_file.h"
#include <functional>

namespace mods {

constexpr size_t kNoFile = (size_t)-1;

// One file of a mod: one whose path starts with that of a file of the disc, or one of the maker's
// own folder.
struct Change {
    int mod;             // the mod's place in the order: a later one wins
    size_t file;         // the disc's file, in Work::disc, or kNoFile
    std::string inside;  // the rest of the path, "" for a file that replaces the whole
    uint32_t size;       // of the mod's file, 1 or more
    std::string rel;     // the path as the mod has it
};

struct Part {
    enum From : uint8_t { kBytes, kDisc, kMod };
    From from;
    size_t of;           // the file in Work::disc, or the change
    uint32_t at, size;   // the range of it; for kBytes, at is 0 and size that of `bytes`
    std::vector<uint8_t> bytes;
};
// A file the game gets in place of the disc's.
struct Made {
    size_t file;
    std::vector<Part> parts;
    std::vector<size_t> also;  // the changes that the bytes in memory were made from
};

struct Work {
    const std::vector<DiscFile>& disc;
    const std::vector<Change>& changes;  // by mod, in their order; within one, by path
    // Read a range that is inside the file. False if it cannot be read.
    std::function<bool(size_t file, uint32_t at, void* dst, uint32_t n)> read_disc;
    std::function<bool(size_t change, uint32_t at, void* dst, uint32_t n)> read_mod;

    // The answer. A change that is in no part and in none of these lists is one that lost.
    struct Note {
        size_t change;
        std::string text;  // a sentence's end, without the full stop
    };
    struct Lost {
        size_t change, to;
        std::string place;  // what both replace
    };
    std::vector<Made> made;     // each file once
    std::vector<Note> refused;  // not used, or not in one place: why
    std::vector<Note> warned;   // used, but the game may have no room for it
    std::vector<Lost> lost;
    std::vector<Note> noted;    // used, and something that the mod's author should know
};

using Maker = void (*)(Work&);
void make_whole_files(Work& w);
// From a static initializer of the game's project. `folder` is the name of the maker's own folder.
void set_maker(Maker m, const char* folder = nullptr);
Maker maker();
const char* maker_folder();  // or null

// The disc's file that `rel` names, or whose path is the start of it: its place in `disc`, with
// the rest of the path in `inside`. -1 if there is none. Letter case does not count.
class DiscPaths {
public:
    explicit DiscPaths(const std::vector<DiscFile>& disc);
    long find(const std::string& rel, std::string& inside) const;

private:
    std::vector<std::pair<std::string, size_t>> by_path_;
};

// The size of a made file, or 0 if a part is outside what it is a part of.
uint64_t made_size(const Work& w, const Made& m);

}  // namespace mods
