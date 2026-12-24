// Texture packs and the texture dump: the folders, the menu and the threads. See texture_pack.h.
#include "texture_pack.h"
#include "../menu.h"
#include "../mods_file.h"
#include "../platform.h"
#include "../report.h"
#include "../runtime.h"
#include "../settings.h"
#include "render.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;

namespace texpack {

// ---------------------------------------------------------------------------
// The packs, and what the menu offers
// ---------------------------------------------------------------------------

static std::string utf8(const fs::path& p) {
    try {
        const auto s = p.u8string();
        return std::string(s.begin(), s.end());
    } catch (const std::exception&) {  // a name that is not Unicode
        return "?";
    }
}
static fs::path from_utf8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
static std::string lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return s;
}

struct Packs {
    std::vector<std::string> names{"Original"};  // names[0] is no pack
    std::vector<fs::path> dirs{fs::path()};
    std::vector<const char*> labels;
};
// Looked for once, before main: the menu's choices are fixed from then on.
static const Packs& packs() {
    static const Packs* const all = [] {
        auto* p = new Packs;
        std::error_code ec;
        std::vector<fs::path> roots;
        const std::string exe = plat_exe_dir();
        if (!exe.empty()) roots.push_back(from_utf8(exe) / "textures");
        const fs::path here = fs::current_path(ec) / "textures";
        if (!ec && (roots.empty() || !fs::equivalent(roots[0], here, ec))) roots.push_back(here);
        // settings.txt keeps a choice in lowercase with underscores for spaces, so two
        // folders that read the same there cannot both be offered.
        auto plain = [](std::string s) {
            s = lower(s);
            std::replace(s.begin(), s.end(), ' ', '_');
            return s;
        };
        std::unordered_set<std::string> taken{"original"};
        for (const fs::path& root : roots) {
            std::vector<std::pair<std::string, fs::path>> found;
            for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code e2;
                if (!it->is_directory(e2)) continue;
                const std::string name = utf8(it->path().filename());
                if (name.empty() || name[0] == '.' || name == "?") continue;
                found.emplace_back(name, it->path());
            }
            std::sort(found.begin(), found.end(), [](auto& a, auto& b) { return lower(a.first) < lower(b.first); });
            for (auto& [name, dir] : found) {
                if (!taken.insert(plain(name)).second) {
                    fprintf(stderr, "[textures] the folder %s is left out: another choice has its name\n", utf8(dir).c_str());
                    continue;
                }
                p->names.push_back(name);
                p->dirs.push_back(dir);
            }
        }
        for (const std::string& n : p->names) p->labels.push_back(n.c_str());
        return p;
    }();
    return *all;
}

static std::atomic<bool> g_with_mods{false};  // set_mods gave folders

static auto& s_pack =
    settings::choice("graphics.texture_pack", "Graphics/Textures", "Texture pack", packs().labels)
        .help("Draws the pictures of a texture pack in place of the game's. Packs in Dolphin's format work. "
              "Original is the game's own textures.");
static auto& s_memory =
    settings::slider("graphics.texture_memory", "Graphics/Textures", "Texture pack memory", 1024, 256, 8192)
        .format("%d MB")
        .help("How much graphics memory the textures of the pack and of mods may use. Past it, the ones "
              "not seen for longest go, and the game's own are drawn if there is still no room.")
        .enabled_if([] { return s_pack.value() != 0 || g_with_mods; },
                    "Pick a texture pack first, or turn on a mod that has textures.");
static auto& s_dump =
    settings::toggle("dev.dump_textures", "Developer/Textures", "Dump textures")
        .flags(settings::Developer)
        .help("Writes each texture the game draws to saves/texture-dump as a PNG with the name a texture pack "
              "needs. They are the game's artwork: do not share them.");
static const bool s_notes = [] {
    menu::note("Graphics/Textures",
               "To add a pack, make a folder named textures beside the game, put the pack's folder in it, and "
               "start the game again.");
    return true;
}();

// ---------------------------------------------------------------------------
// The threads
// ---------------------------------------------------------------------------

