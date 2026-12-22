// Mods: which are on, and the files the game reads from them. See mods.h.
#include "mods.h"
#include "gx/texture_pack.h"
#include "input_log.h"
#include "platform.h"
#include "runtime.h"
#include "settings.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>

namespace fs = std::filesystem;

namespace mods {

static auto& s_enabled =
    settings::text("mods.enabled", "The mods that are on: their folders' names with | between them. Where two "
                                   "replace one file, the later one wins. The menu's Mods page sets it.");

static std::vector<Mod> g_mods;
static std::vector<std::string> g_running;

// ---------------------------------------------------------------------------
// The replaced files
// ---------------------------------------------------------------------------

struct Piece {
    uint64_t start = 0;  // its offset on the disc the game sees
    uint32_t size = 0;
    PlatFile* file = nullptr;
    std::string path;
};
static bool g_active;
static std::vector<Piece> g_pieces;  // by start
static uint64_t g_first;             // the lowest start: everything below is the disc's
static std::vector<uint8_t> g_fst;
static uint64_t g_fst_off;
static uint64_t g_digest;

bool active() { return g_active; }
uint64_t digest() { return g_digest; }

// Any thread: nothing here changes once start() is done.
static void read_piece(uint64_t offset, uint8_t* p, uint32_t len) {
    auto it = std::upper_bound(g_pieces.begin(), g_pieces.end(), offset,
                               [](uint64_t o, const Piece& x) { return o < x.start; });
    memset(p, 0, len);  // past a file's end: the game rounds a read up to 32 bytes
    if (it == g_pieces.begin()) return;
    const Piece& f = *--it;
    const uint64_t in = offset - f.start;
    if (in >= f.size) return;
    const uint32_t n = (uint32_t)std::min<uint64_t>(len, f.size - in);
    if (plat_read_at(f.file, in, p, n)) return;
    memset(p, 0, len);
    static std::atomic<bool> said{false};
    if (!said.exchange(true))
        fprintf(stderr, "[mods] %s can no longer be read; the game gets zeros for it\n", f.path.c_str());
}

bool read(uint64_t offset, void* dst, uint32_t len, bool (*disc)(uint64_t, void*, uint32_t)) {
    uint8_t* p = (uint8_t*)dst;
    while (len) {
        uint32_t n = len;
        const auto upto = [&](uint64_t end) { n = (uint32_t)std::min<uint64_t>(n, end - offset); };
        const uint64_t fst_end = g_fst_off + g_fst.size();
        if (offset >= g_first) {
            auto next = std::upper_bound(g_pieces.begin(), g_pieces.end(), offset,
                                         [](uint64_t o, const Piece& x) { return o < x.start; });
            if (next != g_pieces.end()) upto(next->start);
            read_piece(offset, p, n);
        } else if (offset >= g_fst_off && offset < fst_end) {
            upto(fst_end);
            memcpy(p, g_fst.data() + (offset - g_fst_off), n);
        } else {
            upto(offset < g_fst_off ? g_fst_off : g_first);
            if (!disc(offset, p, n)) return false;
        }
        offset += n;
        p += n;
        len -= n;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Finding the mods
// ---------------------------------------------------------------------------

static void find_mods() {
    std::error_code ec;
    std::vector<fs::path> roots;
    const std::string exe = plat_exe_dir();
    if (!exe.empty()) roots.push_back(from_utf8(exe) / "mods");
    const fs::path here = fs::current_path(ec) / "mods";
    if (!ec && (roots.empty() || !fs::equivalent(roots[0], here, ec))) roots.push_back(here);
    std::vector<std::string> taken;
    for (const fs::path& root : roots) {
        std::vector<fs::path> dirs;
        fs::directory_iterator it(root, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (it->is_directory(e2)) dirs.push_back(it->path());
        }
        std::sort(dirs.begin(), dirs.end());
        for (const fs::path& dir : dirs) {
            Mod m;
            m.folder = to_utf8(dir.filename());
            m.dir = dir;
            if (!m.folder.empty() && m.folder[0] == '.') continue;
            if (!good_folder_name(m.folder)) {
                fprintf(stderr, "[mods] the folder \"%s\" is left out: a mod's folder cannot have that name\n",
                        printable(m.folder).c_str());
                continue;
            }
            if (index_of(taken, m.folder) >= 0) {
                fprintf(stderr, "[mods] the folder %s is left out: another mod has its name\n", to_utf8(dir).c_str());
                continue;
            }
            taken.push_back(m.folder);
            m.about.name = m.folder;
            const fs::path about = dir / "mod.txt";
            if (!is_own_place(dir)) {
                m.problem = "its folder is a link";
            } else if (!fs::exists(fs::symlink_status(about, ec))) {
                m.problem = "it has no mod.txt";
            } else if (!is_own_place(about)) {
                m.problem = "its mod.txt is a link";
            } else if (!fs::is_regular_file(about, ec)) {  // before it is opened: a pipe would wait
                m.problem = "its mod.txt is not a file";
            } else if (std::ifstream f(about, std::ios::binary); !f) {
                m.problem = "its mod.txt cannot be read";
            } else {
                std::string text(64 * 1024 + 1, '\0');  // a byte more than the most it may have
                f.read(text.data(), (std::streamsize)text.size());
                text.resize((size_t)f.gcount());
                Description d;
                if (!parse_description(text, d, m.problem)) {
                } else if (!d.game.empty() && lower(d.game) != lower(GCN_DISC_ID)) {
                    m.about = d;
                    m.problem = "it is for another game or version (" + d.game + ", and this is " GCN_DISC_ID ")";
                } else {
                    m.about = d;
                }
            }
            if (!m.problem.empty())
                fprintf(stderr, "[mods] %s cannot be used: %s\n", m.folder.c_str(), m.problem.c_str());
            g_mods.push_back(std::move(m));
        }
    }
    std::stable_sort(g_mods.begin(), g_mods.end(),
                     [](const Mod& a, const Mod& b) { return lower(a.folder) < lower(b.folder); });
}

static Mod* find(const std::string& folder) {
    for (Mod& m : g_mods)
        if (lower(m.folder) == lower(folder)) return &m;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Setting up the ones that are on
// ---------------------------------------------------------------------------

// The place of the replaced files: after the largest disc there is, and after every file of this
// one, whichever is further. A file's offset has 32 bits in the table.
constexpr uint64_t kDiscSize = 0x57058000, kAlign = 0x8000, kEnd = 0xFFFF8000;
constexpr uint64_t kMaxFile = 1u << 30;  // the SDK keeps a length in a signed 32-bit number
constexpr int kMaxLines = 20;            // of refusals, and of lost files, in the log for one mod

struct Pick {
    Mod* mod;
    Found found;
};

static void refuse(Mod& m, const std::string& rel, const std::string& why, int& lines) {
    const std::string note = printable(rel) + ": " + why;
    if (++lines <= kMaxLines) {
        m.notes.push_back("Not used: " + note);
        fprintf(stderr, "[mods] %s: not used: %s\n", m.folder.c_str(), note.c_str());
    } else if (lines == kMaxLines + 1) {
        m.notes.push_back("More files are not used.");
        fprintf(stderr, "[mods] %s: more files are not used; only the first %d are listed\n", m.folder.c_str(), kMaxLines);
    }
}

static bool hash_file(PlatFile* f, uint64_t size, uint64_t& out) {
    std::vector<uint8_t> buf((size_t)std::min<uint64_t>(size, 4u << 20));
    out = 0;
    for (uint64_t at = 0; at < size;) {
        const uint32_t n = (uint32_t)std::min<uint64_t>(size - at, buf.size());
        if (!plat_read_at(f, at, buf.data(), n)) return false;
        out = texpack::xxh64(buf.data(), n, out);
        at += n;
    }
    return true;
}

static void set_up(const char* iso_path) {
    const auto t0 = std::chrono::steady_clock::now();
    di_init(iso_path);
    uint8_t hdr[0x440];
    const auto be = [&](size_t at) {
        return (uint32_t)hdr[at] << 24 | (uint32_t)hdr[at + 1] << 16 | (uint32_t)hdr[at + 2] << 8 | hdr[at + 3];
    };
    if (!iso_read(0, hdr, sizeof hdr)) return;  // boot_load says so
    const uint32_t fst_off = be(0x424), fst_size = be(0x428);
    std::vector<uint8_t> fst;
    std::vector<DiscFile> files;
    if (fst_size <= (64u << 20)) fst.resize(fst_size);
    if (fst.empty() || !iso_read(fst_off, fst.data(), fst_size) || !read_file_table(fst, files)) {
        fprintf(stderr, "[mods] no mod is used: the disc's file table cannot be read\n");
        return;
    }
    std::map<std::string, size_t> on_disc;
    uint64_t at = kDiscSize;
    for (size_t i = 0; i < files.size(); i++) {
        on_disc.emplace(lower(files[i].path), i);
        at = std::max(at, (uint64_t)files[i].offset + files[i].size);
    }

    std::map<size_t, Pick> picks;  // by the disc file's index, so in the table's order
    std::map<const Mod*, int> lost;
    for (const std::string& folder : g_running) {
        Mod& m = *find(folder);
        int lines = 0;
        const fs::path dir = m.dir / "files";
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(dir, ec))) {
            if (fs::exists(fs::symlink_status(m.dir / "textures", ec))) continue;
            m.notes.push_back("It has no files folder and no textures folder.");
            fprintf(stderr, "[mods] %s: it has no files folder and no textures folder, so it replaces nothing\n",
                    m.folder.c_str());
            continue;
        }
        if (!is_own_place(dir) || !fs::is_directory(dir, ec)) {
            refuse(m, "files", "it is not a plain folder", lines);
            continue;
        }
        std::vector<Found> found;
        std::vector<Refused> refused;
        list_files(dir, found, refused);
        for (const Refused& r : refused) refuse(m, r.rel, r.why, lines);
        std::map<std::string, bool> mine;
        for (Found& f : found) {
            const auto it = on_disc.find(lower(f.rel));
            if (is_code(f.rel)) refuse(m, f.rel, "it is the game's code, which a mod cannot replace", lines);
            else if (it == on_disc.end()) refuse(m, f.rel, "the disc has no file with this path", lines);
            else if (!f.size) refuse(m, f.rel, "it is empty", lines);
            else if (f.size > kMaxFile) refuse(m, f.rel, "it is larger than 1 GB", lines);
            else if (!mine.emplace(it->first, true).second) refuse(m, f.rel, "the mod has this path twice", lines);
            else {
                const auto [p, fresh] = picks.try_emplace(it->second, Pick{&m, f});
                if (fresh) continue;
                Mod& loser = *p->second.mod;
                p->second = Pick{&m, f};
                if (const int n = ++lost[&loser]; n <= kMaxLines) {
                    loser.notes.push_back(files[it->second].path + ": " + m.about.name + " replaces it too, and wins.");
                    fprintf(stderr, "[mods] %s: both %s and %s replace it; %s wins\n", files[it->second].path.c_str(),
                            loser.folder.c_str(), m.folder.c_str(), m.folder.c_str());
                } else if (n == kMaxLines + 1) {
                    loser.notes.push_back("Later mods replace more of its files.");
                    fprintf(stderr, "[mods] %s: later mods replace more of its files; only the first %d are listed\n",
                            loser.folder.c_str(), kMaxLines);
                }
            }
        }
    }

    uint64_t digest = 0, bytes = 0;
    for (auto& [i, pick] : picks) {
        const DiscFile& d = files[i];
        int lines = 0;
        // Opened now and kept open: a file that changes later would part the run from its digest.
        PlatFile* f = plat_open_read_utf8(to_utf8(pick.found.file));
        std::error_code ec;
        const uint64_t size = f ? fs::file_size(pick.found.file, ec) : 0;
        uint64_t h = 0;
        const char* why = nullptr;
        if (!f || ec || !size || size > kMaxFile || !hash_file(f, size, h)) why = "it cannot be read";
        const uint64_t start = (at + kAlign - 1) / kAlign * kAlign;
        if (!why && start + size > kEnd) why = "the mods' files are too large together";
        if (why) {
            if (f) plat_close(f);
            refuse(*pick.mod, pick.found.rel, why, lines);
            continue;
        }
        at = start + size;
        bytes += size;
        set_file_table_entry(fst, d.entry, (uint32_t)start, (uint32_t)size);
        g_pieces.push_back({start, (uint32_t)size, f, d.path});
        pick.mod->used++;
        const std::string path = lower(d.path);
        digest = texpack::xxh64(path.data(), path.size(), digest);
        digest = texpack::xxh64(&size, sizeof size, digest);
        digest = texpack::xxh64(&h, sizeof h, digest);
    }
    if (g_pieces.empty()) return;
    g_fst = std::move(fst);
    g_fst_off = fst_off;
    g_first = g_pieces.front().start;
    g_digest = digest ? digest : 1;
    g_active = true;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    fprintf(stderr, "[mods] files of the disc replaced: %zu (%.1f MB, read in %.0f ms): %s\n", g_pieces.size(),
            (double)bytes / (1 << 20), ms, summary().c_str());
}

// The textures folders of the mods in `want`, for the renderer.
static void set_up_textures(const std::vector<std::string>& want) {
    std::vector<texpack::ModFolder> folders;
    for (const std::string& folder : want) {
        Mod* m = find(folder);
        if (!m || !m->problem.empty()) continue;
        const fs::path dir = m->dir / "textures";
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(dir, ec))) continue;
        if (int lines = 0; !is_own_place(dir) || !fs::is_directory(dir, ec)) {
            refuse(*m, "textures", "it is not a plain folder", lines);
            continue;
        }
        m->running = true;
        m->textures = (int)folders.size();
        folders.push_back({m->folder, dir});
    }
    texpack::set_mods(std::move(folders));
}

