// External Interface: IPL device (SRAM / RTC / UART). Memory cards: not present (yet).
#include "../runtime.h"
#include "../platform.h"
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <memory>
#include <string>
#include <vector>
#include "memcard.h"
#include "../menu.h"
#include "../settings.h"

static std::unique_ptr<MemCard> g_card_a;

struct ExiChannel {
    uint32_t csr, mar, len, cr, data;
};
static ExiChannel g_exi[3];

// ---- IPL device (channel 0, CS1) ----
static uint8_t g_sram[64];
static uint32_t g_ipl_addr;
static bool g_ipl_have_cmd;
static uint32_t g_ipl_pos;
static std::string g_uart_line;

// The system fonts the SDK's OSInitFont reads from the IPL ROM, as Yay0-compressed images,
// served at the ROM offsets the font loader reads. They come from the player's own IPL dump
// when there is a known one (the console's own fonts, which cannot be shipped), else from
// a pair of substitutes made with Dolphin's gc-font-tool: fonts/rounded/ (M PLUS Rounded 1c,
// the closer match, used without a dump) or fonts/ (Droid Sans, the older pair).
// GCN_FONT_DIR overrides where the substitutes are loaded from.
#ifndef GCN_DEFAULT_FONT_DIR
#define GCN_DEFAULT_FONT_DIR "fonts"
#endif
static constexpr uint32_t kRomFontSjis = 0x001AFF00, kRomFontAnsi = 0x001FCF00;
// The fonts' sizes in a dump, and the size of a dump: the ROM is 2 MiB.
static constexpr uint32_t kRomFontSjisSize = 0x0004A24D, kRomFontAnsiSize = 0x00002575;
static constexpr uint32_t kIplSize = 0x00200000;
static std::vector<uint8_t> g_font_sjis, g_font_ansi;

enum SystemFont { kFontConsole, kFontRounded, kFontDroid };
static auto& s_system_font =
    settings::choice("graphics.system_font", "Graphics/Text", "System font",
                     {"Console", "Rounded substitute", "Droid Sans substitute"}, kFontConsole)
        // Before there were two substitutes, the one choice was "Substitute": Droid Sans.
        .alias("Substitute", kFontDroid)
        .flags(settings::Restart)
        .help("The font the console keeps in its IPL ROM, for a game's system text. Console reads it from "
              "your own IPL dump, IPL.bin in the save folder (or the file GCN_IPL names), when that is a known "
              "dump. Without one the game uses the Rounded substitute, a free font (M PLUS Rounded 1c) close "
              "to the console's. Droid Sans substitute is the older, narrower free font.");
// Which font is in use and why, for the menu and the log; written once, at exi_init.
static char g_font_note[320] = "System font: not loaded yet.";
static const bool s_font_note = [] {
    menu::note("Graphics/Text", g_font_note);
    return true;
}();

// `sub` is the substitute's folder under the font directory: "" or "rounded/".
static std::vector<uint8_t> load_rom_font(const char* sub, const char* name) {
    const char* dir = getenv("GCN_FONT_DIR");
    const std::string path = std::string(dir && *dir ? dir : GCN_DEFAULT_FONT_DIR) + "/" + sub + name;
    std::ifstream f(path, std::ios::binary);
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (data.size() < 4 || memcmp(data.data(), "Yay0", 4) != 0) {
        fprintf(stderr, "[ipl] font %s missing or not Yay0: system text will be blank\n", path.c_str());
        return {};
    }
    return data;
}