struct File {
    fs::path path;
    std::string name;  // for messages (file_name)
    std::vector<std::pair<int, fs::path>> mips;  // level, file; in order
    bool dds = false, arb = false;
    int rank = 0;      // the higher wins: 0 the pack, then the mods in their order
};
struct Index {
    std::vector<File> files;
    std::unordered_map<std::string, int> by_key;  // for each key, the file with the highest rank
    int top = 0;                                  // the highest rank there is
    int misnamed = 0, twice = 0;                  // files left out: no texture's name, and one too many for a texture
};
struct Folder {
    fs::path dir;
    std::string mod;  // the mod's folder, or empty: a pack
};
struct Job {
    uint32_t gen = 0;
    int id = -1;                         // the file to load, or -1: read the folder
    std::vector<Folder> folders;         // to read, by rank
    std::shared_ptr<const Index> index;
    std::shared_ptr<gx::TexData> tex;    // to dump, instead
};
// What went wrong with files, for the report: how often each thing did.
using Counts = std::map<std::string, int>;
struct Notes {
    Counts reasons;  // files that are not drawn, or not with all of their levels
    Counts dropped;  // files whose smaller levels are not used, by what those are
};
// Never destroyed: the threads are still running when the process ends.
struct Shared {
    std::mutex m;
    std::condition_variable work, room;
    std::deque<Job> jobs, dumps;
    std::deque<Loaded> done;
    size_t held = 0;                     // decoded and not yet released
    std::shared_ptr<const Index> index;  // of the pack in use
    bool index_new = false;
    int threads = 0;
    std::vector<ModFolder> mods;         // set_mods
    std::vector<ModTextures> found;      // what each has, once it is read
    Notes notes;                         // of the files in use
    Stats stats;                         // the renderer's
};
static Shared& sh() { static auto* s = new Shared; return *s; }
static std::atomic<uint32_t> g_gen{0};  // counts the choices: work for an earlier one is dropped
constexpr size_t kMaxHeld = 256u << 20;   // decoded pictures waiting for the renderer
constexpr uint64_t kMaxFile = 512u << 20;

bool logging() {
    static const bool on = getenv("GCN_TEXPACK_LOG") != nullptr;
    return on;
}

static double ms_since(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

// The pictures of a mod's folder. Nothing outside it is read: a link is refused.
static std::vector<fs::path> mod_pictures(const Folder& from, ModTextures& has) {
    std::vector<fs::path> paths;
    std::vector<mods::Found> found;
    std::vector<mods::Refused> refused;
    mods::list_files(from.dir, found, refused);
    for (const mods::Found& f : found) {
        const std::string ext = lower(utf8(f.file.extension()));
        if (ext == ".png" || ext == ".dds") paths.push_back(f.file);
    }
    constexpr size_t kMaxLines = 20;
    for (size_t i = 0; i < refused.size(); i++) {
        const std::string rel = mods::printable(refused[i].rel);
        if (!has.refused++) has.why = rel + ": " + refused[i].why;
        if (i < kMaxLines)
            fprintf(stderr, "[textures] %s: not used: %s: %s\n", from.mod.c_str(), rel.c_str(), refused[i].why.c_str());
        else if (i == kMaxLines)
            fprintf(stderr, "[textures] %s: more files are not used; only the first %zu are listed\n", from.mod.c_str(), kMaxLines);
    }
    return paths;
}

static std::vector<fs::path> pack_pictures(const fs::path& root) {
    std::vector<fs::path> paths;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::string ext = lower(utf8(it->path().extension()));
        if (ext == ".png" || ext == ".dds") paths.push_back(it->path());
    }
    if (ec) fprintf(stderr, "[textures] cannot read %s: %s\n", utf8(root).c_str(), ec.message().c_str());
    return paths;
}

