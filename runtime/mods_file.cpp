// The mod loader's checks on what is in a mod's folder. See mods_file.h.
#include "mods_file.h"
#include <algorithm>
#include <cstring>

namespace fs = std::filesystem;

namespace mods {

std::string to_utf8(const fs::path& p) {
    try {
        const auto s = p.u8string();
        return std::string(s.begin(), s.end());
    } catch (const std::exception&) {
        return {};
    }
}
fs::path from_utf8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

std::string lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return s;
}

std::string printable(const std::string& s, size_t max) {
    std::string o;
    for (const char c : s) {
        if (o.size() >= max) {
            while (!o.empty() && ((unsigned char)o.back() & 0xC0) == 0x80) o.pop_back();  // no half character
            if (!o.empty() && (unsigned char)o.back() >= 0xC0) o.pop_back();
            return o + "...";
        }
        o += (unsigned char)c < 0x20 || c == 0x7F ? '?' : c;
    }
    return o;
}

static bool is_utf8(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = (unsigned char)s[i];
        const int n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        if (!n || i + n > s.size()) return false;
        uint32_t v = n == 1 ? c : c & (0x7F >> n);
        for (int k = 1; k < n; k++) {
            if (((unsigned char)s[i + k] & 0xC0) != 0x80) return false;
            v = v << 6 | ((unsigned char)s[i + k] & 0x3F);
        }
        if ((n == 3 && v < 0x800) || (n == 4 && (v < 0x10000 || v > 0x10FFFF)) || (v >= 0xD800 && v < 0xE000)) return false;
        i += n;
    }
    return true;
}

static std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

// ---- mod.txt ----

bool parse_description(const std::string& file, Description& out, std::string& why) {
    out = {};
    if (file.size() > 64 * 1024) { why = "mod.txt is larger than 64 KB"; return false; }
    if (file.find('\0') != std::string::npos || !is_utf8(file)) { why = "mod.txt is not a UTF-8 text file"; return false; }
    struct Key { const char* key; std::string* to; size_t max; bool seen; };
    Key keys[] = {{"name", &out.name, 100, false},       {"version", &out.version, 40, false},
                  {"author", &out.author, 100, false},   {"description", &out.text, 2000, false},
                  {"game", &out.game, 6, false}};
    size_t at = file.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    for (int n = 1; at < file.size(); n++) {
        size_t end = file.find('\n', at);
        if (end == std::string::npos) end = file.size();
        const std::string line = trim(file.substr(at, end - at));
        at = end + 1;
        if (line.empty() || line[0] == '#') continue;
        const std::string where = "line " + std::to_string(n) + " of mod.txt";
        const size_t eq = line.find('=');
        if (eq == std::string::npos) { why = where + " is not \"key = value\""; return false; }
        const std::string key = lower(trim(line.substr(0, eq))), value = trim(line.substr(eq + 1));
        for (Key& k : keys) {
            if (key != k.key) continue;
            if (k.seen) { why = where + " gives " + key + " a second time"; return false; }
            if (value.size() > k.max) { why = where + ": " + key + " is longer than " + std::to_string(k.max) + " bytes"; return false; }
            k.seen = true;
            *k.to = printable(value, k.max);
        }
    }
    if (out.name.empty()) { why = "mod.txt has no name"; return false; }
    return true;
}

// ---- the list ----

std::vector<std::string> split_list(const std::string& s) {
    std::vector<std::string> v;
    for (size_t a = 0; a <= s.size();) {
        size_t b = s.find('|', a);
        if (b == std::string::npos) b = s.size();
        const std::string name = trim(s.substr(a, b - a));
        if (!name.empty() && index_of(v, name) < 0) v.push_back(name);
        a = b + 1;
    }
    return v;
}

std::string join_list(const std::vector<std::string>& v) {
    std::string s;
    for (const std::string& n : v) s += (s.empty() ? "" : " | ") + n;
    return s;
}

bool good_folder_name(const std::string& name) {
    if (name.empty() || name.size() > 200 || !is_utf8(name) || trim(name) != name) return false;
    for (const char c : name)
        if ((unsigned char)c < 0x20 || c == 0x7F || c == '|' || c == '"' || c == '/' || c == '\\') return false;
    return true;
}

int index_of(const std::vector<std::string>& v, const std::string& name) {
    const std::string want = lower(name);
    for (size_t i = 0; i < v.size(); i++)
        if (lower(v[i]) == want) return (int)i;
    return -1;
}

// ---- the disc's file table ----
// 12 bytes for each entry: a flag byte (0 a file, 1 a folder) and the name's place in the names
// after the last entry; then a file's offset and size, or a folder's parent and the entry after
// its last one. Entry 0 is the root, whose last word is the number of entries.