void start(const char* iso_path) {
    find_mods();
    std::vector<std::string> want = chosen();
    std::vector<std::string> logged;
    uint64_t logged_digest = 0;
    const bool replay = input_replay_mods(logged, logged_digest);
    if (replay && !s_enabled.overridden()) want = logged;
    for (const std::string& folder : want) {
        Mod* m = find(folder);
        if (!m) fprintf(stderr, "[mods] %s is on, but the mods folder does not have it\n", printable(folder).c_str());
        else if (!m->problem.empty()) fprintf(stderr, "[mods] %s is on, but it cannot be used\n", m->folder.c_str());
        else {
            m->running = true;
            g_running.push_back(m->folder);
        }
    }
    if (!g_running.empty()) set_up(iso_path);
    set_up_textures(chosen());
    if (replay && g_digest != logged_digest) {
        std::string names;
        for (const std::string& n : logged) names += (names.empty() ? "" : ", ") + printable(n);
        fprintf(stderr, "[mods] this replay was recorded with other mods, so it can part from its recording. The recording: "
                        "%016llx (%s). This run: %s\n",
                (unsigned long long)logged_digest, names.empty() ? "none" : names.c_str(), summary().c_str());
    }
    fflush(stderr);
}

std::string summary() {
    if (!g_digest) return "none";
    char hex[24];
    snprintf(hex, sizeof hex, "%016llx", (unsigned long long)g_digest);
    std::string names;
    for (const std::string& folder : g_running)
        if (const Mod& m = *find(folder); m.used) names += (names.empty() ? "" : ", ") + m.about.name +
                                                           (m.about.version.empty() ? "" : " " + m.about.version);
    return std::string(hex) + " (" + printable(names, 300) + ")";
}

std::string log_lines() {
    if (!g_digest) return {};
    char line[64];
    snprintf(line, sizeof line, "# mods %016llx %zu\n", (unsigned long long)g_digest, g_pieces.size());
    std::string s = line;
    for (const std::string& folder : g_running)
        if (find(folder)->used) s += "# mod " + folder + "\n";
    return s;
}

// ---------------------------------------------------------------------------
// For the menu
// ---------------------------------------------------------------------------

const std::vector<Mod>& all() { return g_mods; }
const std::vector<std::string>& running() { return g_running; }
std::vector<std::string> chosen() { return split_list(s_enabled.get()); }
void choose(const std::vector<std::string>& v) { s_enabled.set(join_list(v)); }

}  // namespace mods
