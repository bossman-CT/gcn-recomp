// The GameCube memory card's file system, on a card image in memory: list, read, add and
// remove the saves on it, as the CARD library would leave them. And the files that hold a
// single save outside a card: .gci (a save's directory entry, then its blocks: the format of
// Dolphin's GCI folders and its exports), .gcs and .sav. No SDL, no guest: the frontends and
// the command line use it to import and export saves (save_data.h).
//
// A card is blocks of 8 KiB. Block 0 is the header (serial, size, checksum); blocks 1 and 2
// are two copies of the directory (127 entries of 64 bytes, an update counter, a checksum);
// blocks 3 and 4 are two copies of the block allocation table (BAT: a checksum, an update
// counter, the free block count, the last block allocated, then one 16-bit link per data
// block). Of each pair, the copy with a good checksum and the higher counter is the current
// one. A save's blocks are a chain in the BAT: each link names the next block, 0xFFFF ends it.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace card {

constexpr uint32_t kBlock = 0x2000;
constexpr uint32_t kEntry = 0x40;
constexpr int kEntries = 127;

// One save: its directory entry as the card holds it (big-endian), and its data blocks.
struct Save {
    uint8_t entry[kEntry] = {};
    std::vector<uint8_t> data;  // block_count() * kBlock bytes
    int slot = -1;              // its directory entry on the card it was read from

    std::string game() const { return std::string((const char*)entry, 4); }   // game code
    std::string maker() const { return std::string((const char*)entry + 4, 2); }
    std::string name() const;  // the file name, up to 32 characters
    uint16_t block_count() const { return (uint16_t)(entry[0x38] << 8 | entry[0x39]); }
    // Whether `game_id` (6 characters: game code, then maker) names this save's game.
    bool is_game(const char* game_id) const;
    // Same game, maker and file name: the card can hold only one of the two.
    bool same_file(const Save& o) const;
};

// A card image: a whole raw card, of any size the format allows (4 to 128 Mbit).
class Image {
public:
    // Takes a raw image. False, with `err` set, if it is not a card or its directory or
    // BAT are damaged in both copies.
    bool load(std::vector<uint8_t> raw, std::string& err);
    const std::vector<uint8_t>& raw() const { return data_; }

    // The saves on the card, each with its `slot`. A save whose block chain is broken is
    // left out, and counted in `damaged` if given.
    std::vector<Save> saves(int* damaged = nullptr) const;
    // The slot of the save that `s` would replace, or -1.
    int find(const Save& s) const;
    // Frees a save's entry and blocks.
    void remove(int slot);
    // Adds `s` in free blocks. False, with `err` set, if the card has no free entry or too
    // few free blocks. Saves already on the card stay where they are.
    bool add(const Save& s, std::string& err);
    uint16_t free_blocks() const;
    int free_entries() const;
    // Writes the directory and the BAT, both copies, with an update counter one past the
    // current one and new checksums. Call after remove() and add().
    void commit();

private:
    uint8_t* dir() { return &data_[kBlock * (1 + cur_dir_)]; }
    const uint8_t* dir() const { return &data_[kBlock * (1 + cur_dir_)]; }
    uint8_t* bat() { return &data_[kBlock * (3 + cur_bat_)]; }
    const uint8_t* bat() const { return &data_[kBlock * (3 + cur_bat_)]; }
    uint16_t link(uint16_t block) const;
    void set_link(uint16_t block, uint16_t next);
    std::vector<uint16_t> chain(const uint8_t* entry) const;

    std::vector<uint8_t> data_;
    uint16_t blocks_ = 0;  // all blocks, the 5 system blocks too
    int cur_dir_ = 0, cur_bat_ = 0;
};

// The CARD library's checksum: 16-bit sums of big-endian words and of their complements
// (0xFFFF folds to 0).
void checksum(const uint8_t* p, size_t len, uint16_t& sum, uint16_t& inv);

// Reads the saves in a file: a .gci, .gcs or .sav, or a raw card image (any of these by
// its content, not its name). False, with `err` set, if it is none of them.
bool read_saves(const std::string& path, std::vector<Save>& out, std::string& err);
// Writes `s` as a .gci file.
bool write_gci(const Save& s, const std::string& path, std::string& err);
// The name Dolphin gives a save's .gci: <maker>-<game>-<file name>.gci, with characters a
// file name cannot hold replaced.
std::string gci_name(const Save& s);

// Whole files, with UTF-8 paths on every platform.
bool read_file(const std::string& path, std::vector<uint8_t>& out);
bool write_file(const std::string& path, const std::vector<uint8_t>& data);

}  // namespace card
