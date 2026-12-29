// Import and export of the game's saves. See save_data.h.
#include "save_data.h"
#include "runtime.h"
#include "settings.h"
#include "hw/memcard.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <system_error>

namespace save_data {

namespace fs = std::filesystem;

// The card's size when the port makes one (exi_init).
constexpr uint32_t kNewCardMbit = 4;

std::string card_path() {
    return g_save_dir ? std::string(g_save_dir) + "/memcard_a.raw" : std::string("saves/memcard_a.raw");
}

bool playing_on_card() { return !g_memcard_path && !g_memcard_empty_since; }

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
        const BackupResult b = back_up(card_file, "import", true);
        if (!b.ok) {
            r.message = "Cannot back the card up: " + b.err + ". Nothing was changed.";
            return r;
        }
        r.backup = b.path;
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

// ---- Backups ----

static Summarizer s_summarizer = nullptr;
void set_summarizer(Summarizer fn) { s_summarizer = fn; }

std::string summarize(const std::vector<card::Save>& saves) {
    if (saves.empty()) return "No save of this game";
    std::string out;
    for (const card::Save& s : saves) {
        std::string t = s_summarizer ? s_summarizer(s) : std::string();
        if (t.empty()) t = s.name() + " (" + std::to_string(s.block_count()) + " blocks)";
        out += (out.empty() ? "" : "; ") + t;
    }
    return out;
}

int backups_to_keep() {
    int n = 10;
    if (const settings::Setting* s = settings::find("saves.backups_keep")) n = (int)s->value();
    return std::max(1, n);
}

std::string backups_dir(const std::string& card_file) {
    return utf8(u8path(card_file).parent_path() / u8path("backups"));
}

// The size of the card the port plays on: a backup of any other size is not one of its own.
constexpr uint64_t kCardBytes = (uint64_t)kNewCardMbit * 1024 * 1024 / 8;

// <stem>.<yyyyMMdd-HHmmss>[-n].<kind><ext>: the time (local) and the kind, if `name` is one.
static bool parse_name(const std::string& card_file, const std::string& name, time_t& when, std::string& kind) {
    const fs::path cp = u8path(card_file);
    const std::string stem = utf8(cp.stem()), ext = utf8(cp.extension());
    if (name.size() < stem.size() + ext.size() + 18 || name.compare(0, stem.size(), stem) != 0 ||
        name[stem.size()] != '.' || name.compare(name.size() - ext.size(), ext.size(), ext) != 0)
        return false;
    const std::string rest = name.substr(stem.size() + 1, name.size() - stem.size() - 1 - ext.size());
    if (rest.size() < 17) return false;
    for (int i = 0; i < 15; i++)
        if (i == 8 ? rest[i] != '-' : !isdigit((unsigned char)rest[i])) return false;
    size_t at = 15;
    if (rest[at] == '-') {
        at++;
        if (at >= rest.size() || !isdigit((unsigned char)rest[at])) return false;
        while (at < rest.size() && isdigit((unsigned char)rest[at])) at++;
    }
    if (at >= rest.size() - 1 || rest[at] != '.') return false;
    kind = rest.substr(at + 1);
    if (kind.find('.') != std::string::npos) return false;
    tm t{};
    t.tm_year = atoi(rest.substr(0, 4).c_str()) - 1900;
    t.tm_mon = atoi(rest.substr(4, 2).c_str()) - 1;
    t.tm_mday = atoi(rest.substr(6, 2).c_str());
    t.tm_hour = atoi(rest.substr(9, 2).c_str());
    t.tm_min = atoi(rest.substr(11, 2).c_str());
    t.tm_sec = atoi(rest.substr(13, 2).c_str());
    t.tm_isdst = -1;
    when = mktime(&t);
    if (when == (time_t)-1) when = 0;
    return true;
}

// Every backup file, newest first, without looking inside.
static std::vector<Backup> collect(const std::string& card_file) {
    std::vector<Backup> out;
    const fs::path card_dir = u8path(card_file).parent_path();
    for (int pass = 0; pass < 2; pass++) {
        // Pass 0: the backups folder. Pass 1: beside the card, where an older version put them.
        const fs::path dir = pass == 0 ? card_dir / u8path("backups") : card_dir;
        std::error_code ec;
        for (fs::directory_iterator it(dir.empty() ? fs::path(".") : dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (!it->is_regular_file(e2)) continue;
            Backup b;
            b.name = utf8(it->path().filename());
            if (!parse_name(card_file, b.name, b.when, b.kind)) continue;
            if (pass == 1 && b.kind != "backup") continue;
            b.path = utf8(it->path());
            b.size = it->file_size(e2);
            b.automatic = pass == 0 && b.kind != "manual";
            out.push_back(std::move(b));
        }
    }
    std::sort(out.begin(), out.end(), [](const Backup& a, const Backup& b) {
        return a.when != b.when ? a.when > b.when : a.name > b.name;
    });
    return out;
}

// Whether `path` is a card the port can play on, and what is on it.
static void inspect(const std::string& path, bool& usable, std::string& summary) {
    usable = false;
    std::vector<uint8_t> raw;
    if (!card::read_file(path, raw)) {
        summary = "Cannot be read";
        return;
    }
    if (raw.size() != kCardBytes) {
        summary = "Not a card of the size this port plays on";
        return;
    }
    card::Image img;
    std::string err;
    if (!img.load(std::move(raw), err)) {
        summary = "Damaged: " + err;
        return;
    }
    std::vector<card::Save> mine;
    for (card::Save& s : img.saves())
        if (s.is_game(game_id())) mine.push_back(std::move(s));
    usable = true;
    summary = summarize(mine);
}

std::vector<Backup> list_backups(const std::string& card_file) {
    // What a file held when last read: the list is asked for every few seconds.
    struct Seen {
        uint64_t size;
        int64_t mtime;
        bool usable;
        std::string summary;
    };
    static std::map<std::string, Seen> seen;
    std::vector<Backup> out = collect(card_file);
    for (Backup& b : out) {
        std::error_code ec;
        const int64_t mtime = (int64_t)fs::last_write_time(u8path(b.path), ec).time_since_epoch().count();
        Seen& s = seen[b.path];
        if (s.summary.empty() || s.size != b.size || s.mtime != mtime) {
            s.size = b.size;
            s.mtime = mtime;
            inspect(b.path, s.usable, s.summary);
        }
        b.usable = s.usable;
        b.summary = s.summary;
    }
    return out;
}

static void prune(const std::string& card_file, const std::string& keep_name) {
    const std::vector<Backup> all = collect(card_file);
    int kept = 0;
    const int limit = backups_to_keep();
    for (const Backup& b : all) {
        if (!b.automatic) continue;
        if (kept++ < limit || b.name == keep_name) continue;
        std::error_code ec;
        fs::remove(u8path(b.path), ec);
        fprintf(stderr, "[save data] removed the old backup %s\n", b.name.c_str());
    }
}

BackupResult back_up(const std::string& card_file, const std::string& kind, bool only_if_changed,
                     const std::string& keep) {
    BackupResult r;
    if (!exists(card_file)) {  // no card yet: nothing to lose
        r.ok = true;
        return r;
    }
    std::vector<uint8_t> raw;
    if (!card::read_file(card_file, raw)) {
        r.err = "cannot read " + card_file;
        return r;
    }
    if (only_if_changed) {
        const std::vector<Backup> all = collect(card_file);
        std::vector<uint8_t> newest;
        if (!all.empty() && all[0].size == raw.size() && card::read_file(all[0].path, newest) && newest == raw) {
            r.ok = true;
            r.path = all[0].path;
            return r;
        }
    }
    const fs::path dir = u8path(backups_dir(card_file));
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path cp = u8path(card_file);
    char stamp[32];
    const time_t now = time(nullptr);
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", localtime(&now));
    for (int n = 1;; n++) {
        const std::string name = utf8(cp.stem()) + "." + stamp + (n > 1 ? "-" + std::to_string(n) : "") + "." + kind +
                                 utf8(cp.extension());
        const std::string full = utf8(dir / u8path(name));
        if (exists(full)) continue;
        if (!card::write_file(full, raw)) {
            r.err = "cannot write " + full;
            return r;
        }
        r.ok = r.made = true;
        r.path = full;
        break;
    }
    prune(card_file, keep);
    return r;
}

bool restore(const std::string& card_file, const std::string& name, std::string& safety, std::string& err) {
    safety.clear();
    const Backup* found = nullptr;
    const std::vector<Backup> all = collect(card_file);
    for (const Backup& b : all)
        if (b.name == name) found = &b;
    if (!found) {
        err = "no backup named " + name;
        return false;
    }
    bool usable = false;
    std::string why;
    inspect(found->path, usable, why);
    if (!usable) {
        err = "the backup cannot be used: " + why;
        return false;
    }
    std::vector<uint8_t> raw;
    if (!card::read_file(found->path, raw)) {
        err = "cannot read " + found->path;
        return false;
    }
    // The card as it is now first, so a restore can be undone.
    const BackupResult safe = back_up(card_file, "restore", true, name);
    if (!safe.ok) {
        err = "cannot back the card up first: " + safe.err;
        return false;
    }
    safety = safe.path;
    const fs::path dir = u8path(card_file).parent_path();
    std::error_code ec;
    if (!dir.empty()) fs::create_directories(dir, ec);
    if (!card::write_file(card_file, raw)) {
        err = "cannot write the memory card " + card_file;
        return false;
    }
    std::vector<uint8_t> check;
    if (!card::read_file(card_file, check) || check != raw) {
        err = "the card did not read back as the backup";
        return false;
    }
    return true;
}

bool remove_backup(const std::string& card_file, const std::string& name, std::string& err) {
    for (const Backup& b : collect(card_file)) {
        if (b.name != name) continue;
        std::error_code ec;
        if (!fs::remove(u8path(b.path), ec) || ec) {
            err = "cannot delete " + b.path;
            return false;
        }
        return true;
    }
    err = "no backup named " + name;
    return false;
}

void start_backup() {
    if (!playing_on_card()) return;
    const BackupResult b = back_up(card_path(), "start", true);
    if (!b.ok) fprintf(stderr, "[save data] cannot back the card up at the start: %s\n", b.err.c_str());
    else if (b.made) fprintf(stderr, "[save data] card backed up to %s\n", b.path.c_str());
}

static std::string when_text(time_t t) {
    if (!t) return "unknown time";
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", localtime(&t));
    return buf;
}

int run_command_line(int argc, char** argv) {
    std::vector<std::string> imports;
    std::string export_dir, restore_name, delete_name;
    bool force = false, backup = false, list_all = false;
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--import-save=", 14)) imports.push_back(argv[i] + 14);
        else if (!strncmp(argv[i], "--export-save=", 14)) export_dir = argv[i] + 14;
        else if (!strncmp(argv[i], "--restore-save=", 15)) restore_name = argv[i] + 15;
        else if (!strncmp(argv[i], "--delete-backup=", 16)) delete_name = argv[i] + 16;
        else if (!strcmp(argv[i], "--backup-save")) backup = true;
        else if (!strcmp(argv[i], "--list-backups")) list_all = true;
        else if (!strcmp(argv[i], "--force")) force = true;
    }
    if (imports.empty() && export_dir.empty() && restore_name.empty() && delete_name.empty() && !backup && !list_all)
        return -1;
    const std::string card_file = card_path();
    if (list_all) {
        const std::vector<Backup> all = list_backups(card_file);
        if (all.empty()) printf("No backups in %s.\n", backups_dir(card_file).c_str());
        for (const Backup& b : all)
            printf("%s  %s  %s  %s\n", b.name.c_str(), when_text(b.when).c_str(), b.kind.c_str(), b.summary.c_str());
        if (imports.empty() && export_dir.empty() && restore_name.empty() && delete_name.empty() && !backup) return 0;
    }
    if (!delete_name.empty()) {
        std::string err;
        if (!remove_backup(card_file, delete_name, err)) {
            fprintf(stderr, "--delete-backup: %s\n", err.c_str());
            return 1;
        }
        printf("Deleted %s.\n", delete_name.c_str());
        if (imports.empty() && export_dir.empty() && restore_name.empty() && !backup) return 0;
    }
    if (backup) {
        const BackupResult b = back_up(card_file, "manual", false);
        if (!b.ok) {
            fprintf(stderr, "--backup-save: %s\n", b.err.c_str());
            return 1;
        }
        if (b.path.empty()) printf("There is no memory card yet, so there is nothing to back up.\n");
        else printf("Backed up to %s\n", b.path.c_str());
    }
    if (!restore_name.empty()) {
        std::string safety, err;
        if (!restore(card_file, restore_name, safety, err)) {
            fprintf(stderr, "--restore-save: %s\n", err.c_str());
            return 1;
        }
        printf("Restored %s to %s.\n", restore_name.c_str(), card_file.c_str());
        if (!safety.empty()) printf("The card as it was is backed up in %s.\n", safety.c_str());
        if (imports.empty() && export_dir.empty()) return 0;
    }
    if (imports.empty() && export_dir.empty()) return 0;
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
