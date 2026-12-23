// Port mapping on the home router: UPnP IGD, then NAT-PMP. See portmap.h.
#include "portmap.h"
#include "platform.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <share.h>
#include <windows.h>
using sock_t = SOCKET;
static const sock_t kNoSock = INVALID_SOCKET;
static void close_sock(sock_t s) { closesocket(s); }
static void set_nonblocking(sock_t s) { u_long nb = 1; ioctlsocket(s, FIONBIO, &nb); }
static bool connect_pending() { const int e = WSAGetLastError(); return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/file.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using sock_t = int;
static const sock_t kNoSock = -1;
static void close_sock(sock_t s) { close(s); }
static void set_nonblocking(sock_t s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
static bool connect_pending() { return errno == EINPROGRESS; }
#endif

namespace portmap {
namespace {

using Clock = std::chrono::steady_clock;

void net_start() {
#ifdef _WIN32
    static bool started = [] { WSADATA w; return WSAStartup(MAKEWORD(2, 2), &w) == 0; }();
    (void)started;
#endif
}

// A socket closed when it goes out of scope.
struct Sock {
    sock_t s = kNoSock;
    explicit Sock(int type) {
        net_start();
        s = socket(AF_INET, type, 0);
        // Not for a program this one starts.
#ifdef _WIN32
        if (s != kNoSock) SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
#else
        if (s != kNoSock) fcntl(s, F_SETFD, FD_CLOEXEC);
#endif
    }
    ~Sock() { if (s != kNoSock) close_sock(s); }
    Sock(const Sock&) = delete;
    Sock& operator=(const Sock&) = delete;
    bool ok() const { return s != kNoSock; }
};

bool wait_readable(sock_t s, int ms) {
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(s, &rd);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    return select((int)s + 1, &rd, nullptr, nullptr, &tv) > 0;
}

bool parse_ipv4(const std::string& ip, in_addr& out) { return inet_pton(AF_INET, ip.c_str(), &out) == 1; }
std::string ipv4_text(in_addr a) {
    char b[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &a, b, sizeof b);
    return b;
}
bool is_loopback(const std::string& ip) { return ip.rfind("127.", 0) == 0; }

// "<ip>[:<port>]" from a test variable.
bool parse_target(const char* spec, std::string& ip, uint16_t& port, uint16_t default_port) {
    std::string s = spec;
    const size_t colon = s.find(':');
    port = default_port;
    if (colon != std::string::npos) {
        const int p = atoi(s.c_str() + colon + 1);
        if (p <= 0 || p > 65535) return false;
        port = (uint16_t)p;
        s.resize(colon);
    }
    in_addr a;
    if (!parse_ipv4(s, a)) return false;
    ip = s;
    return true;
}

sockaddr_in make_addr(const std::string& ip, uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    parse_ipv4(ip, a.sin_addr);
    return a;
}

void bind_loopback(sock_t s) {
    sockaddr_in a = make_addr("127.0.0.1", 0);
    bind(s, (const sockaddr*)&a, sizeof a);
}

// ---- addresses ----
// A private address on a home network (RFC 1918): where a router is.
bool is_lan_ipv4(const std::string& ip) {
    in_addr a;
    if (!parse_ipv4(ip, a)) return false;
    const uint32_t v = ntohl(a.s_addr);
    return (v >> 24) == 10 || (v >> 20) == (172u << 4 | 1) || (v >> 16) == (192u << 8 | 168);
}

// The gateway: the default route's next hop, or GCN_PORTMAP_GATEWAY's address in a test. Only
// this address is asked anything, and only its answers count: another device on the network
// may answer an SSDP search too, and it must not make this PC send requests elsewhere or give
// the address that goes into the join code.
struct Gateway {
    std::string ip;          // empty: not known (then a private address that answers SSDP is taken)
    uint16_t pmp_port = 5351;
    std::string error;
};
std::string default_gateway();
Gateway find_gateway() {
    Gateway g;
    if (const char* e = getenv("GCN_PORTMAP_GATEWAY")) {
        if (!parse_target(e, g.ip, g.pmp_port, 5351)) g.error = "GCN_PORTMAP_GATEWAY is not <ip>[:<port>]";
        else if (!is_loopback(g.ip) && !is_lan_ipv4(g.ip)) g.error = "GCN_PORTMAP_GATEWAY is not a loopback or private address";
        if (!g.error.empty()) g.ip.clear();
        return g;
    }
    g.ip = default_gateway();
    if (!g.ip.empty() && !is_lan_ipv4(g.ip)) {
        g.error = "the default gateway " + g.ip + " is not a private address, so it is not a home router";
        g.ip.clear();
    }
    return g;
}
// Whether `ip` may be the router: the gateway, or with no gateway known, a private address.
bool may_be_router(const Gateway& g, const std::string& ip) {
    if (!g.ip.empty()) return ip == g.ip;
    return g.error.empty() && is_lan_ipv4(ip);
}

// ---- HTTP, just enough for a router ----
constexpr size_t kMaxResponse = 256u << 10;  // a router's description is a few KB
constexpr size_t kMaxPath = 512;
constexpr size_t kMaxLocations = 4;          // gateways whose description is tried
constexpr int kUpnpSeconds = 8;              // all of the UPnP part, the search included

struct Url { std::string host; uint16_t port = 80; std::string path = "/"; };

// A path that can go into a request line: it starts with '/', is not too long, and holds no
// space or control character (a CR or LF would start another header or request).
bool safe_path(const std::string& p) {
    if (p.empty() || p[0] != '/' || p.size() > kMaxPath) return false;
    for (char c : p)
        if ((unsigned char)c <= 0x20 || (unsigned char)c >= 0x7F) return false;
    return true;
}

bool parse_url(const std::string& url, Url& out) {
    if (url.compare(0, 7, "http://") != 0) return false;
    const size_t start = 7;
    const size_t slash = url.find('/', start);
    std::string hostport = url.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
    out.path = slash == std::string::npos ? "/" : url.substr(slash);
    if (!safe_path(out.path)) return false;
    const size_t colon = hostport.find(':');
    out.port = 80;
    if (colon != std::string::npos) {
        const std::string ps = hostport.substr(colon + 1);
        if (ps.empty() || ps.size() > 5 || ps.find_first_not_of("0123456789") != std::string::npos) return false;
        const int p = atoi(ps.c_str());
        if (p <= 0 || p > 65535) return false;
        out.port = (uint16_t)p;
        hostport.resize(colon);
    }
    in_addr a;
    if (!parse_ipv4(hostport, a)) return false;  // a router gives its address, never a name
    out.host = hostport;
    return true;
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = (char)tolower((unsigned char)c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// A whole response: the HTTP status and the body, de-chunked. False for a response that is
// not HTTP or whose chunks do not add up. A body cut short (the router closed early) is kept.
bool parse_response(const std::string& resp, int& status, std::string& body) {
    status = 0;
    body.clear();
    const size_t head_end = resp.find("\r\n\r\n");
    if (head_end == std::string::npos || resp.compare(0, 5, "HTTP/") != 0) return false;
    const size_t sp = resp.find(' ');
    if (sp == std::string::npos || sp > head_end) return false;
    status = atoi(resp.c_str() + sp + 1);
    const std::string head = lower(resp.substr(0, head_end));
    const size_t start = head_end + 4;
    if (head.find("transfer-encoding: chunked") == std::string::npos) {
        body = resp.substr(start);
        return true;
    }
    size_t i = start;
    while (i < resp.size()) {
        const size_t eol = resp.find("\r\n", i);
        if (eol == std::string::npos) return true;  // cut short
        // The chunk's size in hex, perhaps with an extension after ';'. At most 7 digits: no
        // chunk is larger than a whole response may be, and the sum below cannot wrap.
        size_t k = i;
        uint64_t n = 0;
        while (k < eol && hex_digit(resp[k]) >= 0) {
            if (k - i >= 7) return false;
            n = n * 16 + (uint64_t)hex_digit(resp[k]);
            k++;
        }
        if (k == i || (k < eol && resp[k] != ';' && resp[k] != ' ' && resp[k] != '\t')) return false;
        if (n == 0) return true;  // the last chunk
        const size_t data = eol + 2;
        if (n > resp.size() - data) return false;  // larger than what came
        body.append(resp, data, (size_t)n);
        i = data + (size_t)n;
        if (resp.size() - i >= 2 && resp.compare(i, 2, "\r\n") != 0) return false;
        i += std::min<size_t>(2, resp.size() - i);
    }
    return true;
}

// One request and its answer. Stops at `until`, and never takes more than 3 s.
bool http(const Url& u, const std::string& request, int& status, std::string& body, Clock::time_point until) {
    status = 0;
    body.clear();
    const auto deadline = std::min(until, Clock::now() + std::chrono::seconds(3));
    auto ms_left = [&] {
        return (int)std::max<long long>(0, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count());
    };
    Sock s(SOCK_STREAM);
    if (!s.ok() || ms_left() == 0) return false;
    if (is_loopback(u.host)) bind_loopback(s.s);
    set_nonblocking(s.s);
    const sockaddr_in a = make_addr(u.host, u.port);
    if (connect(s.s, (const sockaddr*)&a, sizeof a) != 0 && !connect_pending()) return false;
    {
        fd_set wr;
        FD_ZERO(&wr);
        FD_SET(s.s, &wr);
        const int ms = std::min(2000, ms_left());
        timeval tv{ms / 1000, (ms % 1000) * 1000};
        if (select((int)s.s + 1, nullptr, &wr, nullptr, &tv) <= 0) return false;
        int err = 0;
        socklen_t len = sizeof err;
        getsockopt(s.s, SOL_SOCKET, SO_ERROR, (char*)&err, &len);
        if (err) return false;
    }
    size_t sent = 0;
    while (sent < request.size()) {
        const int n = (int)::send(s.s, request.data() + sent, (int)(request.size() - sent), 0);
        if (n > 0) { sent += (size_t)n; continue; }
        if (Clock::now() > deadline) return false;
        fd_set wr;
        FD_ZERO(&wr);
        FD_SET(s.s, &wr);
        timeval tv{0, 100000};
        select((int)s.s + 1, nullptr, &wr, nullptr, &tv);
    }
    std::string resp;
    char buf[4096];
    while (Clock::now() < deadline && resp.size() < kMaxResponse) {
        if (!wait_readable(s.s, std::min(200, std::max(1, ms_left())))) continue;
        const int n = (int)recv(s.s, buf, (int)std::min(sizeof buf, kMaxResponse - resp.size()), 0);
        if (n <= 0) break;
        resp.append(buf, (size_t)n);
    }
    return parse_response(resp, status, body);
}

std::string host_header(const Url& u) { return u.host + ":" + std::to_string(u.port); }

// The text between <tag> and </tag> (any namespace prefix, case ignored) at or after `from`.
// Linear in the text: each candidate looks back at most 32 characters for its '<'.
std::string xml_value(const std::string& xml, const std::string& tag, size_t from = 0) {
    const std::string lx = lower(xml), lt = lower(tag);
    auto name_char = [](char c) { return isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.'; };
    for (size_t i = lx.find(lt, from); i != std::string::npos; i = lx.find(lt, i + 1)) {
        // `tag` must be a start tag's whole name: "<tag>" or "<p:tag>".
        if (i == 0 || i + lt.size() >= lx.size() || lx[i + lt.size()] != '>') continue;
        size_t k = i;
        if (lx[k - 1] == ':') {
            k--;
            for (int steps = 0; k > 0 && steps < 32 && name_char(lx[k - 1]); steps++) k--;
        }
        if (k == 0 || lx[k - 1] != '<') continue;
        const size_t v = i + lt.size() + 1;
        const size_t close = lx.find("</", v);
        if (close == std::string::npos) return "";
        std::string s = xml.substr(v, close - v);
        while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
        size_t j = 0;
        while (j < s.size() && isspace((unsigned char)s[j])) j++;
        return s.substr(j);
    }
    return "";
}

// ---- the mappings this PC asked for ----
// Each is noted here and in a file of its own (kFolder) before the router is asked, and struck only
// when the router confirms that it is gone. So one whose answer came late, whose removal failed or
// whose program crashed is known at the next start, which takes it back (clean_left_overs). The
// program that made a mapping holds its file open for itself alone: a file that opens is left over.
struct Mapping {
    std::string method;         // "UPnP" or "NAT-PMP"
    Url control;                // UPnP
    std::string service;
    std::string gateway;        // NAT-PMP
    uint16_t gateway_port = 0;
    std::string client, description;  // as the router was told
    uint16_t port = 0;          // the external port
    uint16_t internal = 0;
    long long made = 0, until = 0;  // time(); until 0: no end
    bool sure = false;          // the router confirmed it to this program
    FILE* file = nullptr;
    std::string path;
    const std::string& host() const { return method == "UPnP" ? control.host : gateway; }
};
constexpr const char* kFolder = "saves/netplay";
constexpr long long kDay = 24 * 3600;

// Never destroyed: the renewing thread may still wait when the program's statics go.
std::mutex& g_m = *new std::mutex;
std::condition_variable& g_cv = *new std::condition_variable;
std::vector<Mapping>& g_mappings = *new std::vector<Mapping>;
uint32_t g_mapping;             // counts mappings and removals: a renewing thread ends when it changes
bool g_removed;                 // remove() ran: add_udp must not ask for one more

// The file for this program alone; null when another has it (or there is none). Not for a program
// that this one starts.
FILE* open_alone(const std::string& path, bool make) {
#ifdef _WIN32
    return _fsopen(path.c_str(), make ? "w+bN" : "r+bN", _SH_DENYRW);
#else
    FILE* f = fopen(path.c_str(), make ? "w+be" : "r+be");
    if (f && flock(fileno(f), LOCK_EX | LOCK_NB) != 0) { fclose(f); f = nullptr; }
    return f;
#endif
}
void write_file(const Mapping& m) {
    if (!m.file) return;
    rewind(m.file);
    // Every number that changes has a fixed width, so the text never gets shorter.
    fprintf(m.file, "The game asked the router for this and removes it. If the game crashed, its next start does.\n"
                    "until=%020lld\nmethod=%s\nmade=%lld\nport=%u\ninternal=%u\nclient=%s\ndescription=%s\n",
            m.until, m.method.c_str(), m.made, m.port, m.internal, m.client.c_str(), m.description.c_str());
    if (m.method == "UPnP")
        fprintf(m.file, "control=http://%s:%u%s\nservice=%s\n", m.control.host.c_str(), m.control.port, m.control.path.c_str(),
                m.service.c_str());
    else fprintf(m.file, "gateway=%s\ngateway_port=%u\n", m.gateway.c_str(), m.gateway_port);
    fflush(m.file);
}
// Notes a mapping that the router is about to be asked for. g_m held.
Mapping& note(Mapping m, int lease) {
    m.made = (long long)time(nullptr);
    m.until = lease ? m.made + lease : 0;
    plat_make_dirs(kFolder);
    for (int i = 0; i < 100 && !m.file; i++) {
        m.path = std::string(kFolder) + "/router-" + std::to_string(m.port) + "-" + std::to_string(i) + ".txt";
        std::error_code ec;
        if (!std::filesystem::exists(m.path, ec) && !ec) m.file = open_alone(m.path, true);
    }
    write_file(m);
    g_mappings.push_back(std::move(m));
    return g_mappings.back();
}
void set_lease(Mapping& m, int lease) {
    m.until = lease ? (long long)time(nullptr) + lease : 0;
    write_file(m);
}
// The file of a mapping that is gone, or (`keep`) of one for the next start.
void close_file(Mapping& m, bool keep) {
    if (!m.file) return;
    fclose(m.file);
    m.file = nullptr;
    std::error_code ec;
    if (!keep) std::filesystem::remove(m.path, ec);
}
// The last one noted is not on the router. g_m held.
void strike_last() {
    close_file(g_mappings.back(), false);
    g_mappings.pop_back();
}

// ---- UPnP IGD ----
struct Igd { Url control; std::string service; };

const char* kServices[] = {
    "urn:schemas-upnp-org:service:WANIPConnection:2",
    "urn:schemas-upnp-org:service:WANIPConnection:1",
    "urn:schemas-upnp-org:service:WANPPPConnection:1",
};

// One SSDP answer: its LOCATION, when it comes from the router and names the router itself.
bool ssdp_answer(const std::string& text, const std::string& responder, const Gateway& g, std::string& url) {
    if (!may_be_router(g, responder)) return false;
    const std::string lt = lower(text);
    const size_t loc = lt.find("\nlocation:");
    if (loc == std::string::npos) return false;
    size_t v = loc + 10;
    while (v < text.size() && (text[v] == ' ' || text[v] == '\t')) v++;
    const size_t eol = text.find_first_of("\r\n", v);
    url = text.substr(v, eol == std::string::npos ? std::string::npos : eol - v);
    while (!url.empty() && (url.back() == ' ' || url.back() == '\t')) url.pop_back();
    Url u;
    return parse_url(url, u) && u.host == responder;
}

// The SSDP search: the LOCATION of each gateway that answers (at most kMaxLocations), and who
// answered. Answers from anyone but the router, or naming another host, are ignored.
std::vector<std::pair<std::string, std::string>> ssdp_search(const Gateway& g, Clock::time_point until,
                                                             std::string& error) {
    std::vector<std::pair<std::string, std::string>> found;
    std::string ip = "239.255.255.250";
    uint16_t port = 1900;
    if (const char* e = getenv("GCN_PORTMAP_SSDP")) {
        if (!parse_target(e, ip, port, 1900)) { error = "GCN_PORTMAP_SSDP is not <ip>:<port>"; return found; }
    }
    Sock s(SOCK_DGRAM);
    if (!s.ok()) { error = "no UDP socket"; return found; }
    if (is_loopback(ip)) bind_loopback(s.s);
    else {
        const unsigned char ttl = 2;
        setsockopt(s.s, IPPROTO_IP, IP_MULTICAST_TTL, (const char*)&ttl, sizeof ttl);
    }
    const sockaddr_in to = make_addr(ip, port);
    const char* kTargets[] = {"urn:schemas-upnp-org:device:InternetGatewayDevice:1",
                              "urn:schemas-upnp-org:device:InternetGatewayDevice:2"};
    auto send_all = [&] {
        for (const char* st : kTargets) {
            const std::string msg = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\n"
                                    "MX: 1\r\nST: " + std::string(st) + "\r\n\r\n";
            sendto(s.s, msg.data(), (int)msg.size(), 0, (const sockaddr*)&to, sizeof to);
        }
    };
    send_all();
    const auto start = Clock::now();
    auto deadline = std::min(until, start + std::chrono::milliseconds(2000));
    bool resent = false;
    int ignored = 0;
    while (Clock::now() < deadline && found.size() < kMaxLocations) {
        if (!resent && Clock::now() - start > std::chrono::milliseconds(700)) { send_all(); resent = true; }
        if (!wait_readable(s.s, 100)) continue;
        char buf[2048];
        sockaddr_in from{};
        socklen_t fl = sizeof from;
        const int n = (int)recvfrom(s.s, buf, sizeof buf - 1, 0, (sockaddr*)&from, &fl);
        if (n <= 0) continue;
        std::string url;
        if (!ssdp_answer(std::string(buf, (size_t)n), ipv4_text(from.sin_addr), g, url)) { ignored++; continue; }
        bool known = false;
        for (auto& f : found) known |= f.first == url;
        if (!known) found.push_back({url, ipv4_text(from.sin_addr)});
        // The router may answer more than once; a little longer for that, then stop.
        deadline = std::min(deadline, Clock::now() + std::chrono::milliseconds(300));
    }
    if (found.empty())
        error = ignored ? "no UPnP answer from the router (" + std::to_string(ignored) +
                              " answers from other devices or naming another host were ignored)"
                        : "no UPnP gateway answered";
    return found;
}

// The router's description: its control address, which must be on the router (`host`) too.
bool igd_parse(const std::string& xml, const Url& desc, const std::string& host, Igd& out, std::string& error) {
    std::string base = xml_value(xml, "URLBase");
    if (!base.empty()) {
        Url b;
        if (!parse_url(base, b) || b.host != host) {
            error = "the router's description points to another host (URLBase)";
            return false;
        }
    } else {
        base = "http://" + host_header(desc);
    }
    while (!base.empty() && base.back() == '/') base.pop_back();
    const std::string lx = lower(xml);
    for (const char* svc : kServices) {
        const size_t at = lx.find(lower(svc));
        if (at == std::string::npos) continue;
        std::string ctl = xml_value(xml, "controlURL", at);
        if (ctl.empty()) continue;
        if (ctl.compare(0, 7, "http://") != 0) ctl = base + (ctl[0] == '/' ? "" : "/") + ctl;
        Url c;
        if (!parse_url(ctl, c)) { error = "the router's control address is not a plain http://<ip>/<path>"; continue; }
        if (c.host != host) { error = "the router's control address points to another host"; continue; }
        out.control = c;
        out.service = svc;
        return true;
    }
    if (error.empty()) error = "the gateway offers no WANIPConnection or WANPPPConnection service";
    return false;
}

bool igd_from(const std::string& location, const std::string& host, Clock::time_point until, Igd& out,
              std::string& error) {
    Url u;
    if (!parse_url(location, u) || u.host != host) { error = "the gateway's description address is not on the gateway"; return false; }
    int status;
    std::string xml;
    const std::string req = "GET " + u.path + " HTTP/1.1\r\nHost: " + host_header(u) + "\r\nConnection: close\r\n\r\n";
    if (!http(u, req, status, xml, until) || status != 200) { error = "the gateway's description did not load"; return false; }
    return igd_parse(xml, u, host, out, error);
}

// A SOAP call. Returns the HTTP status; `body` is the answer, `upnp_error` its errorCode.
int soap(const Igd& g, const char* action, const std::string& args, std::string& body, int& upnp_error,
         Clock::time_point until) {
    const std::string env = "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                            "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" + std::string(action) +
                            " xmlns:u=\"" + g.service + "\">" + args + "</u:" + action + "></s:Body></s:Envelope>\r\n";
    const std::string req = "POST " + g.control.path + " HTTP/1.1\r\nHost: " + host_header(g.control) +
                            "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"" + g.service + "#" + action +
                            "\"\r\nContent-Length: " + std::to_string(env.size()) + "\r\nConnection: close\r\n\r\n" + env;
    int status = 0;
    upnp_error = 0;
    if (!http(g.control, req, status, body, until)) return 0;
    const std::string code = xml_value(body, "errorCode");
    if (!code.empty()) upnp_error = atoi(code.c_str());
    return status;
}

std::string xml_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '&') o += "&amp;";
        else if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else if ((unsigned char)c >= 0x20 && c != '"') o += c;
    }
    return o;
}

std::string mapping_args(uint16_t ext, bool with_rest, uint16_t internal, const std::string& client,
                         const std::string& desc, int lease) {
    std::string a = "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string(ext) +
                    "</NewExternalPort><NewProtocol>UDP</NewProtocol>";
    if (with_rest)
        a += "<NewInternalPort>" + std::to_string(internal) + "</NewInternalPort><NewInternalClient>" + client +
             "</NewInternalClient><NewEnabled>1</NewEnabled><NewPortMappingDescription>" + xml_escape(desc) +
             "</NewPortMappingDescription><NewLeaseDuration>" + std::to_string(lease) + "</NewLeaseDuration>";
    return a;
}

// This PC's address on the way to `ip` (connect() on a UDP socket sends nothing).
std::string local_address_to(const std::string& ip) {
    Sock s(SOCK_DGRAM);
    if (!s.ok()) return "";
    const sockaddr_in to = make_addr(ip, 9);
    if (connect(s.s, (const sockaddr*)&to, sizeof to) != 0) return "";
    sockaddr_in me{};
    socklen_t ml = sizeof me;
    if (getsockname(s.s, (sockaddr*)&me, &ml) != 0) return "";
    const std::string t = ipv4_text(me.sin_addr);
    return t == "0.0.0.0" ? "" : t;
}

int lease_wanted() {
    if (const char* e = getenv("GCN_PORTMAP_LEASE")) return std::clamp(atoi(e), 2, kLeaseS);
    return kLeaseS;
}

// Starts the thread that renews the mapping just made. g_m held. `again` asks the router for the
// same mapping, with g_m held, and gives the new lease, or 0 when the router did not take it.
void keep_mapping(int lease, std::function<int()> again) {
    const uint32_t mine = ++g_mapping;
    std::thread([mine, lease, again]() mutable {
        std::unique_lock<std::mutex> lk(g_m);
        auto ends = Clock::now() + std::chrono::seconds(lease);
        auto wait = std::chrono::milliseconds(lease * 500);
        bool failing = false;
        for (;;) {
            if (g_cv.wait_for(lk, wait, [&] { return g_mapping != mine; })) return;
            const int got = again();
            if (got > 0) {
                lease = got;
                ends = Clock::now() + std::chrono::seconds(lease);
                wait = std::chrono::milliseconds(lease * 500);
                for (Mapping& m : g_mappings)
                    if (m.sure) set_lease(m, lease);
                fprintf(stderr, "[netplay] the router renewed the forwarding for %d s\n", lease);
                failing = false;
                continue;
            }
            // Several tries fit into the half of the lease that is left, and it goes on after it.
            wait = std::chrono::milliseconds(std::clamp(lease * 1000 / 16, 500, 60000));
            if (!failing) {
                const auto left = std::chrono::duration_cast<std::chrono::seconds>(ends - Clock::now()).count();
                fprintf(stderr, "[netplay] the router did not renew the forwarding (%d s of it left); asking again\n",
                        (int)std::max<long long>(left, 0));
            }
            failing = true;
        }
    }).detach();
}

bool try_upnp(uint16_t port, const char* description, const Gateway& gw, Result& r, std::string& responder) {
    std::string error;
    const auto until = Clock::now() + std::chrono::seconds(kUpnpSeconds);
    const auto found = ssdp_search(gw, until, error);
    for (const auto& f : found) {
        if (Clock::now() >= until) { error = "the router took too long to answer"; break; }
        Igd g;
        if (!igd_from(f.first, f.second, until, g, error)) continue;
        responder = f.second;
        const std::string client = local_address_to(g.control.host);
        if (client.empty()) { error = "no address of this PC on the gateway's network"; continue; }
        r.local_ip = client;
        std::string body;
        int uerr = 0;
        int lease = lease_wanted();
        const std::string args = mapping_args(port, true, port, client, description, lease);
        {
            // g_m is held while the router is asked, so that remove() waits and then takes it back.
            std::lock_guard<std::mutex> lk(g_m);
            if (g_removed) { error = "cancelled"; break; }
            Mapping m;
            m.method = "UPnP";
            m.control = g.control;
            m.service = g.service;
            m.client = client;
            m.description = description;
            m.port = m.internal = port;
            Mapping& mine = note(std::move(m), lease);
            int status = soap(g, "AddPortMapping", args, body, uerr, until);
            if (status != 200 && uerr == 725) {  // OnlyPermanentLeasesSupported
                lease = 0;
                set_lease(mine, 0);
                status = soap(g, "AddPortMapping", mapping_args(port, true, port, client, description, 0), body, uerr, until);
            }
            if (status != 200) {
                if (uerr == 718) error = "the router already forwards UDP port " + std::to_string(port) + " to another device";
                else if (uerr) error = "the router refused the mapping (UPnP error " + std::to_string(uerr) + ")";
                else error = "the router did not answer the mapping request";
                // Refused, or nothing is at this address. Without an answer the router may still make
                // the mapping: remove() asks.
                if (uerr || (status >= 400 && status < 500)) strike_last();
                continue;
            }
            mine.sure = true;
            if (lease)
                keep_mapping(lease, [g, args, lease] {
                    std::string answer;
                    int err = 0;
                    return soap(g, "AddPortMapping", args, answer, err, Clock::now() + std::chrono::seconds(3)) == 200 ? lease : 0;
                });
        }
        r.mapped = true;
        r.method = "UPnP";
        r.external_port = port;
        // The public address, from the router alone (its control address is on the gateway).
        if (soap(g, "GetExternalIPAddress", "", body, uerr, Clock::now() + std::chrono::seconds(3)) == 200) {
            const std::string ip = xml_value(body, "NewExternalIPAddress");
            in_addr a;
            if (parse_ipv4(ip, a)) r.external_ip = ip;
        }
        return true;
    }
    r.error = error;
    return false;
}

// ---- NAT-PMP ----
std::string default_gateway() {
#ifdef _WIN32
    MIB_IPFORWARDROW row{};
    in_addr probe;
    parse_ipv4("203.0.113.1", probe);  // a documentation address: only the route to it is asked
    if (GetBestRoute(probe.s_addr, 0, &row) == NO_ERROR && row.dwForwardNextHop) {
        in_addr a;
        a.s_addr = row.dwForwardNextHop;
        return ipv4_text(a);
    }
    return "";
#elif defined(__linux__)
    FILE* f = fopen("/proc/net/route", "r");
    if (!f) return "";
    char line[512];
    std::string gw;
    while (fgets(line, sizeof line, f)) {
        char iface[64];
        unsigned long dest, gate, flags;
        if (sscanf(line, "%63s %lx %lx %lx", iface, &dest, &gate, &flags) == 4 && dest == 0 && gate != 0) {
            in_addr a;
            a.s_addr = (uint32_t)gate;  // the kernel prints it in network order, read as a host word
            gw = ipv4_text(a);
            break;
        }
    }
    fclose(f);
    return gw;
#else
    return "";
#endif
}

uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

// One NAT-PMP request, sent again at 250, 500 and 1000 ms (RFC 6886 starts at 250).
bool natpmp_call(const std::string& gw, uint16_t gw_port, const uint8_t* req, size_t n, uint8_t want_op, uint8_t* resp,
                 size_t want_len) {
    Sock s(SOCK_DGRAM);
    if (!s.ok()) return false;
    if (is_loopback(gw)) bind_loopback(s.s);
    const sockaddr_in to = make_addr(gw, gw_port);
    for (int wait = 250; wait <= 1000; wait *= 2) {
        sendto(s.s, (const char*)req, (int)n, 0, (const sockaddr*)&to, sizeof to);
        const auto deadline = Clock::now() + std::chrono::milliseconds(wait);
        while (Clock::now() < deadline) {
            if (!wait_readable(s.s, 50)) continue;
            uint8_t buf[64];
            sockaddr_in from{};
            socklen_t fl = sizeof from;
            const int got = (int)recvfrom(s.s, (char*)buf, sizeof buf, 0, (sockaddr*)&from, &fl);
            // Only the gateway's answer to this request counts (RFC 6886 3.1).
            if (got < (int)want_len || from.sin_addr.s_addr != to.sin_addr.s_addr || from.sin_port != to.sin_port) continue;
            if (buf[0] != 0 || buf[1] != want_op) continue;
            memcpy(resp, buf, want_len);
            return true;
        }
    }
    return false;
}

bool natpmp_map(const std::string& gw, uint16_t gw_port, uint16_t internal, uint16_t external, uint32_t lifetime,
                uint16_t& mapped, uint32_t& granted, int& result) {
    uint8_t req[12] = {0, 1, 0, 0, (uint8_t)(internal >> 8), (uint8_t)internal, (uint8_t)(external >> 8), (uint8_t)external,
                       (uint8_t)(lifetime >> 24), (uint8_t)(lifetime >> 16), (uint8_t)(lifetime >> 8), (uint8_t)lifetime};
    uint8_t resp[16];
    if (!natpmp_call(gw, gw_port, req, sizeof req, 129, resp, sizeof resp)) { result = -1; return false; }
    result = be16(resp + 2);
    if (result != 0 || be16(resp + 8) != internal) return false;
    mapped = be16(resp + 10);
    granted = be32(resp + 12);
    return true;
}

// One request to end the mapping of `internal`, without waiting for the answer.
void natpmp_send_delete(const std::string& gw, uint16_t gw_port, uint16_t internal) {
    Sock s(SOCK_DGRAM);
    if (!s.ok()) return;
    if (is_loopback(gw)) bind_loopback(s.s);
    const sockaddr_in to = make_addr(gw, gw_port);
    const uint8_t req[12] = {0, 1, 0, 0, (uint8_t)(internal >> 8), (uint8_t)internal};
    sendto(s.s, (const char*)req, sizeof req, 0, (const sockaddr*)&to, sizeof to);
}

bool try_natpmp(uint16_t port, const Gateway& g, Result& r, const std::string& responder) {
    // The gateway alone; with none known, the private address whose UPnP answer passed the checks.
    if (!g.error.empty()) { r.error = g.error; return false; }
    const std::string gw = g.ip.empty() ? responder : g.ip;
    const uint16_t gw_port = g.pmp_port;
    if (gw.empty()) { r.error = "no default gateway found for NAT-PMP"; return false; }
    if (r.local_ip.empty()) r.local_ip = is_loopback(gw) ? "127.0.0.1" : local_address_to(gw);
    uint16_t mapped = 0;
    uint32_t granted = 0;
    int result = 0;
    const int wanted = lease_wanted();
    {
        std::lock_guard<std::mutex> lk(g_m);  // as in try_upnp
        if (g_removed) { r.error = "cancelled"; return false; }
        Mapping m;
        m.method = "NAT-PMP";
        m.gateway = gw;
        m.gateway_port = gw_port;
        m.client = r.local_ip;
        m.port = m.internal = port;
        Mapping& mine = note(std::move(m), wanted);
        if (!natpmp_map(gw, gw_port, port, port, (uint32_t)wanted, mapped, granted, result) || mapped == 0) {
            // Three requests without an answer: mostly a gateway without NAT-PMP. If it is the answers
            // that got lost, this one takes the mapping away again.
            if (result < 0) natpmp_send_delete(gw, gw_port, port);
            strike_last();
            r.error = result < 0 ? "no NAT-PMP answer from the gateway " + gw
                                 : "the gateway refused the NAT-PMP mapping (result " + std::to_string(result) + ")";
            return false;
        }
        mine.sure = true;
        mine.port = mapped;
        // The gateway says how long it keeps the mapping, which may be less than was asked for.
        auto lease_of = [wanted](uint32_t got) { return (int)std::clamp<uint32_t>(got, 2, (uint32_t)wanted); };
        set_lease(mine, lease_of(granted));
        keep_mapping(lease_of(granted), [=] {
            uint16_t now_at = 0;
            uint32_t got = 0;
            int res = 0;
            if (!natpmp_map(gw, gw_port, port, mapped, (uint32_t)wanted, now_at, got, res) || now_at == 0) return 0;
            if (now_at != mapped)
                fprintf(stderr, "[netplay] the router now forwards another port than the one in the code\n");
            return lease_of(got);
        });
    }
    r.mapped = true;
    r.method = "NAT-PMP";
    r.external_port = mapped;
    const uint8_t req[2] = {0, 0};
    uint8_t resp[12];
    // The public address, from the gateway alone (natpmp_call takes no other answer).
    if (natpmp_call(gw, gw_port, req, sizeof req, 128, resp, sizeof resp) && be16(resp + 2) == 0) {
        in_addr a;
        memcpy(&a.s_addr, resp + 8, 4);
        r.external_ip = ipv4_text(a);
    }
    return true;
}

// ---- taking a mapping back ----
enum class Back { Gone, NotOurs, Unknown };
// Asks the router to end a mapping. Only its own answer counts: Unknown when none came, or when the
// router refused. One that this program is not sure of may be another device's by now, so the router
// is asked first whose it is.
Back take_back(const Mapping& m) {
    if (m.method == "NAT-PMP") {
        // A gateway takes this only for the PC that asks, and says so too when there is none.
        uint16_t mapped;
        uint32_t granted;
        int result;
        return natpmp_map(m.gateway, m.gateway_port, m.internal, 0, 0, mapped, granted, result) ? Back::Gone : Back::Unknown;
    }
    const Igd g{m.control, m.service};
    const std::string args = mapping_args(m.port, false, 0, "", "", 0);
    auto until = [] { return Clock::now() + std::chrono::seconds(3); };
    constexpr int kNoSuchEntry = 714;
    std::string body;
    int uerr = 0;
    if (!m.sure) {
        const int status = soap(g, "GetSpecificPortMappingEntry", args, body, uerr, until());
        // A router that did not answer the request in time may still be about to do it.
        if (uerr == kNoSuchEntry) return (long long)time(nullptr) - m.made < 30 ? Back::Unknown : Back::Gone;
        if (status != 200) return Back::Unknown;
        const std::string desc = xml_value(body, "NewPortMappingDescription");  // some routers cut it
        if (xml_value(body, "NewInternalClient") != m.client || atoi(xml_value(body, "NewInternalPort").c_str()) != m.internal ||
            m.description.compare(0, desc.size(), desc) != 0)
            return Back::NotOurs;
    }
    return soap(g, "DeletePortMapping", args, body, uerr, until()) == 200 || uerr == kNoSuchEntry ? Back::Gone : Back::Unknown;
}

// A mapping from its file; false for one that is not whole.
bool read_file(FILE* f, Mapping& m) {
    char buf[4096];
    const size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = 0;
    const std::string text = buf;
    auto field = [&](const char* name) -> std::string {
        const std::string key = std::string("\n") + name + "=";
        const size_t at = text.find(key);
        if (at == std::string::npos) return "";
        const size_t from = at + key.size(), to = text.find('\n', from);
        return to == std::string::npos ? "" : text.substr(from, to - from);
    };
    auto port = [&](const char* name) { const int v = atoi(field(name).c_str()); return (uint16_t)(v > 0 && v < 65536 ? v : 0); };
    m.method = field("method");
    m.client = field("client");
    m.description = field("description");
    m.made = atoll(field("made").c_str());
    m.until = atoll(field("until").c_str());
    m.port = port("port");
    m.internal = port("internal");
    in_addr a;
    if (!m.port || !m.internal || m.made <= 0) return false;
    if (m.method == "UPnP") {
        m.service = field("service");
        bool known = false;
        for (const char* s : kServices) known |= m.service == s;
        return known && parse_url(field("control"), m.control);
    }
    m.gateway = field("gateway");
    m.gateway_port = port("gateway_port");
    return m.method == "NAT-PMP" && m.gateway_port && parse_ipv4(m.gateway, a);
}

std::vector<std::string> left_files() {
    std::vector<std::string> v;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(kFolder, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("router-", 0) == 0 && it->path().extension() == ".txt") v.push_back(std::string(kFolder) + "/" + name);
    }
    return v;
}

// Takes back what an earlier run of the program left on the router. Asks only the gateway the mapping
// was made on, and nothing when there is nothing left over.
void clean_left_overs(const Gateway& gw) {
    static std::mutex& m_clean = *new std::mutex;
    std::lock_guard<std::mutex> lk(m_clean);
    for (const std::string& path : left_files()) {
        Mapping m;
        m.path = path;
        m.file = open_alone(path, false);
        if (!m.file) continue;  // the program that made it still runs
        if (!read_file(m.file, m)) { close_file(m, false); continue; }
        const long long now = (long long)time(nullptr);
        // A lease ends on its own, though not every router keeps to it. After months it is the
        // record that is wrong.
        const long long over = m.method == "NAT-PMP" ? m.until : m.until ? m.until + 7 * kDay : m.made + 90 * kDay;
        if (now > over) { close_file(m, false); continue; }
        if (gw.ip.empty() || m.host() != gw.ip) { close_file(m, true); continue; }  // another network
        Back b = take_back(m);
        if (b == Back::Unknown && m.method == "UPnP") {
            // A router has another control address after it started again.
            std::string error;
            const auto until = Clock::now() + std::chrono::seconds(kUpnpSeconds);
            for (const auto& f : ssdp_search(gw, until, error)) {
                Igd g;
                if (b != Back::Unknown || !igd_from(f.first, f.second, until, g, error)) continue;
                m.control = g.control;
                m.service = g.service;
                b = take_back(m);
            }
        }
        if (b == Back::Gone) fprintf(stderr, "[netplay] the router no longer forwards UDP port %u, which an earlier session left\n", m.port);
        close_file(m, b == Back::Unknown);
    }
}

}  // namespace

Result add_udp(uint16_t port, const char* description) {
    Result r;
    const char* only = getenv("GCN_PORTMAP_ONLY");
    const bool upnp = !only || !strcmp(only, "upnp"), natpmp = !only || !strcmp(only, "natpmp");
    const Gateway gw = find_gateway();
    {
        std::lock_guard<std::mutex> lk(g_m);
        g_removed = false;
    }
    clean_left_overs(gw);
    std::string responder, upnp_error;
    if (upnp) {
        if (!gw.error.empty()) r.error = gw.error;
        else if (try_upnp(port, description, gw, r, responder)) return r;
        upnp_error = r.error;
    }
    if (natpmp && try_natpmp(port, gw, r, responder)) return r;
    if (!upnp_error.empty()) r.error = "UPnP: " + upnp_error + (natpmp ? "; NAT-PMP: " + r.error : "");
    else r.error = "NAT-PMP: " + r.error;
    if (r.local_ip.empty()) r.local_ip = local_address();
    return r;
}

void remove() {
    std::lock_guard<std::mutex> lk(g_m);
    g_removed = true;
    g_mapping++;
    g_cv.notify_all();
    for (Mapping& m : g_mappings) {
        const auto t0 = Clock::now();
        Back b = take_back(m);
        // Again when the router refused, not when it is silent: the player waits for the program to end.
        if (b == Back::Unknown && Clock::now() - t0 < std::chrono::milliseconds(1500)) b = take_back(m);
        if (b == Back::Unknown)
            fprintf(stderr, "[netplay] the router did not confirm that UDP port %u is closed again; the game asks it at its next start\n", m.port);
        close_file(m, b == Back::Unknown);
    }
    g_mappings.clear();
}

void clean() {
    if (left_files().empty()) return;
    std::thread([] { clean_left_overs(find_gateway()); }).detach();
}

std::string local_address() {
    // A test names the address this PC seems to have.
    if (const char* e = getenv("GCN_PORTMAP_LOCAL")) return e;
    return local_address_to("203.0.113.1");
}

bool is_private_ipv4(const std::string& ip) {
    in_addr a;
    if (!parse_ipv4(ip, a)) return false;
    const uint32_t v = ntohl(a.s_addr);
    return (v >> 24) == 10 || (v >> 24) == 127 || (v >> 20) == (172u << 4 | 1) || (v >> 16) == (192u << 8 | 168) ||
           (v >> 22) == (100u << 2 | 1) || (v >> 16) == (169u << 8 | 254) || v == 0;
}

bool is_public_ipv4(const std::string& ip) {
    in_addr a;
    if (!parse_ipv4(ip, a)) return false;
    const uint32_t v = ntohl(a.s_addr);
    return !is_private_ipv4(ip) && (v >> 24) != 0 && (v >> 28) < 14;  // not 0/8, multicast or reserved
}

// ---- the parser test (--netplay-portmap-fuzz) ----
int fuzz(uint64_t count, uint32_t seed) {
    std::mt19937_64 rng(seed);
    auto rnd = [&](uint64_t n) { return n ? rng() % n : 0; };
    const std::string host = "192.168.1.1";
    Gateway gw;
    gw.ip = host;
    int fails = 0;
    auto fail = [&](const char* what, const std::string& input) {
        if (fails++ < 5) {
            std::string shown;
            for (char c : input.substr(0, 120)) shown += (c >= 0x20 && c < 0x7F) ? c : '.';
            fprintf(stderr, "[portmap fuzz] FAILED: %s; input: %s\n", what, shown.c_str());
        }
    };
    const std::string desc =
        "<?xml version=\"1.0\"?><root><URLBase>http://192.168.1.1:5000/</URLBase><device><serviceList><service>"
        "<serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>"
        "<controlURL>/ctl/IPConn</controlURL></service></serviceList></device></root>";
    const std::string templates[] = {
        "HTTP/1.1 200 OK\r\nContent-Type: text/xml\r\n\r\n" + desc,
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n10\r\n0123456789abcdef\r\n5;x=y\r\nhello\r\n0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nffffffffffffffff\r\nabc\r\n0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nFFFFFFFE\r\nabc\r\n",
        "HTTP/1.1 200 OK\r\n\r\n<URLBase>http://10.0.0.9/</URLBase><serviceType>urn:schemas-upnp-org:service:WANIPConnection:1"
        "</serviceType><controlURL>/ctl</controlURL>",
        "HTTP/1.1 200 OK\r\n\r\n<serviceType>urn:schemas-upnp-org:service:WANIPConnection:2</serviceType>"
        "<controlURL>/ctl\r\nHost: 10.0.0.9\r\n\r\nGET /x</controlURL>",
        "HTTP/1.1 200 OK\r\n\r\n<serviceType>urn:schemas-upnp-org:service:WANPPPConnection:1</serviceType>"
        "<a:controlURL>http://127.0.0.1:80/ctl</a:controlURL><controlURL>/c t l</controlURL>",
        "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=120\r\nLOCATION: http://192.168.1.1:5000/rootDesc.xml\r\n\r\n",
        "HTTP/1.1 200 OK\r\nLOCATION: http://8.8.8.8:80/x\r\nlocation: http://192.168.1.1:1/\r\n\r\n",
    };
    const char* pieces[] = {"\r\n", "<", ">", "</", ":", "controlURL", "URLBase", "http://", "192.168.1.1", "10.0.0.9",
                            "/", " ", "\n", "0\r\n", "ffffffff\r\n", ";", "LOCATION: ", "<p:controlURL>", "%0d%0a"};
    // The worst case for the tag search: a description full of near misses, as large as a
    // response may be. It must stay fast.
    {
        std::string big;
        while (big.size() < kMaxResponse) big += "<a:controlurl:controlurl x>controlURL<";
        const auto t0 = Clock::now();
        for (int k = 0; k < 4; k++) (void)xml_value(big, "controlURL");
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        if (ms > 2000) fail("the tag search is slow on a large description", "(near misses)");
    }
    uint64_t taken = 0;
    for (uint64_t done = 0; done < count; done++) {
        std::string in = templates[rnd(sizeof templates / sizeof templates[0])];
        const int kind = (int)rnd(4);
        if (kind == 0) {
            in.resize(rnd(in.size() + 1));
        } else if (kind == 1) {
            const int flips = 1 + (int)rnd(8);
            for (int f = 0; f < flips && !in.empty(); f++) in[rnd(in.size())] = (char)rng();
        } else if (kind == 2) {
            const int adds = 1 + (int)rnd(6);
            for (int f = 0; f < adds; f++) in.insert(rnd(in.size() + 1), pieces[rnd(sizeof pieces / sizeof pieces[0])]);
        } else {
            in.resize(rnd(600));
            for (char& c : in) c = (char)rng();
        }
        int status = 0;
        std::string body;
        if (parse_response(in, status, body) && body.size() > in.size()) fail("a body larger than the response", in);
        std::string url;
        if (ssdp_answer(in, host, gw, url)) {
            Url u;
            if (!parse_url(url, u) || u.host != host || !safe_path(u.path)) fail("an SSDP answer naming another host", in);
        }
        if (ssdp_answer(in, "192.168.1.2", gw, url)) fail("an SSDP answer from a device that is not the gateway", in);
        Url d;
        parse_url("http://192.168.1.1:5000/rootDesc.xml", d);
        Igd g;
        std::string error;
        for (const std::string* x : {&in, &body}) {
            if (!igd_parse(*x, d, host, g, error)) continue;
            taken++;
            if (g.control.host != host || !safe_path(g.control.path)) fail("a control address off the gateway or unsafe", *x);
        }
    }
    fprintf(stderr, "[portmap fuzz] %llu inputs (seed %u): %s; %llu descriptions taken, every one on the gateway\n",
            (unsigned long long)count, seed, fails ? "FAILED" : "no crash, every rule held", (unsigned long long)taken);
    return fails ? 1 : 0;
}

}  // namespace portmap
