// A bug report's text and its link. See report.h.
#include "report.h"
#include "netplay.h"
#include "platform.h"
#include "settings.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace report {

// Plain pointers, zero before any static initializer runs, so a game's may set them.
static const char* g_repository;
static const char* g_build;
static const char* g_game_version;
static std::string (*g_where)();

struct Part { const char* title; std::string (*fn)(); };
static std::vector<Part>& parts() { static std::vector<Part> v; return v; }  // for static initializers

void add_part(const char* title, std::string (*fn)()) { parts().push_back({title, fn}); }
void set_repository(const char* url) { g_repository = url; }
void set_build(const char* text) { g_build = text; }
void set_game_version(const char* text) { g_game_version = text; }
void set_where(std::string (*fn)()) { g_where = fn; }

// GitHub refuses a longer link (about 8,000 characters).
static constexpr size_t kMaxUrl = 7500;
static constexpr size_t kMaxCrash = 1500;

// ---- scrubbing ----

static bool is_slash(char c) { return c == '/' || c == '\\'; }
static bool is_word(char c) { return isalnum((unsigned char)c) || (unsigned char)c >= 0x80; }

// `a` at s[at], either slash for either, and ASCII case aside.
static bool matches(const std::string& s, size_t at, const std::string& a) {
    if (a.empty() || at + a.size() > s.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        const char x = s[at + i], y = a[i];
        if (is_slash(x) && is_slash(y)) continue;
        if (tolower((unsigned char)x) != tolower((unsigned char)y)) return false;
    }
    return true;
}

// Whether an absolute path starts at s[at].
static bool path_starts(const std::string& s, size_t at, const std::vector<std::string>& folders) {
    const bool fresh = at == 0 || !is_word(s[at - 1]);
    for (const std::string& f : folders)
        if (matches(s, at, f)) return true;
    if (!fresh) return false;
    // C:\ or C:/
    if (at + 2 < s.size() && isalpha((unsigned char)s[at]) && s[at + 1] == ':' && is_slash(s[at + 2])) return true;
    // \\server\share
    if (at + 2 < s.size() && s[at] == '\\' && s[at + 1] == '\\' && is_word(s[at + 2])) return true;
    if (matches(s, at, "%USERPROFILE%")) return true;
    if (s[at] != '/' || (at > 0 && (s[at - 1] == '.' || s[at - 1] == '-' || is_slash(s[at - 1])))) return false;
    static const char* kRoots[] = {"/home/", "/Users/", "/root/", "/mnt/", "/media/", "/run/", "/tmp/",
                                   "/var/", "/opt/", "/usr/", "/data/", "/storage/", "/sdcard/",
                                   "/Volumes/", "/private/", "/Applications/"};
    for (const char* r : kRoots)
        if (s.compare(at, strlen(r), r) == 0) return true;
    return false;
}

// Where the path at s[at] ends. A path may hold spaces, so it runs to a character no
// Windows path holds, or to the line's end: cutting too much is the safe side.
static size_t path_end(const std::string& s, size_t at) {
    size_t i = at;
    if (at + 1 < s.size() && s[at + 1] == ':') i = at + 2;  // the drive's own colon
    while (i < s.size() && !strchr("\"<>|?*:\r\n", s[i])) i++;
    return i;
}

static std::string env(const char* name) {
    const char* v = getenv(name);
    return v ? v : "";
}

std::string scrub(const std::string& text) {
    std::vector<std::string> folders, names;
    for (const char* var : {"USERPROFILE", "HOME"}) {
        std::string f = env(var);
        while (!f.empty() && is_slash(f.back())) f.pop_back();
        if (f.size() < 4) continue;  // "", "/", "C:": nothing of the user's
        folders.push_back(f);
        const size_t cut = f.find_last_of("/\\");
        if (cut != std::string::npos) names.push_back(f.substr(cut + 1));
    }
    for (const char* var : {"USERNAME", "USER", "LOGNAME"}) names.push_back(env(var));

    std::string no_paths;
    for (size_t i = 0; i < text.size();) {
        if (path_starts(text, i, folders)) {
            // Past the user's folder first: its name may hold what ends a path.
            size_t from = i;
            for (const std::string& f : folders)
                if (matches(text, i, f)) from = std::max(from, i + f.size());
            i = path_end(text, from);
            no_paths += "<path>";
            continue;
        }
        no_paths += text[i++];
    }

    std::string out;
    for (size_t i = 0; i < no_paths.size();) {
        size_t len = 0;
        if (i == 0 || !is_word(no_paths[i - 1]))
            for (const std::string& n : names)
                if (n.size() >= 2 && n.size() > len && matches(no_paths, i, n) &&
                    (i + n.size() == no_paths.size() || !is_word(no_paths[i + n.size()])))
                    len = n.size();
        if (len) {
            out += "<user>";
            i += len;
        } else {
            out += no_paths[i++];
        }
    }
    return out;
}