// CRC-32 (the zlib one), the hash the known IPL dumps are listed by.
static uint32_t crc32_of(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

// The IPL ROM revisions known as good dumps, by the CRC-32 of the 2 MiB ROM (Redump's list).
struct KnownIpl {
    uint32_t crc;
    const char* name;
};
static constexpr KnownIpl kKnownIpls[] = {
    {0x6DAC1F2Au, "NTSC 1.0"},           {0xD5E6FEEAu, "NTSC 1.1"},
    {0xD235E3F9u, "NTSC 1.2 (DOL-001)"}, {0x86573808u, "NTSC 1.2 (DOL-101)"},
    {0x667D0B64u, "MPAL 1.1"},           {0x4F319F43u, "PAL 1.0"},
    {0xAD1B7F16u, "PAL 1.2"},            {0xD1883221u, "Triforce 1.0"},
};

// Where the player's IPL dump is: GCN_IPL, else IPL.bin (or ipl.bin) in the save directory.
static std::string ipl_dump_path() {
    if (const char* p = getenv("GCN_IPL"); p && *p) return p;
    const std::string dir = g_save_dir ? g_save_dir : "saves";
    const std::string upper = dir + "/IPL.bin", lower = dir + "/ipl.bin";
    if (!plat_readable(upper.c_str()) && plat_readable(lower.c_str())) return lower;
    return upper;
}

// The fonts from the player's IPL dump. True with both fonts read; false, with `why` said,
// when there is no dump or it is not one to use. GCN_IPL_ANY_HASH=1 takes a dump whose hash
// is not known, for a test with a made-up ROM.
static bool load_ipl_fonts(std::string& why) {
    const std::string path = ipl_dump_path();
    char buf[200];
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        why = "no IPL dump at " + path;
        return false;
    }
    std::vector<uint8_t> rom(kIplSize);
    f.read((char*)rom.data(), kIplSize);
    if ((size_t)f.gcount() != kIplSize) {
        snprintf(buf, sizeof(buf), "%s is %u bytes, not an IPL dump (2 MiB)", path.c_str(), (unsigned)f.gcount());
        why = buf;
        return false;
    }
    const uint32_t crc = crc32_of(rom.data(), kIplSize);
    const char* name = nullptr;
    for (const KnownIpl& k : kKnownIpls)
        if (k.crc == crc) name = k.name;
    const char* any = getenv("GCN_IPL_ANY_HASH");
    const bool any_hash = any && *any && strcmp(any, "0") != 0;
    if (!name && !any_hash) {
        snprintf(buf, sizeof(buf), "%s is not a known IPL dump (CRC32 %08X)", path.c_str(), crc);
        why = buf;
        return false;
    }
    const uint8_t* sjis = rom.data() + kRomFontSjis;
    const uint8_t* ansi = rom.data() + kRomFontAnsi;
    if (memcmp(sjis, "Yay0", 4) != 0 || memcmp(ansi, "Yay0", 4) != 0) {
        snprintf(buf, sizeof(buf), "%s has no fonts at the font offsets", path.c_str());
        why = buf;
        return false;
    }
    g_font_sjis.assign(sjis, sjis + kRomFontSjisSize);
    g_font_ansi.assign(ansi, ansi + kRomFontAnsiSize);
    if (name) snprintf(buf, sizeof(buf), "%s, IPL %s", path.c_str(), name);
    else snprintf(buf, sizeof(buf), "%s, CRC32 %08X not known, hash check skipped (GCN_IPL_ANY_HASH)", path.c_str(), crc);
    why = buf;
    return true;
}

// Chooses the fonts: the console's from the dump when the setting allows and the dump is
// good, else the substitutes. Says which, once, in the log and in the menu.
static void load_system_fonts() {
    std::string why;
    // Two players may differ in the setting and in having a dump.
    const int choice = neutral_host() ? (int)kFontRounded : s_system_font.get();
    if (choice == kFontConsole && load_ipl_fonts(why)) {
        snprintf(g_font_note, sizeof(g_font_note), "In use: the console's font, from %s.", why.c_str());
    } else {
        const bool droid = choice == kFontDroid;
        if (neutral_host()) why = "both players of a netplay session use it";
        else if (choice != kFontConsole) why = "it is chosen";
        const char* sub = droid ? "" : "rounded/";
        g_font_ansi = load_rom_font(sub, "font_western.bin");
        g_font_sjis = load_rom_font(sub, "font_japanese.bin");
        snprintf(g_font_note, sizeof(g_font_note), "In use: the %s substitute font (%s).",
                 droid ? "Droid Sans" : "Rounded", why.c_str());
    }
    fprintf(stderr, "[ipl] System font: %s\n", g_font_note + 8);
}

// A digest of the system fonts in use, for netplay to compare (netplay.cpp): the guest reads
// them into its memory, so both players need the same.
uint64_t exi_font_digest() {
    uint64_t h = 0xCBF29CE484222325ull;
    for (const auto* v : {&g_font_ansi, &g_font_sjis}) {
        for (uint8_t b : *v) h = (h ^ b) * 0x100000001B3ull;
        h = (h ^ v->size()) * 0x100000001B3ull;
    }
    return h;
}

