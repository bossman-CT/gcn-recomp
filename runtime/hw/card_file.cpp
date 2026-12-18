// The memory card's file system, and the single-save file formats. See card_file.h.
#include "card_file.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace card {

static uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

// Directory block: entries, then the update counter and the checksum of all before it.
constexpr uint32_t kDirCounter = 0x1FFA, kDirSum = 0x1FFC;
// BAT block: the checksum of all after it, then these, then the links from block 5 on.
constexpr uint32_t kBatCounter = 0x04, kBatFree = 0x06, kBatLast = 0x08, kBatLinks = 0x0A;
constexpr uint16_t kFirstData = 5;
// Directory entry fields.
constexpr uint32_t kEntFirst = 0x36, kEntCount = 0x38;

void checksum(const uint8_t* p, size_t len, uint16_t& sum, uint16_t& inv) {
    sum = inv = 0;
    for (size_t i = 0; i + 1 < len; i += 2) {
        const uint16_t w = be16(p + i);
        sum += w;
        inv += (uint16_t)~w;
    }
    if (sum == 0xFFFF) sum = 0;
    if (inv == 0xFFFF) inv = 0;
}

std::string Save::name() const {
    const char* n = (const char*)entry + 0x08;
    return std::string(n, strnlen(n, 32));
}

bool Save::is_game(const char* id) const { return id && strlen(id) >= 6 && !memcmp(entry, id, 6); }

bool Save::same_file(const Save& o) const { return !memcmp(entry, o.entry, 6) && name() == o.name(); }

static bool entry_used(const uint8_t* e) { return e[0] != 0xFF; }

// ---- the card ----

bool Image::load(std::vector<uint8_t> raw, std::string& err) {
    // 4 Mbit (512 KiB, 64 blocks) to 128 Mbit (16 MiB), in powers of two.
    bool size_ok = false;
    for (uint32_t mbit = 4; mbit <= 128; mbit *= 2) size_ok |= raw.size() == (size_t)mbit * 1024 * 1024 / 8;
    if (!size_ok) {
        err = "not a memory card image (its size is not 4 to 128 Mbit)";
        return false;
    }
    data_ = std::move(raw);
    blocks_ = (uint16_t)(data_.size() / kBlock);
    auto pick = [&](uint32_t first, uint32_t sum_at, uint32_t sum_from, uint32_t counter_at, int& cur) {
        bool ok[2];
        uint16_t count[2];
        for (int k = 0; k < 2; k++) {
            const uint8_t* b = &data_[kBlock * (first + k)];
            uint16_t s, i;
            checksum(b + sum_from, sum_from ? kBlock - sum_from : sum_at, s, i);
            ok[k] = be16(b + sum_at) == s && be16(b + sum_at + 2) == i;
            count[k] = be16(b + counter_at);
        }
        if (!ok[0] && !ok[1]) return false;
        // As the CARD library chooses: the good copy, else the one with the higher counter.
        cur = !ok[0] ? 1 : !ok[1] ? 0 : (int16_t)count[0] < (int16_t)count[1] ? 1 : 0;
        return true;
    };
    if (!pick(1, kDirSum, 0, kDirCounter, cur_dir_)) {
        err = "the card's directory is damaged";
        return false;
    }
    if (!pick(3, 0, 4, kBatCounter, cur_bat_)) {
        err = "the card's block allocation table is damaged";
        return false;
    }
    return true;
}

uint16_t Image::link(uint16_t block) const { return be16(bat() + kBatLinks + 2 * (block - kFirstData)); }
void Image::set_link(uint16_t block, uint16_t next) { put16(bat() + kBatLinks + 2 * (block - kFirstData), next); }

// A save's blocks in order, or empty if the chain is broken: a link out of range, a loop,
// or a length that is not the entry's.
std::vector<uint16_t> Image::chain(const uint8_t* e) const {
    std::vector<uint16_t> out;
    const uint16_t n = be16(e + kEntCount);
    uint16_t b = be16(e + kEntFirst);
    while (out.size() < n) {
        if (b < kFirstData || b >= blocks_) return {};
        out.push_back(b);
        b = link(b);
        if (out.size() == n) return b == 0xFFFF ? out : std::vector<uint16_t>{};
    }
    return {};
}