static Index read_folder(const Folder& from, ModTextures& has) {
    const auto t0 = std::chrono::steady_clock::now();
    const fs::path& root = from.dir;
    Index index, *ix = &index;
    std::vector<fs::path> paths = from.mod.empty() ? pack_pictures(root) : mod_pictures(from, has);
    std::sort(paths.begin(), paths.end());
    struct Mip { std::string key; int level; bool dds; const fs::path* path; };
    std::vector<Mip> mips;
    int &misnamed = index.misnamed, &twice = index.twice;
    std::string example;
    for (const fs::path& p : paths) {
        std::string key;
        int mip = 0;
        bool arb = false;
        const bool dds = lower(utf8(p.extension())) == ".dds";
        if (!parse_stem(lower(utf8(p.stem())), key, mip, arb)) {
            if (!misnamed++) example = utf8(p.filename());
            continue;
        }
        if (mip) {
            mips.push_back({key, mip, dds, &p});
            continue;
        }
        File f;
        f.path = p;
        f.name = utf8(p.lexically_relative(root));
        if (!from.mod.empty()) {
            std::replace(f.name.begin(), f.name.end(), '\\', '/');
            f.name = from.mod + "/textures/" + f.name;
        }
        f.dds = dds;
        f.arb = arb;
        const auto [at, fresh] = ix->by_key.emplace(key, (int)ix->files.size());
        if (fresh) {
            ix->files.push_back(std::move(f));
            continue;
        }
        twice++;  // the DDS of the two, which needs no decoding; else the first by name
        if (dds && !ix->files[at->second].dds) ix->files[at->second] = std::move(f);
    }
    for (const Mip& m : mips) {
        const auto at = ix->by_key.find(m.key);
        if (at != ix->by_key.end() && ix->files[at->second].dds == m.dds)
            ix->files[at->second].mips.emplace_back(m.level, *m.path);
    }
    for (File& f : ix->files) std::sort(f.mips.begin(), f.mips.end());
    fprintf(stderr, "[textures] %s %s: %zu textures, read in %.0f ms\n", from.mod.empty() ? "pack" : "mod",
            from.mod.empty() ? utf8(root.filename()).c_str() : from.mod.c_str(), ix->files.size(), ms_since(t0));
    if (misnamed)
        fprintf(stderr, "[textures] %d files are left out: their names are not a texture's (%s)\n", misnamed, example.c_str());
    if (twice) fprintf(stderr, "[textures] %d files are left out: another file is for the same texture\n", twice);
    if (misnamed && !has.refused) has.why = mods::printable(example) + ": its name is not a texture's";
    has.refused += misnamed;
    has.files = (int)ix->files.size();
    return index;
}

// All the folders as one index, in which a later folder's file takes the place of an earlier
// one's. `has` gets what each mod has.
static std::shared_ptr<const Index> read_folders(const std::vector<Folder>& folders, std::vector<ModTextures>& has) {
    auto all = std::make_shared<Index>();
    std::vector<size_t> mod_of;  // by rank: the mod's place in `has`
    size_t mod = 0;
    for (const Folder& from : folders) {
        const int rank = (int)mod_of.size();
        ModTextures h;
        Index one = read_folder(from, h);
        all->misnamed += one.misnamed;
        all->twice += one.twice;
        for (auto& [key, id] : one.by_key) {
            const auto [at, fresh] = all->by_key.emplace(key, (int)all->files.size());
            if (!fresh) {
                const size_t loser = mod_of[(size_t)all->files[(size_t)at->second].rank];
                if (loser != SIZE_MAX) has[loser].lost++;
                at->second = (int)all->files.size();
            }
            File& f = one.files[(size_t)id];
            f.rank = rank;
            all->files.push_back(std::move(f));
        }
        mod_of.push_back(from.mod.empty() ? SIZE_MAX : mod++);
        all->top = rank;
        if (from.mod.empty()) continue;
        h.read = true;
        has.push_back(std::move(h));
    }
    mod = 0;
    for (const Folder& from : folders)
        if (!from.mod.empty() && has[mod++].lost)
            fprintf(stderr, "[textures] mod %s: a later mod has %d of its textures too, and wins\n", from.mod.c_str(),
                    has[mod - 1].lost);
    return all;
}

static bool read_picture(const fs::path& p, Image& out, std::string& why) {
    std::error_code ec;
    const uint64_t size = fs::file_size(p, ec);
    if (ec) { why = "it cannot be opened (" + ec.message() + ")"; return false; }
    if (size > kMaxFile) { why = "the file is over 512 MB"; return false; }
    std::vector<uint8_t> file((size_t)size);
    std::ifstream f(p, std::ios::binary);
    if (!f || (size && !f.read((char*)file.data(), (std::streamsize)size))) { why = "it cannot be read"; return false; }
    return decode(file.data(), file.size(), out, why);
}

static void check_levels(const File& f, Image& im, Notes& notes) {
    if (const char* what = drop_bad_levels(im, f.arb)) {
        fprintf(stderr, "[textures] %s: its level %zu is %s. The levels before it are used.\n", f.name.c_str(), im.levels.size(), what);
        notes.dropped[what]++;
    }
    probe_levels(im);
}

