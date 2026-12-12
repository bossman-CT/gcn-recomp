// The check for a newer release. See update.h.
//
// The request: WinHTTP on Windows; elsewhere the system's curl, started without a shell.
// Either way one GET, a few seconds at most, on a detached thread of its own.
#include "update.h"
#include "settings.h"
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#elif !defined(__ANDROID__)
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace update {

static void (*g_config_fn)(Config&);
static Config g_config;
static bool g_configured;  // the game gave an address and a version
static std::mutex g_mutex;  // guards g_status
static Status g_status;
static std::atomic<bool> g_busy{false};
static std::atomic<bool> g_notice{false};  // a newer release was found and its note not yet taken
static std::atomic<bool> g_noticed{false};  // the note was taken: once per run

static bool configured() { return g_configured; }
static auto& s_check = settings::toggle("menu.check_updates", "Game/Menu", "Check for a newer release at startup", true)
                           .help("One request to the game's GitHub releases at startup, with nothing from your PC. "
                                 "When a newer release exists, a note says so, and Help > Update can install it. "
                                 "Nothing installs without your OK.")
                           .visible_if(configured);

void set_config(void (*fn)(Config& c)) { g_config_fn = fn; }
const Config& config() { return g_config; }

Status status() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_status;
}

bool take_notice() {
    if (!g_notice.exchange(false)) return false;
    g_noticed = true;
    return true;
}

bool parse_version(const std::string& name, int out[3]) {
    const char* p = name.c_str();
    if (*p != 'v') return false;
    p++;
    for (int i = 0; i < 3; i++) {
        if (!isdigit((unsigned char)*p)) return false;
        long v = 0;
        while (isdigit((unsigned char)*p)) {
            v = v * 10 + (*p++ - '0');
            if (v > 1000000) return false;
        }
        out[i] = (int)v;
        if (i < 2 && *p++ != '.') return false;
    }
    return *p == 0;
}