static void sram_init() {
    memset(g_sram, 0, sizeof(g_sram));
    // counter_bias = 0, display_offset_h = 0, ntd = 0, lang = 0 (English), flags = stereo|...
    g_sram[0x13] = 0x2C;
    // OSSramEx: flashID[2][12] at 0x14 (zero), flashIDCheckSum[2] at 0x3A must equal ~sum(flashID).
    g_sram[0x3A] = 0xFF;
    g_sram[0x3B] = 0xFF;
    uint16_t sum = 0, inv = 0;
    for (int i = 0x0C; i < 0x14; i += 2) {
        uint16_t w = (uint16_t)((g_sram[i] << 8) | g_sram[i + 1]);
        sum += w;
        inv += (uint16_t)~w;
    }
    g_sram[0] = sum >> 8; g_sram[1] = (uint8_t)sum;
    g_sram[2] = inv >> 8; g_sram[3] = (uint8_t)inv;
}

// The RTC runs on guest time from a base the frontend sets (the input log's start time
// on a replay, the wall clock otherwise), so a replay sees the recording's calendar.
static bool g_neutral_host;
void set_neutral_host(bool on) { g_neutral_host = on; }
bool neutral_host() { return g_neutral_host; }

static time_t g_rtc_base;
void rtc_set_base(time_t utc) { g_rtc_base = utc; }

static uint32_t rtc_now() {
    // seconds since 2000-01-01 00:00:00 local time
    if (!g_rtc_base) g_rtc_base = time(nullptr);
    time_t t = g_rtc_base + (time_t)(now_ticks() / TB_FREQ);
    time_t local = neutral_host() ? t : t + plat_utc_offset_seconds();
    return (uint32_t)(local - 946684800);
}

static uint8_t ipl_transfer_byte(uint8_t in) {
    if (!g_ipl_have_cmd) {
        g_ipl_addr = (g_ipl_addr << 8) | in;
        if (++g_ipl_pos == 4) { g_ipl_have_cmd = true; g_ipl_pos = 0; }
        return 0;
    }
    bool write = g_ipl_addr & 0x80000000u;
    uint32_t addr = g_ipl_addr & 0x7FFFFFFFu;
    uint8_t out = 0;
    if ((addr & 0x7FFFFF00u) == 0x20000000u) {  // RTC
        uint32_t rtc = rtc_now();
        if (!write && g_ipl_pos < 4) out = (uint8_t)(rtc >> (24 - 8 * g_ipl_pos));
    } else if ((addr & 0x7FFFFF00u) == 0x20000100u) {  // SRAM
        uint32_t o = ((addr - 0x20000100u) >> 6) + g_ipl_pos;
        if (o < 64) {
            if (write) g_sram[o] = in; else out = g_sram[o];
        }
    } else if ((addr & 0x7FFFFF00u) == 0x20010000u) {  // UART
        if (write && g_ipl_pos > 0) {  // first byte after cmd is a length/pad byte on some SDKs
            if (in == '\n' || in == '\r') {
                if (!g_uart_line.empty()) LOG(LOG_OS, "UART: %s", g_uart_line.c_str());
                g_uart_line.clear();
            } else if (in) g_uart_line.push_back((char)in);
        }
    } else if (!write) {
        // ROM, addressed in 64-byte units: the two fonts and nothing else.
        const uint32_t rom = (addr >> 6) + g_ipl_pos;
        if (rom >= kRomFontAnsi && rom - kRomFontAnsi < g_font_ansi.size()) out = g_font_ansi[rom - kRomFontAnsi];
        else if (rom >= kRomFontSjis && rom - kRomFontSjis < g_font_sjis.size()) out = g_font_sjis[rom - kRomFontSjis];
        else if (g_ipl_pos == 0) LOG(LOG_EXI, "IPL ROM read at %08X (unsupported)", addr >> 6);
    }
    g_ipl_pos++;
    return out;
}

static void ipl_deselect() { g_ipl_have_cmd = false; g_ipl_pos = 0; g_ipl_addr = 0; }

// ---- generic ----
static int selected_device(int ch) {
    uint32_t cs = (g_exi[ch].csr >> 7) & 7;
    if (cs & 1) return 0;
    if (cs & 2) return 1;
    if (cs & 4) return 2;
    return -1;
}

static uint8_t device_byte(int ch, int dev, uint8_t in, bool reading) {
    if (ch == 0 && dev == 1) return ipl_transfer_byte(in);
    if (ch == 0 && dev == 0 && g_card_a) return g_card_a->transfer(in, reading);
    return 0xFF;
}

static void exi_update_irq() {
    bool irq = false;
    for (auto& c : g_exi) {
        if ((c.csr & 0x2) && (c.csr & 0x1)) irq = true;
        if ((c.csr & 0x8) && (c.csr & 0x4)) irq = true;
        if ((c.csr & 0x800) && (c.csr & 0x400)) irq = true;
    }
    pi_set_interrupt(INT_EXI, irq);
}