static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

bool read_file_table(const std::vector<uint8_t>& fst, std::vector<DiscFile>& out) {
    out.clear();
    if (fst.size() < 12) return false;
    const uint32_t n = be32(fst.data() + 8);
    if (!n || n > fst.size() / 12) return false;
    const char* names = (const char*)fst.data() + (size_t)n * 12;
    const size_t names_size = fst.size() - (size_t)n * 12;
    struct Folder { uint32_t end; std::string path; };
    std::vector<Folder> in{{n, ""}};
    for (uint32_t i = 1; i < n; i++) {
        while (in.back().end <= i) in.pop_back();  // the root ends at n, so one always stays
        const uint8_t* e = fst.data() + (size_t)i * 12;
        const uint32_t at = be32(e) & 0xFFFFFF;
        if (at >= names_size) return false;
        const void* nul = memchr(names + at, 0, names_size - at);
        if (!nul) return false;
        const std::string path = in.back().path + std::string(names + at, (const char*)nul);
        if (e[0]) {
            const uint32_t end = be32(e + 8);
            if (end <= i || end > in.back().end) return false;
            in.push_back({end, path + "/"});
        } else {
            out.push_back({path, i, be32(e + 4), be32(e + 8)});
        }
    }
    return true;
}

void set_file_table_entry(std::vector<uint8_t>& fst, uint32_t entry, uint32_t offset, uint32_t size) {
    put32(fst.data() + (size_t)entry * 12 + 4, offset);
    put32(fst.data() + (size_t)entry * 12 + 8, size);
}

// ---- a mod's files ----

bool safe_relative(const std::string& rel) {
    if (rel.empty()) return false;
    for (size_t a = 0; a <= rel.size();) {
        size_t b = rel.find('/', a);
        if (b == std::string::npos) b = rel.size();
        const std::string part = rel.substr(a, b - a);
        if (part.empty() || part == "." || part == "..") return false;
        for (const char c : part)
            if ((unsigned char)c < 0x20 || c == '\\' || c == ':') return false;
        a = b + 1;
    }
    return true;
}

bool is_code(const std::string& path) {
    const std::string p = lower(path);
    const auto ends = [&](const char* e) { return p.size() >= 4 && p.compare(p.size() - 4, 4, e) == 0; };
    return ends(".rel") || ends(".dol");
}

// A link's canonical path is that of what it points to, whatever kind of link it is: a symbolic
// link, or a junction, which is_symlink does not report.
bool is_own_place(const fs::path& p) {
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(p, ec);
    if (ec || fs::is_symlink(st)) return false;
    const fs::path real = fs::canonical(p, ec);
    if (ec) return false;
    const fs::path parent = fs::canonical(p.parent_path(), ec);
    return !ec && real == parent / real.filename() &&
           lower(to_utf8(real.filename())) == lower(to_utf8(p.filename()));
}

static void walk(const fs::path& dir, const std::string& prefix, size_t& entries, std::vector<Found>& out,
                 std::vector<Refused>& refused) {
    std::error_code ec;
    std::vector<fs::path> here;
    fs::directory_iterator it(dir, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        if (++entries > kMaxEntries) return;
        here.push_back(it->path());
    }
    if (ec) refused.push_back({prefix.empty() ? "." : prefix, "the folder cannot be read (" + ec.message() + ")"});
    std::sort(here.begin(), here.end());
    for (const fs::path& p : here) {
        const std::string name = to_utf8(p.filename()), rel = prefix + name;
        if (name.empty() || rel.size() > 512 || !safe_relative(rel)) {
            refused.push_back({printable(rel), "its name is not one a disc can have"});
            continue;
        }
        if (!is_own_place(p)) {
            refused.push_back({rel, "it is a link"});
            continue;
        }
        const fs::file_status st = fs::status(p, ec);
        if (!ec && fs::is_directory(st)) {
            walk(p, rel + "/", entries, out, refused);
            if (entries > kMaxEntries) return;
        } else if (!ec && fs::is_regular_file(st)) {
            const uint64_t size = fs::file_size(p, ec);
            if (ec) refused.push_back({rel, "it cannot be read"});
            else out.push_back({rel, p, size});
        } else {
            refused.push_back({rel, "it is not a plain file"});
        }
    }
}

void list_files(const fs::path& dir, std::vector<Found>& out, std::vector<Refused>& refused) {
    size_t entries = 0;
    walk(dir, "", entries, out, refused);
    if (entries > kMaxEntries) {
        out.clear();
        refused.push_back({".", "the mod has more than " + std::to_string(kMaxEntries) + " files"});
    }
}

}  // namespace mods
