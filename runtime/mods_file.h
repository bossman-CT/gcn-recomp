// The parts of the mod loader (mods.h) that read what a player put in a mod's folder and trust
// none of it: the description, the paths, the disc's file table. No state and nothing of the
// runtime, so that tests/mods_test.cpp can run them on their own.
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mods {

std::string to_utf8(const std::filesystem::path& p);  // "" for a name that is not Unicode
std::filesystem::path from_utf8(const std::string& s);
std::string lower(std::string s);                      // ASCII only, as the disc's names compare
std::string printable(const std::string& s, size_t max = 160);  // for the log and the menu

// ---- mod.txt ----
// `key = value` lines. # starts a comment line. Keys: name (required), version, author,
// description, game (a disc ID). An unknown key is ignored, so that a later version can add one.
struct Description {
    std::string name, version, author, text, game;
};
// False, with why, when the file is damaged: not text, too large, a line with no "=", a key
// twice, no name.
bool parse_description(const std::string& file, Description& out, std::string& why);

// ---- the list in settings.txt ----
// Folder names, the first applied first, with " | " between them.
std::vector<std::string> split_list(const std::string& s);
std::string join_list(const std::vector<std::string>& v);
// Whether a folder's name can be in that list and in an input log.
bool good_folder_name(const std::string& name);
// The name's place in a list, or -1. Letter case does not count.
int index_of(const std::vector<std::string>& v, const std::string& name);

// ---- the disc's file table ----
struct DiscFile {
    std::string path;  // "folder/file", as the disc spells it
    uint32_t entry;    // its index in the table
    uint32_t offset, size;
};
// Every file of a table, in the table's order. False if the table is damaged.
bool read_file_table(const std::vector<uint8_t>& fst, std::vector<DiscFile>& out);
void set_file_table_entry(std::vector<uint8_t>& fst, uint32_t entry, uint32_t offset, uint32_t size);

// ---- a mod's files ----
// Whether `rel` can only name something below the folder it is joined to: no "..", no root, no
// drive, no backslash, no empty part.
bool safe_relative(const std::string& rel);
// Code, which is recompiled at build time: a changed copy could not run.
bool is_code(const std::string& path);

struct Found {
    std::string rel;             // below the folder, with "/"
    std::filesystem::path file;
    uint64_t size;
};
struct Refused {
    std::string rel, why;
};
constexpr size_t kMaxEntries = 20000;  // files and folders in one mod
// The files below `dir`, sorted. A link of any kind (a symbolic link, a junction) is refused and
// not followed, so nothing outside `dir` is read. `dir` must not be a link itself.
void list_files(const std::filesystem::path& dir, std::vector<Found>& out, std::vector<Refused>& refused);
// Whether `p` is itself, and not a link to something else.
bool is_own_place(const std::filesystem::path& p);

}  // namespace mods