static void exi_transfer(int ch) {
    ExiChannel& c = g_exi[ch];
    int dev = selected_device(ch);
    uint32_t rw = (c.cr >> 2) & 3;
    if (c.cr & 2) {  // DMA
        uint8_t* p = phys_ptr(c.mar);
        for (uint32_t i = 0; i < c.len; i++) {
            uint8_t o = device_byte(ch, dev, rw == 1 ? p[i] : 0, rw != 1);
            if (rw == 0) p[i] = o;
        }
        c.mar += c.len;
        c.len = 0;
    } else {
        uint32_t n = ((c.cr >> 4) & 3) + 1;
        uint32_t result = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint8_t in = (uint8_t)(c.data >> (24 - 8 * i));
            uint8_t o = device_byte(ch, dev, rw != 0 ? in : 0, rw != 1);
            result |= (uint32_t)o << (24 - 8 * i);
        }
        if (rw != 1) c.data = result;
    }
    c.cr &= ~1u;
    c.csr |= 0x8;  // TCINT
    exi_update_irq();
}

const char* g_save_dir;
// Set before boot to use a specific card file instead of <save dir>/memcard_a.raw. A replay
// points this at its scratch copy of the logged run's card.
const char* g_memcard_path;
// Set before boot (to a time from 2000 on) for an empty card in memory, formatted at that time,
// in place of any file. A netplay session plays on one (netplay.h).
long long g_memcard_empty_since;

void exi_init() {
    sram_init();
    load_system_fonts();
    if (g_memcard_empty_since) {
        g_card_a = std::make_unique<MemCard>(kEmulatedCardMbit, g_memcard_empty_since);
        return;
    }
    const std::string path = g_memcard_path ? std::string(g_memcard_path)
                           : g_save_dir ? std::string(g_save_dir) + "/memcard_a.raw"
                                        : std::string("saves/memcard_a.raw");
    g_card_a = std::make_unique<MemCard>(path, kEmulatedCardMbit);
}

uint32_t exi_read32(uint32_t off) {
    int ch = off / 0x14;
    if (ch > 2) return 0;
    ExiChannel& c = g_exi[ch];
    switch (off % 0x14) {
    case 0x00: {
        uint32_t v = c.csr & ~0x1000u;
        if (ch == 0 && g_card_a) v |= 0x1000;  // EXT: memory card inserted in slot A
        // EXT: device attached. Channel 0/1 memory cards: absent. Channel 2 (AD16): absent.
        return v;
    }
    case 0x04: return c.mar;
    case 0x08: return c.len;
    case 0x0C: return c.cr;
    case 0x10: return c.data;
    }
    return 0;
}

void exi_write32(uint32_t off, uint32_t v) {
    int ch = off / 0x14;
    if (ch > 2) return;
    ExiChannel& c = g_exi[ch];
    switch (off % 0x14) {
    case 0x00: {
        int old_dev = selected_device(ch);
        uint32_t clr = v & (0x2 | 0x8 | 0x800);
        uint32_t keep = c.csr & (0x2 | 0x8 | 0x800 | 0x2000);
        keep &= ~clr;
        c.csr = (v & ~(0x2u | 0x8u | 0x800u | 0x1000u)) | keep;
        int new_dev = selected_device(ch);
        if (old_dev != new_dev && ch == 0 && old_dev == 1) ipl_deselect();
        if (new_dev == 1 && ch == 0 && old_dev != 1) ipl_deselect();
        if (ch == 0 && g_card_a && old_dev != new_dev) {
            if (old_dev == 0 && g_card_a->deselect()) {
                // Card signals completion of erase/program via its EXI interrupt.
                event_schedule_in(TB_FREQ / 2000, [] { g_exi[0].csr |= 0x2; exi_update_irq(); });
            }
            if (new_dev == 0) g_card_a->select();
        }
        exi_update_irq();
        break;
    }
    case 0x04: c.mar = v & 0x03FFFFE0; break;
    case 0x08: c.len = v & 0x03FFFFE0; break;
    case 0x0C:
        if (!(ch == 0 && selected_device(ch) == 1))
            LOG(LOG_EXI, "EXI ch%d dev%d xfer cr=%02X data=%08X len=%X csr=%08X", ch, selected_device(ch), v & 0x3F, c.data, c.len, c.csr);
        c.cr = v & 0x3F;
        if (v & 1) exi_transfer(ch);
        break;
    case 0x10: c.data = v; break;
    }
}