static bool load_file(const File& f, Image& out, Notes& notes) {
    std::string why;
    try {
        if (!read_picture(f.path, out, why)) {
            fprintf(stderr, "[textures] %s: %s. The game's own texture is drawn.\n", f.name.c_str(), why.c_str());
            notes.reasons[why]++;
            return false;
        }
        if (out.levels.size() > 1) {
            check_levels(f, out, notes);
            return true;
        }
        // Its smaller levels, each a file of its own, as far as they go without a gap.
        for (const auto& [level, path] : f.mips) {
            const Level& top = out.levels[0];
            if (level != (int)out.levels.size() || !(std::max(top.w, top.h) >> level)) break;
            const uint32_t w = std::max(top.w >> level, 1u), h = std::max(top.h >> level, 1u);
            Image mip;
            if (read_picture(path, mip, why) && (mip.format != out.format || mip.levels[0].w != w || mip.levels[0].h != h)) {
                char s[96];
                snprintf(s, sizeof s, "level %d must be %ux%u %s", level, w, h, format_name(out.format));
                why = s;
            }
            if (!why.empty()) {
                fprintf(stderr, "[textures] %s: %s. The levels before it are used.\n", utf8(path.filename()).c_str(), why.c_str());
                notes.reasons["a smaller level's file: " + why]++;
                break;
            }
            const size_t size = mip.levels[0].size;
            out.levels.push_back({w, h, out.data.size(), size});
            out.data.insert(out.data.end(), mip.data.begin(), mip.data.begin() + size);
        }
        check_levels(f, out, notes);
        return true;
    } catch (const std::exception& e) {
        fprintf(stderr, "[textures] %s: %s. The game's own texture is drawn.\n", f.name.c_str(), e.what());
        notes.reasons["an error while it was read"]++;  // the message can have a path in it
        out = Image();
        return false;
    }
}

static void write_dump(const gx::TexData& t) {
    static const std::string dir = [] {
        const std::string d = std::string(g_save_dir ? g_save_dir : "saves") + "/texture-dump/" + GCN_DISC_ID;
        plat_make_dirs(d);
        fprintf(stderr, "[textures] dumping to %s\n", d.c_str());
        return d;
    }();
    const std::string stem = dir + "/" + stem_of(t.name);
    uint32_t w = t.width, h = t.height;
    for (size_t l = 0; l < t.levels.size(); l++) {
        const std::string path = stem + (l ? "_mip" + std::to_string(l) : "") + ".png";
        // Named once it is whole: the game can close in the middle of one, and a file that is
        // there is left alone from then on.
        const std::string part = path + ".part";
        if (!plat_readable(path.c_str()) &&
            !(encode_png(part.c_str(), t.levels[l].data(), w, h) && plat_replace_file(part.c_str(), path.c_str()))) {
            static std::atomic<bool> said{false};
            if (!said.exchange(true)) fprintf(stderr, "[textures] cannot write %s\n", path.c_str());
            return;
        }
        w = std::max(w / 2, 1u);
        h = std::max(h / 2, 1u);
    }
}

static void worker() {
    Shared& s = sh();
    std::unique_lock<std::mutex> lock(s.m);
    for (;;) {
        s.work.wait(lock, [&] { return !s.jobs.empty() || !s.dumps.empty(); });
        std::deque<Job>& q = s.jobs.empty() ? s.dumps : s.jobs;
        Job j = std::move(q.front());
        q.pop_front();
        if (j.tex) {
            lock.unlock();
            write_dump(*j.tex);
            j.tex.reset();
            lock.lock();
            continue;
        }
        if (j.id < 0) {
            lock.unlock();
            std::vector<ModTextures> has;
            auto ix = read_folders(j.folders, has);
            lock.lock();
            if (j.gen != g_gen) continue;
            s.index = ix;
            s.found = std::move(has);
            s.index_new = true;
            continue;
        }
        // Not further ahead of the renderer than kMaxHeld.
        s.room.wait(lock, [&] { return s.held < kMaxHeld || j.gen != g_gen; });
        if (j.gen != g_gen) continue;
        lock.unlock();
        const auto t0 = std::chrono::steady_clock::now();
        Loaded r;
        r.id = j.id;
        Notes notes;
        r.ok = load_file(j.index->files[(size_t)j.id], r.image, notes);
        r.ms = ms_since(t0);
        lock.lock();
        if (j.gen != g_gen) continue;
        for (const auto& [why, n] : notes.reasons) s.notes.reasons[why] += n;
        for (const auto& [what, n] : notes.dropped) s.notes.dropped[what] += n;
        s.held += r.image.data.size();
        s.done.push_back(std::move(r));
    }
}

// With s.m held.
static void queue(Shared& s, std::deque<Job>& q, Job&& j) {
    q.push_back(std::move(j));
    if (!s.threads) {
        // A few, so that a pack loads quickly and the game keeps its cores.
        s.threads = std::clamp((int)std::thread::hardware_concurrency() / 4, 1, 3);
        for (int i = 0; i < s.threads; i++) std::thread(worker).detach();
    }
    s.work.notify_one();
}

