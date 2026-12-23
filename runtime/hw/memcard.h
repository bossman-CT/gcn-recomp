#pragma once
#include <cstdint>
#include <string>
#include <vector>

class MemCard {
public:
    MemCard(const std::string& path, uint32_t size_mbit);
    void select();
    // Returns true if the card raises its (EXI) interrupt, e.g. after erase/program.
    bool deselect();
    uint8_t transfer(uint8_t in, bool reading);
    void flush();
    void format();
    void write_serial(uint8_t* header);
    // Writes an empty formatted card to `path`. The same bytes for the same `formatted_at` (a time
    // from 2000 on), on every PC. False when the file cannot be written.
    static bool make_empty(const std::string& path, uint32_t size_mbit, long long formatted_at);

private:
    MemCard() = default;
    std::string path_;
    uint32_t size_mbit_ = 0;
    std::vector<uint8_t> data_;
    uint8_t status_ = 0;
    uint32_t pos_ = 0;
    uint8_t cmd_ = 0;
    uint32_t addr_ = 0;
    std::vector<uint8_t> prog_;
    bool int_enabled_ = true;
    bool dirty_ = false;
    long long format_time_ = 0;  // 0: now
};
