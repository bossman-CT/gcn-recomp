// Mods: which are on, and the files the game reads from them. See mods.h.
#include "mods.h"
#include "gx/texture_pack.h"
#include "mods_pack.h"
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
#include <set>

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

// A mod's file. Opened at the start and kept: one that changes later would part the run from its
// digest. A small one that goes into a pack is in memory instead, since a mod can have thousands.
struct ModFile {
    PlatFile* file = nullptr;
    std::vector<uint8_t> bytes;
    uint32_t size = 0;
};
static bool read_mod_file(const ModFile& f, uint64_t at, void* dst, uint32_t n) {
    if (at + n > f.size) return false;
    if (f.file) return plat_read_at(f.file, at, dst, n);
    memcpy(dst, f.bytes.data() + at, n);
    return true;
}

struct Span {
    uint32_t in = 0;  // where it is in the file that the game sees
    Part part;
};
struct Piece {
    uint64_t start = 0;  // its offset on the disc the game sees
    uint32_t size = 0;
    std::vector<Span> spans;  // by `in`, with no space between them
    std::string path;
};
static bool g_active;
static std::vector<Piece> g_pieces;    // by start
static std::vector<ModFile> g_files;   // by change (mods_pack.h)
static std::vector<DiscFile> g_disc;
static uint64_t g_first;               // the lowest start: everything below is the disc's
static std::vector<uint8_t> g_fst;
static uint64_t g_fst_off;
static uint64_t g_digest;

bool active() { return g_active; }
uint64_t digest() { return g_digest; }

using DiscRead = bool (*)(uint64_t, void*, uint32_t);

// Any thread: nothing here changes once start() is done. False only if the disc cannot be read.
static bool read_piece(uint64_t offset, uint8_t* p, uint32_t len, DiscRead disc) {
    auto it = std::upper_bound(g_pieces.begin(), g_pieces.end(), offset,
                               [](uint64_t o, const Piece& x) { return o < x.start; });
    memset(p, 0, len);  // past a file's end: the game rounds a read up to 32 bytes
    if (it == g_pieces.begin()) return true;
    const Piece& f = *--it;
    uint64_t in = offset - f.start;
    if (in >= f.size) return true;
    len = (uint32_t)std::min<uint64_t>(len, f.size - in);
    auto s = std::upper_bound(f.spans.begin(), f.spans.end(), in, [](uint64_t o, const Span& x) { return o < x.in; });
    for (--s; len; ++s) {
        const Part& part = s->part;
        const uint32_t skip = (uint32_t)(in - s->in), n = std::min(len, part.size - skip);
        if (part.from == Part::kBytes) {
            memcpy(p, part.bytes.data() + skip, n);
        } else if (part.from == Part::kDisc) {
            if (!disc((uint64_t)g_disc[part.of].offset + part.at + skip, p, n)) return false;
        } else if (!read_mod_file(g_files[part.of], (uint64_t)part.at + skip, p, n)) {
            memset(p, 0, n);
            static std::atomic<bool> said{false};
            if (!said.exchange(true))
                fprintf(stderr, "[mods] %s can no longer be read; the game gets zeros for it\n", f.path.c_str());
        }
        in += n;
        p += n;
        len -= n;
    }
    return true;
}