// ---------------------------------------------------------------------------
// The renderer's side
// ---------------------------------------------------------------------------

static std::shared_ptr<const Index> g_index;  // the render thread's: what its ids mean

void set_mods(std::vector<ModFolder> v) {
    Shared& s = sh();
    std::lock_guard<std::mutex> lock(s.m);
    g_with_mods = !v.empty();
    s.mods = std::move(v);
}

ModTextures mod_textures(size_t i) {
    Shared& s = sh();
    std::lock_guard<std::mutex> lock(s.m);
    return i < s.found.size() ? s.found[i] : ModTextures();
}

bool poll() {
    static int picked = 0;
    static bool reading = false, first = true;
    const int want = s_pack.get();
    const bool begin = first && g_with_mods;  // the mods' textures are read with no pack too
    first = false;
    if (want == picked && !reading && !begin) return false;
    Shared& s = sh();
    std::lock_guard<std::mutex> lock(s.m);
    if (want != picked || begin) {
        picked = want;
        const uint32_t gen = ++g_gen;
        s.jobs.clear();
        for (const Loaded& r : s.done) s.held -= r.image.data.size();
        s.done.clear();
        s.index.reset();
        s.index_new = false;
        s.notes = Notes();
        s.stats = Stats();
        s.room.notify_all();
        reading = want > 0 || !s.mods.empty();
        if (reading) {
            Job j;
            j.gen = gen;
            if (want > 0) j.folders.push_back({packs().dirs[(size_t)want], ""});
            for (const ModFolder& m : s.mods) j.folders.push_back({m.dir, m.mod});
            queue(s, s.jobs, std::move(j));
        }
        g_index.reset();
        return true;
    }
    if (!s.index_new) return false;
    s.index_new = reading = false;
    g_index = s.index;
    return true;
}

bool active() { return g_index != nullptr; }

int find(const Name& n) {
    if (!g_index || !n.valid) return -1;
    // The highest rank wins, also with a "$" against an exact name below it. In one folder an
    // exact name wins, then a "$" for the palette, then one for the texels.
    int id = -1, rank = -1;
    const auto look = [&](bool any_texels, bool any_palette) {
        if (rank == g_index->top) return;
        const auto it = g_index->by_key.find(key_of(n, any_texels, any_palette));
        if (it == g_index->by_key.end()) return;
        const int r = g_index->files[(size_t)it->second].rank;
        if (r > rank) id = it->second, rank = r;
    };
    look(false, false);
    if (n.has_palette) look(false, true);
    if (n.has_palette) look(true, false);
    return id;
}

std::string file_name(int id) { return g_index && id >= 0 ? g_index->files[(size_t)id].name : std::string(); }
bool arbitrary_mips(int id) { return g_index && id >= 0 && g_index->files[(size_t)id].arb; }

void request(int id) {
    Shared& s = sh();
    std::lock_guard<std::mutex> lock(s.m);
    Job j;
    j.gen = g_gen;
    j.id = id;
    j.index = g_index;
    queue(s, s.jobs, std::move(j));
}

bool take(Loaded& out) {
    Shared& s = sh();
    std::lock_guard<std::mutex> lock(s.m);
    if (s.done.empty()) return false;
    out = std::move(s.done.front());
    s.done.pop_front();
    return true;
}

void release(const Image& image) {
    Shared& s = sh();
    std::lock_guard<std::mutex> lock(s.m);
    s.held -= image.data.size();
    s.room.notify_all();
}

size_t memory_limit() { return (size_t)s_memory.get() << 20; }

