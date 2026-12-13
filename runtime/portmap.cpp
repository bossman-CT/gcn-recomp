// Port mapping on the home router: UPnP IGD, then NAT-PMP. See portmap.h.
#include "portmap.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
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
    explicit Sock(int type) { net_start(); s = socket(AF_INET, type, 0); }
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

// ---- HTTP, just enough for a router ----
struct Url { std::string host; uint16_t port = 80; std::string path = "/"; };

bool parse_url(const std::string& url, Url& out) {
    if (url.compare(0, 7, "http://") != 0) return false;
    const size_t start = 7;
    const size_t slash = url.find('/', start);
    std::string hostport = url.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
    out.path = slash == std::string::npos ? "/" : url.substr(slash);
    const size_t colon = hostport.find(':');
    out.port = 80;
    if (colon != std::string::npos) {
        const int p = atoi(hostport.c_str() + colon + 1);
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

// The body of a response, de-chunked. `status` is the HTTP status, 0 when none came.
bool http(const Url& u, const std::string& request, int& status, std::string& body) {
    status = 0;
    body.clear();
    Sock s(SOCK_STREAM);
    if (!s.ok()) return false;
    if (is_loopback(u.host)) bind_loopback(s.s);
    set_nonblocking(s.s);
    const sockaddr_in a = make_addr(u.host, u.port);
    if (connect(s.s, (const sockaddr*)&a, sizeof a) != 0 && !connect_pending()) return false;
    {
        fd_set wr;
        FD_ZERO(&wr);
        FD_SET(s.s, &wr);
        timeval tv{2, 0};
        if (select((int)s.s + 1, nullptr, &wr, nullptr, &tv) <= 0) return false;
        int err = 0;
        socklen_t len = sizeof err;
        getsockopt(s.s, SOL_SOCKET, SO_ERROR, (char*)&err, &len);
        if (err) return false;
    }
    size_t sent = 0;
    const auto deadline = Clock::now() + std::chrono::seconds(3);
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
    while (Clock::now() < deadline && resp.size() < (256u << 10)) {
        if (!wait_readable(s.s, 200)) continue;
        const int n = (int)recv(s.s, buf, sizeof buf, 0);
        if (n <= 0) break;
        resp.append(buf, (size_t)n);
    }
    const size_t head_end = resp.find("\r\n\r\n");
    if (head_end == std::string::npos || resp.compare(0, 5, "HTTP/") != 0) return false;
    const size_t sp = resp.find(' ');
    if (sp == std::string::npos || sp > head_end) return false;
    status = atoi(resp.c_str() + sp + 1);
    const std::string head = lower(resp.substr(0, head_end));
    std::string raw = resp.substr(head_end + 4);
    if (head.find("transfer-encoding: chunked") != std::string::npos) {
        size_t i = 0;
        while (i < raw.size()) {
            const size_t eol = raw.find("\r\n", i);
            if (eol == std::string::npos) break;
            const unsigned long n = strtoul(raw.substr(i, eol - i).c_str(), nullptr, 16);
            if (n == 0 || eol + 2 + n > raw.size()) break;
            body.append(raw, eol + 2, n);
            i = eol + 2 + n + 2;
        }
    } else {
        body = std::move(raw);
    }
    return true;
}

std::string host_header(const Url& u) { return u.host + ":" + std::to_string(u.port); }

// The text between <tag> and </tag> (any namespace prefix, case ignored) at or after `from`.
std::string xml_value(const std::string& xml, const std::string& tag, size_t from = 0, size_t* end = nullptr) {
    const std::string lx = lower(xml), lt = lower(tag);
    size_t i = from;
    for (;;) {
        i = lx.find(lt, i);
        if (i == std::string::npos) return "";
        // `tag` must end a start tag's name: "<tag>" or "<p:tag>".
        const size_t open = lx.rfind('<', i);
        const bool start_tag = open != std::string::npos && lx.find('>', open) >= i &&
                               (open + 1 == i || lx[i - 1] == ':') && lx.compare(i + lt.size(), 1, ">") == 0;
        if (!start_tag) { i += lt.size(); continue; }
        const size_t v = i + lt.size() + 1;
        const size_t close = lx.find("</", v);
        if (close == std::string::npos) return "";
        if (end) *end = close;
        std::string s = xml.substr(v, close - v);
        while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
        size_t k = 0;
        while (k < s.size() && isspace((unsigned char)s[k])) k++;
        return s.substr(k);
    }
}

// ---- what add_udp made, for remove() ----
std::mutex g_m;
std::string g_method;           // empty: nothing mapped
Url g_control;                  // UPnP
std::string g_service;
uint16_t g_port;                // the external port
std::string g_gateway;          // NAT-PMP
uint16_t g_gateway_port;
uint16_t g_internal_port;

// ---- UPnP IGD ----
struct Igd { Url control; std::string service; };

const char* kServices[] = {
    "urn:schemas-upnp-org:service:WANIPConnection:2",
    "urn:schemas-upnp-org:service:WANIPConnection:1",
    "urn:schemas-upnp-org:service:WANPPPConnection:1",
};

// The SSDP search: the LOCATION of each gateway that answers, and who answered.
std::vector<std::pair<std::string, std::string>> ssdp_search(std::string& error) {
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
    auto deadline = start + std::chrono::milliseconds(2000);
    bool resent = false;
    while (Clock::now() < deadline) {
        if (!resent && Clock::now() - start > std::chrono::milliseconds(700)) { send_all(); resent = true; }
        if (!wait_readable(s.s, 100)) continue;
        char buf[2048];
        sockaddr_in from{};
        socklen_t fl = sizeof from;
        const int n = (int)recvfrom(s.s, buf, sizeof buf - 1, 0, (sockaddr*)&from, &fl);
        if (n <= 0) continue;
        buf[n] = 0;
        const std::string text(buf, (size_t)n), lt = lower(text);
        const size_t loc = lt.find("\nlocation:");
        if (loc == std::string::npos) continue;
        size_t v = loc + 10;
        while (v < text.size() && text[v] == ' ') v++;
        const size_t eol = text.find_first_of("\r\n", v);
        const std::string url = text.substr(v, eol == std::string::npos ? std::string::npos : eol - v);
        bool known = false;
        for (auto& f : found) known |= f.first == url;
        if (!known) found.push_back({url, ipv4_text(from.sin_addr)});
        // Others on the network may answer too; a little longer for them, then stop.
        deadline = std::min(deadline, Clock::now() + std::chrono::milliseconds(300));
    }
    if (found.empty()) error = "no UPnP gateway answered";
    return found;
}

bool igd_from(const std::string& location, Igd& out, std::string& error) {
    Url u;
    if (!parse_url(location, u)) { error = "the gateway's description address is not plain http://<ip>"; return false; }
    int status;
    std::string xml;
    const std::string req = "GET " + u.path + " HTTP/1.1\r\nHost: " + host_header(u) + "\r\nConnection: close\r\n\r\n";
    if (!http(u, req, status, xml) || status != 200) { error = "the gateway's description did not load"; return false; }
    std::string base = xml_value(xml, "URLBase");
    if (base.empty()) base = "http://" + host_header(u);
    while (!base.empty() && base.back() == '/') base.pop_back();
    for (const char* svc : kServices) {
        const size_t at = lower(xml).find(lower(svc));
        if (at == std::string::npos) continue;
        std::string ctl = xml_value(xml, "controlURL", at);
        if (ctl.empty()) continue;
        if (ctl.compare(0, 7, "http://") != 0) ctl = base + (ctl[0] == '/' ? "" : "/") + ctl;
        if (!parse_url(ctl, out.control)) continue;
        out.service = svc;
        return true;
    }
    error = "the gateway offers no WANIPConnection or WANPPPConnection service";
    return false;
}

// A SOAP call. Returns the HTTP status; `body` is the answer, `upnp_error` its errorCode.
int soap(const Igd& g, const char* action, const std::string& args, std::string& body, int& upnp_error) {
    const std::string env = "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                            "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" + std::string(action) +
                            " xmlns:u=\"" + g.service + "\">" + args + "</u:" + action + "></s:Body></s:Envelope>\r\n";
    const std::string req = "POST " + g.control.path + " HTTP/1.1\r\nHost: " + host_header(g.control) +
                            "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"" + g.service + "#" + action +
                            "\"\r\nContent-Length: " + std::to_string(env.size()) + "\r\nConnection: close\r\n\r\n" + env;
    int status = 0;
    upnp_error = 0;
    if (!http(g.control, req, status, body)) return 0;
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

bool try_upnp(uint16_t port, const char* description, Result& r, std::string& responder) {
    std::string error;
    const auto found = ssdp_search(error);
    for (const auto& f : found) {
        responder = f.second;
        Igd g;
        if (!igd_from(f.first, g, error)) continue;
        const std::string client = local_address_to(g.control.host);
        if (client.empty()) { error = "no address of this PC on the gateway's network"; continue; }
        r.local_ip = client;
        std::string body;
        int uerr = 0;
        int status = soap(g, "AddPortMapping", mapping_args(port, true, port, client, description, kLeaseS), body, uerr);
        if (status != 200 && uerr == 725)  // OnlyPermanentLeasesSupported
            status = soap(g, "AddPortMapping", mapping_args(port, true, port, client, description, 0), body, uerr);
        if (status != 200) {
            if (uerr == 718) error = "the router already forwards UDP port " + std::to_string(port) + " to another device";
            else if (uerr) error = "the router refused the mapping (UPnP error " + std::to_string(uerr) + ")";
            else error = "the router did not answer the mapping request";
            continue;
        }
        r.mapped = true;
        r.method = "UPnP";
        r.external_port = port;
        if (soap(g, "GetExternalIPAddress", "", body, uerr) == 200) {
            const std::string ip = xml_value(body, "NewExternalIPAddress");
            in_addr a;
            if (parse_ipv4(ip, a)) r.external_ip = ip;
        }
        std::lock_guard<std::mutex> lk(g_m);
        g_method = "UPnP";
        g_control = g.control;
        g_service = g.service;
        g_port = port;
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
                uint16_t& mapped, int& result) {
    uint8_t req[12] = {0, 1, 0, 0, (uint8_t)(internal >> 8), (uint8_t)internal, (uint8_t)(external >> 8), (uint8_t)external,
                       (uint8_t)(lifetime >> 24), (uint8_t)(lifetime >> 16), (uint8_t)(lifetime >> 8), (uint8_t)lifetime};
    uint8_t resp[16];
    if (!natpmp_call(gw, gw_port, req, sizeof req, 129, resp, sizeof resp)) { result = -1; return false; }
    result = be16(resp + 2);
    if (result != 0 || be16(resp + 8) != internal) return false;
    mapped = be16(resp + 10);
    return true;
}

bool try_natpmp(uint16_t port, Result& r, const std::string& responder) {
    std::string gw;
    uint16_t gw_port = 5351;
    if (const char* e = getenv("GCN_PORTMAP_GATEWAY")) {
        if (!parse_target(e, gw, gw_port, 5351)) { r.error = "GCN_PORTMAP_GATEWAY is not <ip>[:<port>]"; return false; }
    } else {
        gw = default_gateway();
        if (gw.empty()) gw = responder;
    }
    if (gw.empty()) { r.error = "no default gateway found for NAT-PMP"; return false; }
    if (r.local_ip.empty()) r.local_ip = is_loopback(gw) ? "127.0.0.1" : local_address_to(gw);
    uint16_t mapped = 0;
    int result = 0;
    if (!natpmp_map(gw, gw_port, port, port, kLeaseS, mapped, result) || mapped == 0) {
        r.error = result < 0 ? "no NAT-PMP answer from the gateway " + gw
                             : "the gateway refused the NAT-PMP mapping (result " + std::to_string(result) + ")";
        return false;
    }
    r.mapped = true;
    r.method = "NAT-PMP";
    r.external_port = mapped;
    const uint8_t req[2] = {0, 0};
    uint8_t resp[12];
    if (natpmp_call(gw, gw_port, req, sizeof req, 128, resp, sizeof resp) && be16(resp + 2) == 0) {
        in_addr a;
        memcpy(&a.s_addr, resp + 8, 4);
        r.external_ip = ipv4_text(a);
    }
    std::lock_guard<std::mutex> lk(g_m);
    g_method = "NAT-PMP";
    g_gateway = gw;
    g_gateway_port = gw_port;
    g_internal_port = port;
    g_port = mapped;
    return true;
}

}  // namespace

Result add_udp(uint16_t port, const char* description) {
    Result r;
    const char* only = getenv("GCN_PORTMAP_ONLY");
    const bool upnp = !only || !strcmp(only, "upnp"), natpmp = !only || !strcmp(only, "natpmp");
    std::string responder, upnp_error;
    if (upnp) {
        if (try_upnp(port, description, r, responder)) return r;
        upnp_error = r.error;
    }
    if (natpmp && try_natpmp(port, r, responder)) return r;
    if (!upnp_error.empty()) r.error = "UPnP: " + upnp_error + (natpmp ? "; NAT-PMP: " + r.error : "");
    else r.error = "NAT-PMP: " + r.error;
    if (r.local_ip.empty()) r.local_ip = local_address();
    return r;
}

void remove() {
    std::lock_guard<std::mutex> lk(g_m);
    if (g_method == "UPnP") {
        Igd g{g_control, g_service};
        std::string body;
        int uerr = 0;
        soap(g, "DeletePortMapping", mapping_args(g_port, false, 0, "", "", 0), body, uerr);
    } else if (g_method == "NAT-PMP") {
        uint16_t mapped;
        int result;
        natpmp_map(g_gateway, g_gateway_port, g_internal_port, 0, 0, mapped, result);
    }
    g_method.clear();
}

std::string local_address() { return local_address_to("203.0.113.1"); }

bool is_private_ipv4(const std::string& ip) {
    in_addr a;
    if (!parse_ipv4(ip, a)) return false;
    const uint32_t v = ntohl(a.s_addr);
    return (v >> 24) == 10 || (v >> 24) == 127 || (v >> 20) == (172u << 4 | 1) || (v >> 16) == (192u << 8 | 168) ||
           (v >> 22) == (100u << 2 | 1) || (v >> 16) == (169u << 8 | 254) || v == 0;
}

}  // namespace portmap