bool read(uint64_t offset, void* dst, uint32_t len, DiscRead disc) {
    uint8_t* p = (uint8_t*)dst;
    while (len) {
        uint32_t n = len;
        const auto upto = [&](uint64_t end) { n = (uint32_t)std::min<uint64_t>(n, end - offset); };
        const uint64_t fst_end = g_fst_off + g_fst.size();
        if (offset >= g_first) {
            auto next = std::upper_bound(g_pieces.begin(), g_pieces.end(), offset,
                                         [](uint64_t o, const Piece& x) { return o < x.start; });
            if (next != g_pieces.end()) upto(next->start);
            if (!read_piece(offset, p, n, disc)) return false;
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
constexpr uint32_t kSmall = 4u << 20;     // a file for a pack is read into memory up to this size
constexpr int kMaxLines = 20;            // of refusals, of lost files and of warnings, in the log for one mod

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

static bool open_file(const Found& found, bool in_pack, ModFile& out) {
    out.file = plat_open_read_utf8(to_utf8(found.file));
    std::error_code ec;
    if (!out.file || fs::file_size(found.file, ec) != found.size || ec) return false;
    out.size = (uint32_t)found.size;
    if (!in_pack || out.size > kSmall) return true;
    out.bytes.resize(out.size);
    const bool ok = plat_read_at(out.file, 0, out.bytes.data(), out.size);
    plat_close(out.file);
    out.file = nullptr;
    return ok;
}
static void drop(ModFile& f) {
    if (f.file) plat_close(f.file);
    f = {};
}

static bool hash_file(const ModFile& f, uint64_t& out) {
    std::vector<uint8_t> buf(std::min(f.size, 4u << 20));
    out = 0;
    for (uint32_t at = 0; at < f.size;) {
        const uint32_t n = (uint32_t)std::min<size_t>(f.size - at, buf.size());
        if (!read_mod_file(f, at, buf.data(), n)) return false;
        out = texpack::xxh64(buf.data(), n, out);
        at += n;
    }
    return true;
}

// The digest of a made file. That of one mod's file as a whole is the hash of its contents; of
// other files, each part counts with where it is from, and only a mod's file is read for it.
static bool hash_made(const Made& m, std::vector<uint64_t>& hashes, std::vector<bool>& hashed, size_t& bad, uint64_t& out) {
    for (const Part& p : m.parts) {
        if (p.from != Part::kMod || hashed[p.of]) continue;
        bad = p.of;
        if (!hash_file(g_files[p.of], hashes[p.of])) return false;
        hashed[p.of] = true;
    }
    const Part& first = m.parts.front();
    if (m.parts.size() == 1 && first.from == Part::kMod && !first.at && first.size == g_files[first.of].size) {
        out = hashes[first.of];
        return true;
    }
    out = 0;
    for (const Part& p : m.parts) {
        const std::string path = p.from == Part::kDisc ? lower(g_disc[p.of].path) : std::string();
        const uint64_t v[4] = {(uint64_t)p.from, p.at, p.size, p.from == Part::kMod ? hashes[p.of] : path.size()};
        out = texpack::xxh64(v, sizeof v, out);
        out = texpack::xxh64(path.data(), path.size(), out);
        out = texpack::xxh64(p.bytes.data(), p.bytes.size(), out);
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
    std::vector<DiscFile>& files = g_disc;
    if (fst_size <= (64u << 20)) fst.resize(fst_size);
    if (fst.empty() || !iso_read(fst_off, fst.data(), fst_size) || !read_file_table(fst, files)) {
        fprintf(stderr, "[mods] no mod is used: the disc's file table cannot be read\n");
        return;
    }
    const DiscPaths on_disc(files);
    uint64_t at = kDiscSize;
    for (const DiscFile& f : files) at = std::max(at, (uint64_t)f.offset + f.size);

    std::vector<Change> changes;
    std::map<const Mod*, int> lines, lost;
    for (size_t place = 0; place < g_running.size(); place++) {
        Mod& m = *find(g_running[place]);
        const char* const own = maker_folder();
        std::error_code ec;
        bool any = fs::exists(fs::symlink_status(m.dir / "textures", ec));
        for (const char* const folder : {"files", own}) {
            if (!folder) continue;
            const bool of_disc = folder != own;
            const std::string prefix = of_disc ? "" : std::string(folder) + "/";
            const fs::path dir = m.dir / folder;
            if (!fs::exists(fs::symlink_status(dir, ec))) continue;
            any = true;
            if (!is_own_place(dir) || !fs::is_directory(dir, ec)) {
                refuse(m, folder, "it is not a plain folder", lines[&m]);
                continue;
            }
            std::vector<Found> found;
            std::vector<Refused> refused;
            list_files(dir, found, refused);
            for (const Refused& r : refused) refuse(m, prefix + r.rel, r.why, lines[&m]);
            std::set<std::string> mine;
            for (const Found& f : found) {
                std::string inside;
                const long file = of_disc ? on_disc.find(f.rel, inside) : -1;
                const char* why = nullptr;
                ModFile opened;
                if (of_disc && (is_code(f.rel) || (file >= 0 && is_code(files[file].path)))) why = "it is the game's code, which a mod cannot replace";
                else if (of_disc && file < 0) why = "the disc has no file with this path";
                else if (!f.size) why = "it is empty";
                else if (f.size > kMaxFile) why = "it is larger than 1 GB";
                else if (!mine.insert(lower(f.rel)).second) why = "the mod has this path twice";
                else if (!open_file(f, !of_disc || !inside.empty(), opened)) why = "it cannot be read";
                if (why) {
                    drop(opened);
                    refuse(m, prefix + f.rel, why, lines[&m]);
                    continue;
                }
                changes.push_back({(int)place, of_disc ? (size_t)file : kNoFile, inside, (uint32_t)f.size, prefix + f.rel});
                g_files.push_back(std::move(opened));
            }
        }
        if (any) continue;
        const std::string names = own ? std::string("files, textures or ") + own : "files or textures";
        m.notes.push_back("It has no folder named " + names + ".");
        fprintf(stderr, "[mods] %s: it has no folder named %s, so it replaces nothing\n", m.folder.c_str(), names.c_str());
    }

    Work w{files, changes,
           [&](size_t file, uint32_t in, void* dst, uint32_t n) { return iso_read((uint64_t)files[file].offset + in, dst, n); },
           [&](size_t change, uint32_t in, void* dst, uint32_t n) { return read_mod_file(g_files[change], in, dst, n); },
           {}, {}, {}, {}, {}};
    if (!changes.empty()) maker()(w);
    const auto mod_of = [&](size_t change) -> Mod& { return *find(g_running[changes[change].mod]); };
    for (const Work::Note& n : w.refused) refuse(mod_of(n.change), changes[n.change].rel, n.text, lines[&mod_of(n.change)]);
    std::set<std::pair<size_t, size_t>> told;  // a change can be in many packs, and lose in each
    for (const Work::Lost& l : w.lost) {
        if (!told.insert({l.change, l.to}).second) continue;
        Mod &loser = mod_of(l.change), &winner = mod_of(l.to);
        if (const int n = ++lost[&loser]; n <= kMaxLines) {
            loser.notes.push_back(printable(l.place) + ": " + winner.about.name + " replaces it too, and wins.");
            fprintf(stderr, "[mods] %s: both %s and %s replace it; %s wins\n", printable(l.place).c_str(),
                    loser.folder.c_str(), winner.folder.c_str(), winner.folder.c_str());
        } else if (n == kMaxLines + 1) {
            loser.notes.push_back("Later mods replace more of its files.");
            fprintf(stderr, "[mods] %s: later mods replace more of its files; only the first %d are listed\n",
                    loser.folder.c_str(), kMaxLines);
        }
    }

    uint64_t digest = 0, bytes = 0;
    std::vector<uint64_t> hashes(changes.size());
    std::vector<bool> hashed(changes.size()), used(changes.size());
    std::sort(w.made.begin(), w.made.end(), [](const Made& a, const Made& b) { return a.file < b.file; });
    for (Made& made : w.made) {
        const DiscFile& d = files[made.file];
        const uint64_t size = made_size(w, made), start = (at + kAlign - 1) / kAlign * kAlign;
        size_t first = changes.size();
        for (const Part& p : made.parts)
            if (p.from == Part::kMod) first = std::min(first, p.of);
        for (const size_t c : made.also) first = std::min(first, c);
        if (first == changes.size()) continue;  // nothing of a mod in it
        uint64_t h = 0;
        const char* why = nullptr;
        if (!size || size > kMaxFile) why = "it cannot be put together";
        else if (start + size > kEnd) why = "the mods' files are too large together";
        else if (!hash_made(made, hashes, hashed, first, h)) why = "it cannot be read";
        if (why) {
            refuse(mod_of(first), changes[first].rel, why, lines[&mod_of(first)]);
            continue;
        }
        at = start + size;
        bytes += size;
        set_file_table_entry(fst, d.entry, (uint32_t)start, (uint32_t)size);
        Piece piece{start, (uint32_t)size, {}, d.path};
        uint32_t in = 0;
        for (const size_t c : made.also) used[c] = true;
        for (Part& p : made.parts) {
            if (p.from == Part::kMod) used[p.of] = true;
            const uint32_t n = p.size;
            piece.spans.push_back({in, std::move(p)});
            in += n;
        }
        g_pieces.push_back(std::move(piece));
        const std::string path = lower(d.path);
        digest = texpack::xxh64(path.data(), path.size(), digest);
        digest = texpack::xxh64(&size, sizeof size, digest);
        digest = texpack::xxh64(&h, sizeof h, digest);
    }
    for (size_t i = 0; i < changes.size(); i++) {
        if (used[i]) mod_of(i).used++;
        else drop(g_files[i]);
    }
    std::map<const Mod*, int> warnings;
    for (const Work::Note& n : w.warned) {
        Mod& m = mod_of(n.change);
        if (!used[n.change]) continue;
        if (const int k = ++warnings[&m]; k <= kMaxLines) {
            m.warnings.push_back(printable(changes[n.change].rel) + ": " + n.text + ".");
            fprintf(stderr, "[mods] %s: warning: %s: %s\n", m.folder.c_str(), printable(changes[n.change].rel).c_str(),
                    n.text.c_str());
        } else if (k == kMaxLines + 1) {
            m.warnings.push_back("There are more warnings like these.");
        }
    }
    std::map<const Mod*, int> notes;
    for (const Work::Note& n : w.noted) {
        Mod& m = mod_of(n.change);
        if (!used[n.change]) continue;
        const std::string note = printable(changes[n.change].rel) + ": " + n.text;
        if (const int k = ++notes[&m]; k <= kMaxLines) {
            m.notes.push_back(note + ".");
            fprintf(stderr, "[mods] %s: note: %s\n", m.folder.c_str(), note.c_str());
        } else if (k == kMaxLines + 1) {
            m.notes.push_back("There are more notes like these.");
            fprintf(stderr, "[mods] %s: more notes; only the first %d are listed\n", m.folder.c_str(), kMaxLines);
        }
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