std::vector<Save> Image::saves(int* damaged) const {
    std::vector<Save> out;
    if (damaged) *damaged = 0;
    for (int i = 0; i < kEntries; i++) {
        const uint8_t* e = dir() + i * kEntry;
        if (!entry_used(e)) continue;
        const std::vector<uint16_t> c = chain(e);
        if (c.empty()) {
            if (damaged) ++*damaged;
            continue;
        }
        Save s;
        memcpy(s.entry, e, kEntry);
        s.slot = i;
        s.data.resize(c.size() * kBlock);
        for (size_t k = 0; k < c.size(); k++) memcpy(&s.data[k * kBlock], &data_[c[k] * kBlock], kBlock);
        out.push_back(std::move(s));
    }
    return out;
}

int Image::find(const Save& s) const {
    for (const Save& o : saves())
        if (o.same_file(s)) return o.slot;
    return -1;
}

void Image::remove(int slot) {
    if (slot < 0 || slot >= kEntries) return;
    uint8_t* e = dir() + slot * kEntry;
    if (!entry_used(e)) return;
    for (uint16_t b : chain(e)) set_link(b, 0);
    memset(e, 0xFF, kEntry);
}

uint16_t Image::free_blocks() const {
    uint16_t n = 0;
    for (uint16_t b = kFirstData; b < blocks_; b++) n += link(b) == 0;
    return n;
}

int Image::free_entries() const {
    int n = 0;
    for (int i = 0; i < kEntries; i++) n += !entry_used(dir() + i * kEntry);
    return n;
}

bool Image::add(const Save& s, std::string& err) {
    const uint16_t n = s.block_count();
    if (!n || s.data.size() != (size_t)n * kBlock) {
        err = "the save's size does not match its block count";
        return false;
    }
    int slot = -1;
    for (int i = 0; i < kEntries && slot < 0; i++)
        if (!entry_used(dir() + i * kEntry)) slot = i;
    if (slot < 0) {
        err = "the card has no free directory entry";
        return false;
    }
    if (free_blocks() < n) {
        char msg[96];
        snprintf(msg, sizeof(msg), "the card has %u free blocks; the save needs %u", free_blocks(), n);
        err = msg;
        return false;
    }
    // As the CARD library allocates: from the block after the last one allocated, wrapping.
    std::vector<uint16_t> got;
    const uint16_t data_blocks = (uint16_t)(blocks_ - kFirstData);
    uint16_t b = be16(bat() + kBatLast);
    for (uint16_t tries = 0; got.size() < n && tries < data_blocks; tries++) {
        b = (uint16_t)(b + 1 < blocks_ && b + 1 >= kFirstData ? b + 1 : kFirstData);
        if (link(b) == 0) got.push_back(b);
    }
    for (size_t k = 0; k < got.size(); k++) {
        set_link(got[k], k + 1 < got.size() ? got[k + 1] : 0xFFFF);
        memcpy(&data_[got[k] * kBlock], &s.data[k * kBlock], kBlock);
    }
    put16(bat() + kBatLast, got.back());
    uint8_t* e = dir() + slot * kEntry;
    memcpy(e, s.entry, kEntry);
    put16(e + kEntFirst, got.front());
    return true;
}

void Image::commit() {
    uint16_t sum, inv;
    uint8_t* d = dir();
    const uint16_t dc = (uint16_t)(be16(d + kDirCounter) + 1);
    put16(d + kDirCounter, dc);
    checksum(d, kDirSum, sum, inv);
    put16(d + kDirSum, sum);
    put16(d + kDirSum + 2, inv);
    memcpy(&data_[kBlock * (1 + (cur_dir_ ^ 1))], d, kBlock);

    uint8_t* t = bat();
    put16(t + kBatFree, free_blocks());
    put16(t + kBatCounter, (uint16_t)(be16(t + kBatCounter) + 1));
    checksum(t + 4, kBlock - 4, sum, inv);
    put16(t + 0, sum);
    put16(t + 2, inv);
    memcpy(&data_[kBlock * (3 + (cur_bat_ ^ 1))], t, kBlock);
}