static int compare(const int a[3], const int b[3]) {
    for (int i = 0; i < 3; i++)
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

std::string first_lines(const std::string& body, int max_lines) {
    std::string out;
    int shown = 0;
    size_t pos = 0;
    while (pos <= body.size() && shown < max_lines) {
        size_t end = body.find('\n', pos);
        if (end == std::string::npos) end = body.size();
        std::string line = body.substr(pos, end - pos);
        pos = end + 1;
        // Trim, then skip what reads badly as plain text.
        size_t a = line.find_first_not_of(" \t\r");
        if (a == std::string::npos) continue;
        line = line.substr(a, line.find_last_not_of(" \t\r") - a + 1);
        if (line[0] == '>' || line[0] == '#' || line[0] == '|' || line.compare(0, 3, "---") == 0) continue;
        std::string t;
        for (char c : line)
            if (c != '`' && c != '*' && (unsigned char)c >= 0x20 && (unsigned char)c < 0x7F) t += c;
        if (t.empty()) continue;
        if (t.size() > 100) t = t.substr(0, 97) + "...";
        out += t;
        out += '\n';
        shown++;
    }
    if (!out.empty()) out.pop_back();
    return out;
}

// ---- the releases list ----
// Just enough JSON for it: each object of the top-level array gives its tag_name, body and
// draft; everything else is skipped. Malformed input stops the parse, and what was read
// before it stands.
namespace {
struct Release {
    std::string tag, body;
    bool draft = false;
};

struct Json {
    const char* p;
    const char* end;
    int depth = 0;

    void ws() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    }
    bool eat(char c) {
        ws();
        if (p < end && *p == c) {
            p++;
            return true;
        }
        return false;
    }
    static void utf8(std::string& s, uint32_t c) {
        if (c < 0x80) s += (char)c;
        else if (c < 0x800) { s += (char)(0xC0 | (c >> 6)); s += (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { s += (char)(0xE0 | (c >> 12)); s += (char)(0x80 | ((c >> 6) & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
        else { s += (char)(0xF0 | (c >> 18)); s += (char)(0x80 | ((c >> 12) & 0x3F)); s += (char)(0x80 | ((c >> 6) & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
    }
    bool hex4(uint32_t& v) {
        if (end - p < 4) return false;
        v = 0;
        for (int i = 0; i < 4; i++) {
            const char c = *p++;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
            else return false;
        }
        return true;
    }
    bool string(std::string* out) {
        if (!eat('"')) return false;
        while (p < end && *p != '"') {
            char c = *p++;
            if (c != '\\') {
                if (out) *out += c;
                continue;
            }
            if (p >= end) return false;
            c = *p++;
            uint32_t u = 0;
            switch (c) {
            case 'n': u = '\n'; break;
            case 't': u = '\t'; break;
            case 'r': u = '\r'; break;
            case 'b': u = '\b'; break;
            case 'f': u = '\f'; break;
            case 'u':
                if (!hex4(u)) return false;
                if (u >= 0xD800 && u < 0xDC00 && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                    uint32_t lo;
                    p += 2;
                    if (!hex4(lo)) return false;
                    u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                }
                break;
            default: u = (unsigned char)c; break;  // \" \\ \/
            }
            if (out) utf8(*out, u);
        }
        if (p >= end) return false;
        p++;
        return true;
    }
    // Any value, read past. `out_bool` gets true/false when the value is one.
    bool skip(bool* out_bool = nullptr) {
        ws();
        if (p >= end) return false;
        if (*p == '"') return string(nullptr);
        if (*p == '{' || *p == '[') {
            if (++depth > 64) return false;
            const char close = *p == '{' ? '}' : ']';
            const bool object = *p == '{';
            p++;
            if (eat(close)) { depth--; return true; }
            do {
                if (object && (!string(nullptr) || !eat(':'))) return false;
                if (!skip()) return false;
            } while (eat(','));
            depth--;
            return eat(close);
        }
        const char* start = p;
        while (p < end && (isalnum((unsigned char)*p) || *p == '-' || *p == '+' || *p == '.')) p++;
        if (out_bool) *out_bool = (size_t)(p - start) == 4 && !strncmp(start, "true", 4);
        return p > start;
    }
    bool release(Release& r) {
        if (!eat('{')) return false;
        if (eat('}')) return true;
        do {
            std::string key;
            if (!string(&key) || !eat(':')) return false;
            ws();
            if (key == "tag_name" && p < end && *p == '"') { if (!string(&r.tag)) return false; }
            else if (key == "body" && p < end && *p == '"') { if (!string(&r.body)) return false; }
            else if (key == "draft") { if (!skip(&r.draft)) return false; }
            else if (!skip()) return false;
        } while (eat(','));
        return eat('}');
    }
};

// The newest release that is not a draft and has a vX.Y.Z name, or false.
bool newest(const std::string& text, Release& best, int best_v[3]) {
    Json j{text.data(), text.data() + text.size()};
    if (!j.eat('[')) return false;
    bool found = false;
    if (j.eat(']')) return false;
    do {
        Release r;
        if (!j.release(r)) break;
        int v[3];
        if (r.draft || !parse_version(r.tag, v)) continue;
        if (!found || compare(v, best_v) > 0) {
            best = std::move(r);
            memcpy(best_v, v, sizeof v);
            found = true;
        }
    } while (j.eat(','));
    return found;
}

// ---- the request ----
constexpr size_t kMaxBytes = 4u << 20;
constexpr int kTimeoutMs = 6000;

#ifdef _WIN32
std::wstring widen(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

bool http_get(const std::string& url, std::string& out) {
    std::wstring wurl = widen(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof uc;
    wchar_t host[256], path[2048];
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    wchar_t extra[2048];
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = 2048;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) return false;
    const bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    std::wstring object = std::wstring(path, uc.dwUrlPathLength) + std::wstring(extra, uc.dwExtraInfoLength);
    bool ok = false;
    HINTERNET s = WinHttpOpen(L"gcn-recomp-update-check", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET c = nullptr, r = nullptr;
    if (s) {
        WinHttpSetTimeouts(s, kTimeoutMs, kTimeoutMs, kTimeoutMs, kTimeoutMs);
        c = WinHttpConnect(s, std::wstring(host, uc.dwHostNameLength).c_str(), uc.nPort, 0);
    }
    if (c)
        r = WinHttpOpenRequest(c, L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                               https ? WINHTTP_FLAG_SECURE : 0);
    if (r && WinHttpSendRequest(r, L"Accept: application/vnd.github+json\r\n", (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0,
                                0) &&
        WinHttpReceiveResponse(r, nullptr)) {
        DWORD code = 0, size = sizeof code;
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &code, &size, WINHTTP_NO_HEADER_INDEX);
        if (code == 200) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kTimeoutMs * 2);
            ok = true;
            char buf[16384];
            for (;;) {
                DWORD got = 0;
                if (!WinHttpReadData(r, buf, sizeof buf, &got)) { ok = false; break; }
                if (!got) break;
                out.append(buf, got);
                if (out.size() > kMaxBytes || std::chrono::steady_clock::now() > deadline) { ok = false; break; }
            }
        }
    }
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
    return ok;
}
#elif !defined(__ANDROID__)
bool http_get(const std::string& url, std::string& out) {
    int fd[2];
    if (pipe(fd) != 0) return false;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fd[1], 1);
    posix_spawn_file_actions_addclose(&fa, fd[0]);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    const std::string max_time = std::to_string(kTimeoutMs * 2 / 1000);
    const std::string connect = std::to_string(kTimeoutMs / 1000);
    const char* argv[] = {"curl", "-fsL", "--connect-timeout", connect.c_str(), "--max-time", max_time.c_str(),
                          "--max-filesize", "4194304", "-A", "gcn-recomp-update-check",
                          "-H", "Accept: application/vnd.github+json", url.c_str(), nullptr};
    pid_t pid;
    const int rc = posix_spawnp(&pid, "curl", &fa, nullptr, (char* const*)argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(fd[1]);
    if (rc != 0) {
        close(fd[0]);
        return false;
    }
    char buf[16384];
    ssize_t got;
    while ((got = read(fd[0], buf, sizeof buf)) > 0 && out.size() <= kMaxBytes) out.append(buf, (size_t)got);
    close(fd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 && out.size() <= kMaxBytes;
}
#else
bool http_get(const std::string&, std::string&) { return false; }
#endif

void run(std::string api, std::string local) {
    std::string text;
    Release rel;
    int rv[3] = {}, lv[3] = {};
    const bool got = http_get(api, text) && newest(text, rel, rv) && parse_version(local, lv);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!got) {
        g_status.state = State::Failed;
    } else if (compare(rv, lv) <= 0) {
        g_status.state = State::Current;
        g_status.remote = rel.tag;
    } else {
        g_status.state = State::Newer;
        g_status.remote = rel.tag;
        g_status.notes = first_lines(rel.body);
        if (!g_noticed) g_notice = true;
    }
    if (getenv("GCN_UPDATE_LOG")) {
        static const char* kNames[] = {"off", "idle", "checking", "failed", "current", "newer"};
        fprintf(stderr, "[update] %s: local %s, newest %s\n", kNames[(int)g_status.state], local.c_str(),
                g_status.remote.empty() ? "-" : g_status.remote.c_str());
        fflush(stderr);
    }
    g_busy = false;
}
}  // namespace

void check_now() {
    if (!g_configured || g_busy.exchange(true)) return;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status.state = State::Checking;
    }
    std::thread(run, g_config.api, g_config.version).detach();
}

void start() {
    static bool started;
    if (started) return;
    started = true;
    if (g_config_fn) g_config_fn(g_config);
    int v[3];
    g_configured = !g_config.api.empty() && parse_version(g_config.version, v);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status.local = g_config.version;
        g_status.state = g_configured ? State::Idle : State::Off;
    }
    if (getenv("GCN_UPDATE_LOG")) {
        fprintf(stderr, "[update] %s (version \"%s\")%s%s\n",
                g_configured ? (s_check ? "checking" : "the setting is off") : "no check", g_config.version.c_str(),
                g_config.off_reason.empty() ? "" : ": ", g_config.off_reason.c_str());
        fflush(stderr);
    }
    if (g_configured && s_check) check_now();
}

}  // namespace update
