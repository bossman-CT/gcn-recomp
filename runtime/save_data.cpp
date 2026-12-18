// Import and export of the game's saves. See save_data.h.
#include "save_data.h"
#include "runtime.h"
#include "hw/memcard.h"
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <system_error>

namespace save_data {

namespace fs = std::filesystem;

// The card's size when the port makes one (exi_init).
constexpr uint32_t kNewCardMbit = 4;

std::string card_path() {
    return g_save_dir ? std::string(g_save_dir) + "/memcard_a.raw" : std::string("saves/memcard_a.raw");
}

bool playing_on_card() { return !g_memcard_path; }

const char* game_id() { return GCN_DISC_ID; }

// Paths are UTF-8 strings here; fs::path takes and gives them through char8_t from C++20.
static fs::path u8path(const std::string& s) {
#if defined(__cpp_char8_t)
    return fs::path(std::u8string(s.begin(), s.end()));
#else
    return fs::u8path(s);
#endif
}
static std::string utf8(const fs::path& p) {
    const auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

static bool exists(const std::string& path) {
    std::error_code ec;
    return fs::is_regular_file(u8path(path), ec);
}

bool list(const std::string& card, std::vector<card::Save>& out, std::string& err) {
    out.clear();
    if (!exists(card)) return true;
    std::vector<uint8_t> raw;
    card::Image img;
    if (!card::read_file(card, raw)) {
        err = "cannot read " + card;
        return false;
    }
    if (!img.load(std::move(raw), err)) return false;
    for (card::Save& s : img.saves())
        if (s.is_game(game_id())) out.push_back(std::move(s));
    return true;
}

// <stem>.<yyyyMMdd-HHmmss>.backup<ext> beside the card, as tools/route-common.ps1 names it
// in the game projects; a second one in the same second gets -2, -3...
static std::string backup_name(const std::string& card) {
    const fs::path p = u8path(card);
    char stamp[32];
    const time_t now = time(nullptr);
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", localtime(&now));
    for (int n = 1;; n++) {
        std::string name = utf8(p.stem()) + "." + stamp + (n > 1 ? "-" + std::to_string(n) : "") + ".backup" +
                           utf8(p.extension());
        const std::string full = utf8(p.parent_path() / u8path(name));
        if (!exists(full)) return full;
    }
}

// The saves in one source: a file, or each save file and card image in a folder.
static bool gather(const std::string& src, std::vector<card::Save>& out, std::string& err) {
    std::error_code ec;
    const fs::path p = u8path(src);
    if (!fs::is_directory(p, ec)) {
        std::string why;
        if (!card::read_saves(src, out, why)) {
            err = utf8(p.filename()) + ": " + why;
            return false;
        }
        return true;
    }
    int found = 0;
    for (fs::directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        std::string ext = utf8(it->path().extension());
        for (char& c : ext) c = (char)tolower((unsigned char)c);
        if (ext != ".gci" && ext != ".gcs" && ext != ".sav" && ext != ".raw") continue;
        std::string why;
        if (card::read_saves(utf8(it->path()), out, why)) found++;
    }
    if (!found) {
        err = "no saves (.gci, .gcs, .sav) or card images in " + src;
        return false;
    }
    return true;
}

static std::string join(const std::vector<std::string>& v) {
    std::string s;
    for (size_t i = 0; i < v.size(); i++) s += (i ? ", " : "") + v[i];
    return s;
}

Report import(const std::string& card_file, const std::vector<std::string>& sources, bool replace, bool write) {
    Report r;
    // The saves to import: this game's only, and each file once (the first source wins).
    std::vector<card::Save> all, mine;
    for (const std::string& src : sources) {
        if (!gather(src, all, r.message)) return r;
    }
    int others = 0;
    for (card::Save& s : all) {
        if (!s.is_game(game_id())) {
            others++;
            continue;
        }
        bool dup = false;
        for (const card::Save& m : mine) dup |= m.same_file(s);
        if (!dup) mine.push_back(std::move(s));
    }
    if (mine.empty()) {
        r.result = Report::Nothing;
        char msg[160];
        snprintf(msg, sizeof(msg), "No save of this game (%.4s, maker %.2s) is there%s.", game_id(), game_id() + 4,
                 others ? "; only saves of other games" : "");
        r.message = msg;
        return r;
    }

    // The card: the one there, or a new one as the game would get.
    const bool had_card = exists(card_file);
    if (!had_card && !write) {
        // Nothing on a card that isn't there to replace.
        for (const card::Save& s : mine) r.added.push_back(s.name());
        r.result = Report::Imported;
        return r;
    }
    if (!had_card) {
        const fs::path dir = u8path(card_file).parent_path();
        std::error_code ec;
        if (!dir.empty()) fs::create_directories(dir, ec);
        MemCard fresh(card_file, kNewCardMbit);  // formats and writes it
    }
    std::vector<uint8_t> before;
    if (!card::read_file(card_file, before)) {
        r.message = "Cannot read the memory card " + card_file + ".";
        return r;
    }
    card::Image img;
    std::string err;
    if (!img.load(before, err)) {
        r.message = "The memory card " + card_file + " cannot be used: " + err + ". Nothing was changed.";
        return r;
    }
    for (const card::Save& s : mine)
        if (img.find(s) >= 0) r.replaced.push_back(s.name());
    if (!r.replaced.empty() && !replace) {
        r.result = Report::NeedsReplace;
        r.message = "The memory card already has " + join(r.replaced) + ". Nothing was changed.";
        return r;
    }
    for (const card::Save& s : mine) {
        if (const int slot = img.find(s); slot >= 0) img.remove(slot);
        if (!img.add(s, err)) {
            r.message = "Cannot import " + s.name() + ": " + err + ". Nothing was changed.";
            return r;
        }
        r.added.push_back(s.name());
    }
    img.commit();
    if (!write) {
        r.result = Report::Imported;
        return r;
    }

    // Read the new card back as the game would: every save there, byte for byte.
    {
        card::Image check;
        std::string why;
        bool ok = check.load(img.raw(), why);
        for (const card::Save& s : mine) {
            bool found = false;
            for (const card::Save& c : check.saves())
                found |= c.same_file(s) && c.data == s.data;
            ok &= found;
        }
        if (!ok) {
            r.message = "The import failed a check of the new card. Nothing was changed.";
            return r;
        }
    }
    if (had_card) {
        r.backup = backup_name(card_file);
        if (!card::write_file(r.backup, before)) {
            r.message = "Cannot write the backup " + r.backup + ". Nothing was changed.";
            r.backup.clear();
            return r;
        }
    }
    if (!card::write_file(card_file, img.raw())) {
        r.message = "Cannot write the memory card " + card_file + ". Nothing was changed.";
        return r;
    }
    r.result = Report::Imported;
    r.message = "Imported " + join(r.added) + ".";
    if (!r.replaced.empty()) r.message += " It replaced the save of the same name.";
    if (others) r.message += " Saves of other games were left out.";
    return r;
}

bool export_gci(const std::string& card_file, const std::string& dir, std::vector<std::string>& written,
                std::string& err) {
    std::vector<card::Save> saves;
    if (!list(card_file, saves, err)) return false;
    if (saves.empty()) {
        err = "the memory card has no save of this game";
        return false;
    }
    std::error_code ec;
    fs::create_directories(u8path(dir), ec);
    for (const card::Save& s : saves) {
        const std::string path = utf8(u8path(dir) / u8path(card::gci_name(s)));
        if (!card::write_gci(s, path, err)) return false;
        written.push_back(path);
    }
    return true;
}

int run_command_line(int argc, char** argv) {
    std::vector<std::string> imports;
    std::string export_dir;
    bool force = false;
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--import-save=", 14)) imports.push_back(argv[i] + 14);
        else if (!strncmp(argv[i], "--export-save=", 14)) export_dir = argv[i] + 14;
        else if (!strcmp(argv[i], "--force")) force = true;
    }
    if (imports.empty() && export_dir.empty()) return -1;
    const std::string card_file = card_path();
    if (!export_dir.empty()) {
        std::vector<std::string> written;
        std::string err;
        if (!export_gci(card_file, export_dir, written, err)) {
            fprintf(stderr, "--export-save: %s\n", err.c_str());
            return 1;
        }
        for (const std::string& w : written) printf("Exported %s\n", w.c_str());
        if (imports.empty()) return 0;
    }
    const Report r = import(card_file, imports, force);
    if (r.result == Report::Imported) {
        printf("%s\n", r.message.c_str());
        if (!r.backup.empty()) printf("The previous card is backed up in %s.\n", r.backup.c_str());
        printf("The card is %s.\n", card_file.c_str());
        return 0;
    }
    fprintf(stderr, "--import-save: %s\n", r.message.c_str());
    if (r.result == Report::NeedsReplace) {
        fprintf(stderr, "Add --force to replace it. The current card is backed up first.\n");
        return 2;
    }
    return 1;
}

}  // namespace save_data