void set_stats(const Stats& st) {
    Shared& s = sh();
    std::lock_guard<std::mutex> lock(s.m);
    s.stats = st;
}
static Stats stats() {
    Shared& s = sh();
    std::lock_guard<std::mutex> lock(s.m);
    return s.stats;
}
void count_reason(const std::string& why) {
    Shared& s = sh();
    std::lock_guard<std::mutex> lock(s.m);
    s.notes.reasons[why]++;
}
// `why` with "W x H" for each size in it, so that the report counts one reason and not one for each size.
static std::string any_size(const std::string& why) {
    std::string out;
    const auto digits = [&](size_t at) {
        size_t n = 0;
        while (at + n < why.size() && why[at + n] >= '0' && why[at + n] <= '9') n++;
        return n;
    };
    for (size_t i = 0; i < why.size();) {
        const size_t w = digits(i), h = w && i + w < why.size() && why[i + w] == 'x' ? digits(i + w + 1) : 0;
        if (h) out += "W x H", i += w + 1 + h;
        else out.append(why, i, std::max<size_t>(w, 1)), i += std::max<size_t>(w, 1);
    }
    return out;
}
static const bool s_perf = [] {
    menu::perf_lines([](std::vector<std::string>& out) {
        const bool pack = s_pack.value() != 0;
        if (!pack && !g_with_mods) return;
        const Stats st = stats();
        char s[96];
        snprintf(s, sizeof s, "%s: %d loaded, %d waiting, %zu of %d MB",
                 !g_with_mods ? "texture pack" : pack ? "texture pack and mods" : "textures of mods", st.shown, st.loading,
                 st.bytes >> 20, (int)s_memory.value());
        out.push_back(s);
        if (const int n = st.failed) {
            snprintf(s, sizeof s, "%d of its files cannot be drawn: the log says why", n);
            out.push_back(s);
        }
    });
    return true;
}();

// The report's part (Help > Report a problem): numbers and reasons, never a file's name or a
// folder. Empty with Original and no mod that has textures. Main thread.
static std::string report_text() {
    const int picked = s_pack.value();
    if (!picked && !g_with_mods) return "";
    Shared& s = sh();
    std::lock_guard<std::mutex> lock(s.m);
    char line[256];
    std::string out;
    const auto add = [&] { out += (out.empty() ? "" : "\n") + std::string(line); };
    if (!s.index) {
        snprintf(line, sizeof line, "The folder is not read yet.");
        add();
        return out;
    }
    const Stats& st = s.stats;
    snprintf(line, sizeof line, "Files: %zu for textures%s. Left out: %d without a texture's name, %d duplicates", s.index->files.size(),
             !g_with_mods ? "" : picked ? " (pack and mods)" : " (mods)", s.index->misnamed, s.index->twice);
    add();
    snprintf(line, sizeof line, "Of the textures drawn: %d loaded, %d waiting, %d failed, %d without room", st.shown, st.loading,
             st.failed, st.no_room);
    add();
    static const char* const kinds[] = {"PNG", "DDS RGBA8", "DDS BC1", "DDS BC2", "DDS BC3", "DDS BC7"};
    std::string by;
    for (int k = 0; k < 6; k++)
        if (st.kinds[k]) by += (by.empty() ? "" : ", ") + std::to_string(st.kinds[k]) + " " + kinds[k];
    if (!by.empty()) out += "\nLoaded: " + by;
    snprintf(line, sizeof line, "Memory: %zu of %d MB. Storage: %s. Sent again whole: %d", st.bytes >> 20, (int)s_memory.value(),
             st.storage ? "glTexStorage2D" : "glTexImage2D", st.resent);
    add();
    int dropped = 0;
    std::string what;
    for (const auto& [w, n] : s.notes.dropped) {
        dropped += n;
        what += (what.empty() ? "" : ", ") + std::to_string(n) + " " + w;
    }
    if (dropped) out += "\nSmaller levels not used in " + std::to_string(dropped) + " files: " + what;
    // The most frequent first.
    std::vector<std::pair<int, std::string>> why;
    Counts reasons;
    for (const auto& [w, n] : s.notes.reasons) reasons[any_size(w)] += n;
    for (const auto& [w, n] : reasons) why.emplace_back(-n, w);
    std::sort(why.begin(), why.end());
    constexpr size_t kMost = 5;
    for (size_t i = 0; i < why.size() && i < kMost; i++)
        out += "\n- " + std::to_string(-why[i].first) + "x " + mods::printable(why[i].second);
    if (why.size() > kMost) out += "\n- other reasons: " + std::to_string(why.size() - kMost);
    return out;
}
static const bool s_report = [] { report::add_part("Texture pack", report_text); return true; }();

// ---------------------------------------------------------------------------
// The dump
// ---------------------------------------------------------------------------

bool dumping() { return s_dump; }

void dump(const std::shared_ptr<gx::TexData>& tex) {
    if (!tex->name.valid) return;
    Shared& s = sh();
    std::lock_guard<std::mutex> lock(s.m);
    // Each name once in a run, so that no two threads write one file.
    static std::unordered_set<std::string> queued;
    if (!queued.insert(stem_of(tex->name)).second) return;
    Job j;
    j.tex = tex;
    queue(s, s.dumps, std::move(j));
}

}  // namespace texpack