// ---- files ----

#ifdef _WIN32
static std::wstring wide(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}
static FILE* open_utf8(const std::string& path, const wchar_t* mode) { return _wfopen(wide(path).c_str(), mode); }
#else
static FILE* open_utf8(const std::string& path, const char* mode) { return fopen(path.c_str(), mode); }
#endif

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
#ifdef _WIN32
    FILE* f = open_utf8(path, L"rb");
#else
    FILE* f = open_utf8(path, "rb");
#endif
    if (!f) return false;
    out.clear();
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        out.insert(out.end(), buf, buf + n);
        if (out.size() > 256u * 1024 * 1024) break;  // not a card or a save
    }
    const bool ok = !ferror(f);
    fclose(f);
    return ok;
}

// Through a temporary file, so that a file that exists is never left half written.
bool write_file(const std::string& path, const std::vector<uint8_t>& data) {
    const std::string tmp = path + ".tmp";
#ifdef _WIN32
    FILE* f = open_utf8(tmp, L"wb");
#else
    FILE* f = open_utf8(tmp, "wb");
#endif
    if (!f) return false;
    bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    ok &= fflush(f) == 0;
    fclose(f);
#ifdef _WIN32
    ok = ok && MoveFileExW(wide(tmp).c_str(), wide(path).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!ok) DeleteFileW(wide(tmp).c_str());
#else
    ok = ok && rename(tmp.c_str(), path.c_str()) == 0;
    if (!ok) ::remove(tmp.c_str());
#endif
    return ok;
}

// A save at `off` in `f`: its entry, then exactly its blocks to the end of the file.
static bool save_at(const std::vector<uint8_t>& f, size_t off, bool swapped, Save& s) {
    if (f.size() < off + kEntry) return false;
    memcpy(s.entry, &f[off], kEntry);
    // MaxDrive's .sav keeps the entry's fields after the maker with each pair of bytes swapped.
    if (swapped)
        for (uint32_t i = 6; i + 1 < kEntry; i += 2) std::swap(s.entry[i], s.entry[i + 1]);
    for (int i = 0; i < 6; i++)
        if (s.entry[i] < 0x20 || s.entry[i] > 0x7E) return false;
    const uint16_t n = s.block_count();
    if (!n || f.size() != off + kEntry + (size_t)n * kBlock) return false;
    s.data.assign(f.begin() + off + kEntry, f.end());
    return true;
}

bool read_saves(const std::string& path, std::vector<Save>& out, std::string& err) {
    std::vector<uint8_t> f;
    if (!read_file(path, f)) {
        err = "cannot read the file";
        return false;
    }
    Save s;
    // .gci: the entry first. .gcs (GameShark): a 0x110-byte header. .sav (MaxDrive): 0x80.
    if (save_at(f, 0, false, s) || save_at(f, 0x110, false, s) || save_at(f, 0x80, true, s)) {
        out.push_back(std::move(s));
        return true;
    }
    Image card;
    std::string why;
    if (card.load(std::move(f), why)) {
        int damaged = 0;
        for (Save& c : card.saves(&damaged)) out.push_back(std::move(c));
        return true;
    }
    err = "not a save (.gci, .gcs, .sav) or a memory card image";
    return false;
}

bool write_gci(const Save& s, const std::string& path, std::string& err) {
    std::vector<uint8_t> f(s.entry, s.entry + kEntry);
    f.insert(f.end(), s.data.begin(), s.data.end());
    if (!write_file(path, f)) {
        err = "cannot write " + path;
        return false;
    }
    return true;
}

std::string gci_name(const Save& s) {
    std::string n = s.maker() + "-" + s.game() + "-" + s.name() + ".gci";
    for (char& c : n)
        if ((unsigned char)c < 0x20 || strchr("\\/:*?\"<>|", c)) c = '_';
    return n;
}

}  // namespace card