// ---- the parts ----

static std::string clean(const std::string& s) {
    std::string out;
    for (char c : netplay::redact(scrub(s)))
        if (c != '\r') out += c;
    while (!out.empty() && isspace((unsigned char)out.back())) out.pop_back();
    return out;
}

// Never inside a UTF-8 sequence.
static void cut(std::string& s, size_t size) {
    if (s.size() <= size) return;
    while (size > 0 && ((unsigned char)s[size] & 0xC0) == 0x80) size--;
    s.resize(size);
}

// The settings that differ from their defaults, by key.
static std::vector<std::string> changed_settings() {
    std::vector<std::string> out;
    for (const settings::Setting* s : settings::all()) {
        if (s->is_default()) continue;
        std::string line = std::string(s->key()) + " = " + s->text();
        if (s->overridden()) line += "  (command line)";
        out.push_back(line);
    }
    for (const settings::Text* t : settings::texts())
        if (!t->get().empty())
            out.push_back(std::string(t->key()) + " = " + t->get() + (t->overridden() ? "  (command line)" : ""));
    std::sort(out.begin(), out.end());
    return out;
}

static std::string lines_of(const std::vector<std::string>& v) {
    std::string s;
    for (const std::string& l : v) s += (s.empty() ? "" : "\n") + l;
    return s;
}

static std::string indented(const std::string& s) {
    std::string out = "  ";
    for (char c : s) {
        out += c;
        if (c == '\n') out += "  ";
    }
    return out;
}

static std::string encode(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) && c < 0x80) out += (char)c;
        else if (c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
        else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 15];
        }
    }
    return out;
}

Report build(const char* renderer, const char* renderer_version) {
    const std::string commit = clean(g_build ? g_build : "");
    const std::string version = clean(g_game_version ? g_game_version : "");
    std::string system = plat_os_name() + "; " + plat_cpu_name();
    if (renderer && *renderer) system += std::string("; ") + renderer;
    if (renderer_version && *renderer_version) system += std::string("; OpenGL ") + renderer_version;
    system = clean(system);
    std::string where = clean(g_where ? g_where() : "");
    std::vector<std::string> changed = changed_settings();
    for (std::string& l : changed) l = clean(l);
    std::string crash = clean(plat_last_fatal());
    cut(crash, kMaxCrash);
    const std::string online = clean(netplay::last_session());
    std::vector<std::pair<const char*, std::string>> more;
    for (const Part& p : parts())
        if (std::string t = clean(p.fn()); !t.empty()) more.emplace_back(p.title, std::move(t));

    static const char* kNoChanges = "No settings differ from their defaults.";
    Report r;
    r.text = "Commit or release: " + (commit.empty() ? "unknown" : commit) + "\n";
    if (!version.empty()) r.text += "Game version: " + version + "\n";
    r.text += "System: " + system + "\n";
    r.text += "Where in the game: " + (where.empty() ? "unknown" : where) + "\n\n";
    r.text += "Settings that differ from the defaults:\n" + indented(changed.empty() ? "none" : lines_of(changed));
    if (!online.empty()) r.text += "\n\nLast online match:\n" + indented(online);
    for (const auto& [title, t] : more) r.text += std::string("\n\n") + title + ":\n" + indented(t);
    r.text += "\n\nLast crash message:\n" + indented(crash.empty() ? "none" : crash);

    if (!g_repository || !*g_repository) return r;
    std::string settings = changed.empty() ? kNoChanges : lines_of(changed);
    std::string logs = online.empty() ? "" : "Last online match:\n" + online;
    if (!crash.empty()) logs += (logs.empty() ? "" : "\n\n") + ("Last crash message:\n" + crash);
    for (const auto& [title, t] : more) logs += (logs.empty() ? "" : "\n\n") + (title + (":\n" + t));
    const auto url = [&] {
        std::string u = std::string(g_repository) + "/issues/new?template=bug_report.yml";
        const auto field = [&](const char* id, const std::string& value) {
            if (!value.empty()) u += std::string("&") + id + "=" + encode(value);
        };
        field("commit", commit);
        field("version", version);
        field("system", system);
        field("where", where);
        field("settings", settings);
        field("logs", logs);
        return u;
    };
    r.url = url();
    // Too long: the settings give way first, then the crash message and the rest.
    for (size_t dropped = 1; r.url.size() > kMaxUrl && !changed.empty(); dropped++) {
        changed.pop_back();
        settings = lines_of(changed) + (changed.empty() ? "" : "\n") + "(" + std::to_string(dropped) +
                   " more left out to fit; see settings.txt)";
        r.url = url();
        r.shortened = true;
    }
    for (std::string* f : {&logs, &where, &system}) {
        while (r.url.size() > kMaxUrl && !f->empty()) {
            cut(*f, f->size() / 2);
            r.url = url();
            r.shortened = true;
        }
    }
    return r;
}

}  // namespace report
