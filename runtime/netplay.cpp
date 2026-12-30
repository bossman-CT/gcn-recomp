// Netplay in delay-based lockstep. See netplay.h.
#include "netplay.h"
#include "netplay_auth.h"
#include "runtime.h"
#include "platform.h"
#include "portmap.h"
#include "settings.h"
#include "input_log.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if __has_include("gcn_build_id.h")
#include "gcn_build_id.h"
#endif
#ifndef GCN_BUILD_ID
#define GCN_BUILD_ID "unknown"
#define GCN_BUILD_LABEL "unknown"
#define GCN_BUILD_TOOLCHAIN ""
#endif

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
using sock_t = SOCKET;
static const sock_t kNoSock = INVALID_SOCKET;
static void close_sock(sock_t s) { closesocket(s); }
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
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
#endif

PadState pad_live(int chan);  // hw/si.cpp: what the frontend last gave the channel
uint64_t exi_font_digest();   // hw/exi.cpp: the system fonts the loader read

namespace netplay {
namespace {

using Clock = std::chrono::steady_clock;

// ---- the protocol ----
constexpr uint32_t kMagic = 0x504E4347;  // "GCNP"
constexpr uint32_t kProtocol = 7;
enum Type : uint8_t {
    HELLO = 1, REJECT, WELCOME, READY, BOOT, INPUT, DESYNC, BYE, PING, PONG, START, START_ACK,
    CHALLENGE, PROOF, REFUSED,
};
// Why the host does not take a joiner. Only this number crosses the network, with a version's name at
// most: the side that reads it writes the text (reject_text, difference_text), so nobody at the other
// end can put words on this screen as the program's own. A number keeps its meaning for ever.
enum class Refusal : uint8_t {
    None = 0,
    Protocol = 1, WrongCode = 2, TooManyTries = 3,       // in a REJECT, before the session's keys
    Damaged = 4, Build = 5, Disc = 6, Shared = 7,        // in a REFUSED, to a joiner with the code
};
// A REJECT is the joiner's nonce, this mark, the Refusal and the host's protocol. Up to protocol 6 a text
// stood in place of the mark, its length first, which is never this large. So either side can tell
// what the other speaks; keep this layout, and the hello's, in every later protocol.
constexpr uint16_t kRefusalMark = 0xFFFF;
constexpr uint32_t kLastTextProtocol = 6;
constexpr int kTicksPerHash = 60;          // submitted frames between state hashes (GCN_NETPLAY_HASH_EVERY)
constexpr int kMaxDelay = 30;              // ticks
constexpr size_t kMaxPacket = 1400;        // nothing larger is sent, and nothing larger is read
constexpr size_t kMaxText = 1000;          // the longest string field
// A hello and a proof are padded to this size, and a shorter one gets no answer. No answer to
// one is larger (the welcome is at most kMaxPacket too), so a hello with a forged sender address
// cannot make the host send more to that address than the forger sent.
constexpr size_t kHelloBytes = kMaxPacket;

// ---- the secret ----
// A host that the network can reach takes nobody but the holder of the join code. The code
// holds, beside the address, kSecretDigits random digits, new for each session. Neither side
// sends them, or anything they could be read from. The steps:
//
//   joiner -> host  HELLO      the protocol, a nonce
//   host -> joiner  CHALLENGE  the nonce again, a salt, a cookie
//   joiner -> host  PROOF      the nonce, the cookie, a tag
//   host -> joiner  WELCOME    the host's nonce, the session, a tag
//   joiner -> host  READY      what both must share (verify_ready), a tag
//
// - The key K is PBKDF2 of the secret with the salt, kKeyRounds rounds (netplay_auth.h).
// - The cookie is a tag over the joiner's address, its nonce and the time, under a key only the
//   host has. The host keeps nothing for a hello: a proof brings the cookie back, which shows
//   that its sender gets what is sent to its address.
// - The proof's tag is under a key from K. Only a joiner with the secret can make it. Until it
//   is right, the host says nothing about itself but "you need the code" or "a wrong code".
// - The session's two keys, one for each direction, come from K and both nonces. Every packet
//   from the welcome on ends in a tag under the sender's key; one without it is not read. So
//   nobody who does not have the secret can end a match, or play in it, by a forged address.
//   And the welcome's tag shows the joiner that the host has the secret too. Until then the
//   joiner says nothing about itself but the protocol; after it, digests of what both must share
//   and its build's name, never a setting's text or a path.
//
// A guess needs an answer from the host for each try, and kWrongPerAddress slows each address.
// Many addresses together stay far from the 7.9e17 secrets, so strangers never close a session.
//
// A listener on the way who records a session, or a false host at the address in the code, has a
// tag to try secrets against on its own. The rounds and the length of the secret are against that:
// at about 9e9 rounds a second (one fast graphics card) all of them take 280,000 years. A false host
// may choose the salt, and could make a table for it in advance; that is the same work. (With the
// joiner's nonce in the salt the host would have to do the rounds for each stranger's proof, which
// would let strangers keep it busy.) The tags do not hide the packets: a listener can read the
// inputs and the settings.
//
// A host on 127.0.0.1 has no secret unless --netplay-key asks for one: the same steps with an
// empty one.
constexpr size_t kTag = 16, kNonce = 16;
constexpr size_t kSecretDigits = 12;       // base 31: 59.4 bits
constexpr uint32_t kKeyRounds = 100000;
constexpr int kCookieS = 30;               // a cookie is good for this long, up to twice
constexpr int kWrongPerAddress = 5;        // wrong codes from one address, then nothing from it for kWrongWaitS
constexpr int kWrongWaitS = 60;
constexpr size_t kWrongMost = 4096;        // addresses with a wrong code that the host remembers
constexpr int kJoinQuietS = 3;             // host: a joiner that does not answer the welcome for this long is dropped
constexpr int kBanS = 10;                  // and its address is ignored for this long
constexpr int kStartS = 10;                // host: so is one that does not confirm the start for this long
constexpr int kJoinStartS = 20;            // joiner: the host must start the session this long after its first ping
constexpr int kRing = 1024;                // ticks of input kept, each side
constexpr uint32_t kMaxInputsPerPacket = 100;
constexpr int kHashRing = 8;
constexpr int kBlocks = (RAM_SIZE + ARAM_SIZE) / 0x100000;
constexpr int kPeerTimeoutS = 20;          // no packet for this long: the other side is gone (paused or not)
constexpr int kPings = 20;                 // round trips measured in the handshake
constexpr uint16_t kPadButtons = PAD_LEFT | PAD_RIGHT | PAD_DOWN | PAD_UP | PAD_Z | PAD_R | PAD_L | PAD_A | PAD_B |
                                 PAD_X | PAD_Y | PAD_START;
// The session's start time must be a time the RTC can hold: from 2000 (its epoch) to 2100.
constexpr long long kEpochMin = 946684800, kEpochMax = 4102444800;

// Exit codes for a session that stops.
constexpr int kExitDesync = 3, kExitPeerGone = 4, kExitRefused = 5;

// A 64-bit digest: the same xxHash-like mix as the state hash, for files and strings.
constexpr uint64_t P1 = 0x9E3779B185EBCA87ull, P2 = 0xC2B2AE3D27D4EB4Full, P3 = 0x165667B19E3779F9ull;
inline uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
struct Digest {
    uint64_t a = P1 + P2, b = P2, c = 0, d = 0 - P1, len = 0;
    uint8_t tail[32];
    size_t ntail = 0;
    static uint64_t round_(uint64_t acc, uint64_t w) { return rotl(acc + w * P2, 31) * P1; }
    void block(const uint8_t* p) {
        uint64_t w[4];
        memcpy(w, p, 32);
        a = round_(a, w[0]); b = round_(b, w[1]); c = round_(c, w[2]); d = round_(d, w[3]);
    }
    void add(const void* data, size_t n) {
        const uint8_t* p = (const uint8_t*)data;
        len += n;
        if (ntail) {
            const size_t k = std::min(n, 32 - ntail);
            memcpy(tail + ntail, p, k);
            ntail += k; p += k; n -= k;
            if (ntail < 32) return;
            block(tail);
            ntail = 0;
        }
        for (; n >= 32; p += 32, n -= 32) block(p);
        memcpy(tail, p, n);
        ntail = n;
    }
    void add_u64(uint64_t v) { add(&v, sizeof v); }
    uint64_t done() {
        memset(tail + ntail, 0, 32 - ntail);
        if (ntail) block(tail);
        uint64_t h = rotl(a, 1) + rotl(b, 7) + rotl(c, 12) + rotl(d, 18) + len;
        h ^= h >> 33; h *= P2; h ^= h >> 29; h *= P3; h ^= h >> 32;
        return h;
    }
};
uint64_t digest_of(const std::string& s) { Digest d; d.add(s.data(), s.size()); return d.done(); }

// A packet being written. Anything that does not fit (a string longer than kMaxText, or more
// than kMaxPacket in all, with the tag) sets `overflow`, and send() refuses the packet: nothing
// goes out cut.
struct Writer {
    uint8_t buf[kMaxPacket - kTag];
    size_t n = 0;
    bool overflow = false;
    explicit Writer(Type t) { u32(kMagic); u8(t); }
    void u8(uint8_t v) { if (n < sizeof buf) buf[n++] = v; else overflow = true; }
    void u16(uint16_t v) { u8((uint8_t)v); u8((uint8_t)(v >> 8)); }
    void u32(uint32_t v) { u16((uint16_t)v); u16((uint16_t)(v >> 16)); }
    void u64(uint64_t v) { u32((uint32_t)v); u32((uint32_t)(v >> 32)); }
    void bytes(const void* p, size_t k) {
        if (k > sizeof buf - n) { overflow = true; k = sizeof buf - n; }
        memcpy(buf + n, p, k);
        n += k;
    }
    void str(const std::string& s) {
        if (s.size() > kMaxText) overflow = true;
        const uint16_t k = (uint16_t)std::min(s.size(), kMaxText);
        u16(k);
        bytes(s.data(), k);
    }
    void pad(const PadState& p) {
        u8(p.connected ? 1 : 0); u16(p.buttons);
        u8(p.stick_x); u8(p.stick_y); u8(p.cstick_x); u8(p.cstick_y); u8(p.trig_l); u8(p.trig_r);
    }
};
// Every read is checked against the packet's length: past the end, `ok` turns false and the
// read gives 0. A string longer than kMaxText fails the same way.
struct Reader {
    const uint8_t* p;
    size_t n, i = 0;
    bool ok = true;
    Reader(const uint8_t* p_, size_t n_) : p(p_), n(n_) {}
    bool need(size_t k) { if (!ok || k > n - i) ok = false; return ok; }
    uint8_t u8() { return need(1) ? p[i++] : 0; }
    uint16_t u16() { const uint16_t lo = u8(); return (uint16_t)(lo | (u8() << 8)); }
    uint32_t u32() { const uint32_t lo = u16(); return lo | ((uint32_t)u16() << 16); }
    uint64_t u64() { const uint64_t lo = u32(); return lo | ((uint64_t)u32() << 32); }
    const uint8_t* bytes(size_t k) { if (!need(k)) return nullptr; const uint8_t* q = p + i; i += k; return q; }
    template <size_t N> bool take(std::array<uint8_t, N>& out) {
        const uint8_t* q = bytes(N);
        if (q) memcpy(out.data(), q, N);
        return q != nullptr;
    }
    std::string str() {
        const uint16_t k = u16();
        if (k > kMaxText) { ok = false; return std::string(); }
        const uint8_t* q = bytes(k);
        return q ? std::string((const char*)q, k) : std::string();
    }
    PadState pad() {
        PadState s;
        s.connected = u8() != 0; s.buttons = u16();
        s.stick_x = u8(); s.stick_y = u8(); s.cstick_x = u8(); s.cstick_y = u8(); s.trig_l = u8(); s.trig_r = u8();
        // Whatever the other side sends, the channel is plugged in and holds only real buttons.
        s.connected = true;
        s.buttons &= kPadButtons;
        return s;
    }
};

// Text from the other side, made safe to print: printable ASCII only, and not too long.
std::string printable(const std::string& s, size_t max = 300) {
    std::string o;
    for (char c : s) {
        if (o.size() >= max) { o += "..."; break; }
        o += (c >= 0x20 && c < 0x7F) ? c : '?';
    }
    return o;
}

// ---- addresses: IPv4, or IPv6 on an online socket ----
struct Addr {
    sockaddr_storage ss{};
    socklen_t len = 0;
};
bool same_addr(const Addr& a, const Addr& b) {
    if (a.ss.ss_family != b.ss.ss_family) return false;
    if (a.ss.ss_family == AF_INET) {
        const auto &x = (const sockaddr_in&)a.ss, &y = (const sockaddr_in&)b.ss;
        return x.sin_port == y.sin_port && x.sin_addr.s_addr == y.sin_addr.s_addr;
    }
    if (a.ss.ss_family == AF_INET6) {
        const auto &x = (const sockaddr_in6&)a.ss, &y = (const sockaddr_in6&)b.ss;
        return x.sin6_port == y.sin6_port && !memcmp(&x.sin6_addr, &y.sin6_addr, sizeof x.sin6_addr);
    }
    return false;
}
// "1.2.3.4:5" or "[2001:db8::1]:5"; an IPv4 address seen on a dual-stack socket as IPv4.
std::string addr_text(const Addr& a) {
    char host[INET6_ADDRSTRLEN] = "?";
    unsigned port = 0;
    if (a.ss.ss_family == AF_INET) {
        const auto& x = (const sockaddr_in&)a.ss;
        inet_ntop(AF_INET, &x.sin_addr, host, sizeof host);
        port = ntohs(x.sin_port);
    } else if (a.ss.ss_family == AF_INET6) {
        const auto& x = (const sockaddr_in6&)a.ss;
        inet_ntop(AF_INET6, &x.sin6_addr, host, sizeof host);
        port = ntohs(x.sin6_port);
        if (!strncmp(host, "::ffff:", 7) && strchr(host + 7, '.')) return std::string(host + 7) + ":" + std::to_string(port);
        return "[" + std::string(host) + "]:" + std::to_string(port);
    }
    return std::string(host) + ":" + std::to_string(port);
}
bool addr_is_loopback(const Addr& a) {
    if (a.ss.ss_family == AF_INET) return (ntohl(((const sockaddr_in&)a.ss).sin_addr.s_addr) >> 24) == 127;
    if (a.ss.ss_family == AF_INET6) {
        const uint8_t* b = ((const sockaddr_in6&)a.ss).sin6_addr.s6_addr;
        static const uint8_t lo[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
        static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
        return !memcmp(b, lo, 16) || (!memcmp(b, mapped, 12) && b[12] == 127);
    }
    return false;
}

// "<host>:<port>" or "[<IPv6>]:<port>", by name or number. An IPv4 answer comes first.
bool resolve(const std::string& spec, Addr& out, std::string& why) {
    std::string host, port;
    if (!spec.empty() && spec[0] == '[') {
        const size_t close = spec.find(']');
        if (close == std::string::npos || close + 1 >= spec.size() || spec[close + 1] != ':') { why = "expected [<IPv6>]:<port>"; return false; }
        host = spec.substr(1, close - 1);
        port = spec.substr(close + 2);
    } else {
        const size_t colon = spec.rfind(':');
        if (colon == std::string::npos) { why = "expected <address>:<port>"; return false; }
        host = spec.substr(0, colon);
        port = spec.substr(colon + 1);
        if (host.find(':') != std::string::npos) { why = "an IPv6 address goes in brackets: [<IPv6>]:<port>"; return false; }
    }
    const int p = atoi(port.c_str());
    if (host.empty() || p <= 0 || p > 65535 || port.find_first_not_of("0123456789") != std::string::npos) { why = "expected a port from 1 to 65535"; return false; }
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) { why = "cannot find the address of " + host; return false; }
    const addrinfo* pick = nullptr;
    for (const addrinfo* r = res; r; r = r->ai_next)
        if (r->ai_family == AF_INET) { pick = r; break; }
    if (!pick)
        for (const addrinfo* r = res; r; r = r->ai_next)
            if (r->ai_family == AF_INET6) { pick = r; break; }
    if (pick && pick->ai_addrlen <= sizeof out.ss) {
        memset(&out, 0, sizeof out);
        memcpy(&out.ss, pick->ai_addr, pick->ai_addrlen);
        out.len = (socklen_t)pick->ai_addrlen;
    }
    freeaddrinfo(res);
    if (!pick) { why = "no IPv4 or IPv6 address for " + host; return false; }
    return true;
}

// ---- join codes ----
// A join code is the host's IPv4 address and port and the session's secret, in a form that is
// easy to read out and type: PREFIX-XXXX-XXXX-XXXX-XXXX-XXXX. Nothing is looked up to make or read
// it. Whoever has the code can join, and has the host's address: it is for player 2 alone.
//
// The digits are base 31 with no characters that look alike (no 0, O, 1, I or L). With the
// usual port (kCodePort) the code holds the address in 7 digits, then the secret in
// kSecretDigits and a check character: 20 characters. With another port the address and the
// port take 10 digits: 23 characters. The check character makes a weighted sum of all the
// characters come out right, modulo 31. Since 31 has no divisors but 1 and itself, and the
// weights 1..23 differ, one wrong character or two neighbours swapped never pass.
//
// A host reached by name or by IPv6 has no code. Then player 2 joins <address>:<port>/<key>,
// where the key is the secret with a check character of its own: XXXX-XXXX-XXXX-X.
#ifndef GCN_NETPLAY_CODE_PREFIX
#define GCN_NETPLAY_CODE_PREFIX "GC"
#endif
constexpr char kCodeDigits[] = "23456789ABCDEFGHJKMNPQRSTUVWXYZ";
constexpr uint64_t kCodeBase = 31;
constexpr uint16_t kCodePort = 7000;
// The check character c makes 1*d[0] + 2*d[1] + ... + n*d[n-1] + (n+1)*c equal n, modulo 31.
uint64_t code_check(const uint8_t* d, size_t n) {
    uint64_t sum = 0;
    for (size_t i = 0; i < n; i++) sum += (i + 1) * d[i];
    const uint64_t want = (n + kCodeBase * 64 - sum % kCodeBase) % kCodeBase;  // (n+1)*c must be this
    for (uint64_t c = 0; c < kCodeBase; c++)
        if ((n + 1) * c % kCodeBase == want) return c;
    return 0;
}
using Digits = std::vector<uint8_t>;
// Digits as text, with their check character, in groups of four after the prefix (if any).
std::string digits_text(const Digits& d, const std::string& prefix) {
    std::string chars, out = prefix;
    for (uint8_t v : d) chars += kCodeDigits[v];
    chars += kCodeDigits[code_check(d.data(), d.size())];
    for (size_t i = 0; i < chars.size(); i++) {
        if (i % 4 == 0 && !out.empty()) out += '-';
        out += chars[i];
    }
    return out;
}
// Text back to digits, the check character taken off; false with the reason for a typo. `what`
// names it in the reason, `lengths` are the lengths it may have with its check character.
bool read_digits(const std::string& text, const std::string& prefix, const char* what,
                 std::initializer_list<size_t> lengths, const std::string& expected, Digits& d, std::string& why) {
    std::string c;
    for (char ch : text) {
        if (ch == '-' || ch == ' ') continue;
        c += (char)toupper((unsigned char)ch);
    }
    auto fits = [&](size_t n) { return std::find(lengths.begin(), lengths.end(), n) != lengths.end(); };
    if (!prefix.empty() && c.size() > prefix.size() && c.compare(0, prefix.size(), prefix) == 0 && fits(c.size() - prefix.size()))
        c.erase(0, prefix.size());
    for (char ch : c)
        if (!ch || !strchr(kCodeDigits, ch)) {
            const bool alike = ch && strchr("0O1IL", ch) != nullptr;
            why = std::string("the ") + what + " has '" + (ch >= 0x20 && ch < 0x7F ? ch : '?') + "', which " +
                  (alike ? "is never used (there is no 0, O, 1, I or L)" : "cannot be part of it") +
                  ". Check the " + what + " with the host.";
            return false;
        }
    if (!fits(c.size())) {
        why = std::string("the ") + what + " has " + std::to_string(c.size()) + " characters; it should look like " + expected +
              ". Check the " + what + " with the host.";
        return false;
    }
    d.clear();
    for (char ch : c) d.push_back((uint8_t)(strchr(kCodeDigits, ch) - kCodeDigits));
    const uint8_t check = d.back();
    d.pop_back();
    if (check != code_check(d.data(), d.size())) {
        why = std::string("the ") + what + " has a typo (its check character does not match). Check the " + what + " with the host.";
        return false;
    }
    return true;
}

// The code for an IPv4 address (in network order), a port and a secret.
std::string make_code(const in_addr& ip, uint16_t port, const Digits& secret) {
    uint64_t v = ntohl(ip.s_addr);
    const size_t n = port == kCodePort ? 7 : 10;
    if (port != kCodePort) v = (v << 16) | port;
    Digits d(n);
    for (size_t i = n; i-- > 0;) { d[i] = (uint8_t)(v % kCodeBase); v /= kCodeBase; }
    d.insert(d.end(), secret.begin(), secret.end());
    return digits_text(d, GCN_NETPLAY_CODE_PREFIX);
}
std::string make_key(const Digits& secret) { return digits_text(secret, ""); }
Digits new_secret() {
    Digits d;
    while (d.size() < kSecretDigits) {
        uint8_t b;
        netplay_auth::random_bytes(&b, 1);
        if (b < 248) d.push_back(b % 31);  // 248 = 8 * 31: every digit as likely
    }
    return d;
}
// Whether `text` is meant as a code: it has no ':' (an address always has a port).
bool looks_like_code(const std::string& text) { return text.find(':') == std::string::npos; }
// A code back to "<IPv4>:<port>" and the secret; false with the reason for a code with a typo.
bool read_code(const std::string& text, std::string& hostport, Digits& secret, std::string& why) {
    Digits d;
    if (!read_digits(text, GCN_NETPLAY_CODE_PREFIX, "code", {8 + kSecretDigits, 11 + kSecretDigits},
                     GCN_NETPLAY_CODE_PREFIX "-ABCD-EFGH-JKMN-PQRS-TUVW", d, why)) return false;
    const size_t n = d.size() - kSecretDigits;
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) v = v * kCodeBase + d[i];
    uint64_t ip = v;
    uint16_t port = kCodePort;
    if (n == 10) { ip = v >> 16; port = (uint16_t)(v & 0xFFFF); }
    if (ip > 0xFFFFFFFFull || port == 0) { why = "the code holds no valid address. Check the code with the host."; return false; }
    char buf[32];
    snprintf(buf, sizeof buf, "%u.%u.%u.%u:%u", (unsigned)(ip >> 24), (unsigned)(ip >> 16) & 255,
             (unsigned)(ip >> 8) & 255, (unsigned)ip & 255, port);
    hostport = buf;
    secret.assign(d.begin() + (ptrdiff_t)n, d.end());
    return true;
}
bool read_key(const std::string& text, Digits& secret, std::string& why) {
    return read_digits(text, "", "key", {kSecretDigits + 1}, "ABCD-EFGH-JKMN-P", secret, why);
}

// ---- configuration (the command line) ----
bool g_wanted, g_host;
int g_port;
std::string g_join;          // address:port[/key], or a join code
bool g_key_wanted;           // --netplay-key: a secret on a loopback host too
std::string g_key;           // --netplay-key=<key>: this one (loopback only: a test)
std::string g_public;        // --netplay-public: the host's public IPv4 address, for the code
bool g_code_test;            // --netplay-code-test
int g_delay = 2;
bool g_delay_given;          // --netplay-delay: the host's choice, not one from the ping
// The local address the socket is bound to. Loopback unless the player asks for the network:
// a socket bound to every address is a listening program to the OS firewall, which on Windows
// asks the user (a "Windows Security Alert" window, once for each new program path).
std::string g_bind;          // --netplay-bind; empty: 127.0.0.1, or every address with --netplay-online
bool g_online;               // --netplay-online
bool g_portmap = true;       // --netplay-no-portmap turns the router mapping off
int g_local_port;            // 0 to 3: the local controller port this player's pad comes from
std::atomic<bool> g_active{false};
uint64_t g_fuzz_packets;     // --netplay-fuzz
uint32_t g_fuzz_seed = 1;
int g_portmap_test;          // --netplay-portmap-test
int g_portmap_hold;          // its seconds
uint64_t g_portmap_fuzz;     // --netplay-portmap-fuzz
bool g_squat_test;           // --netplay-squat-test
std::string g_digest_image;  // --netplay-disc-digest

struct Check { const char* name; std::string (*value)(); };
// A game's static initializers may add checks before this file's statics exist.
std::vector<Check>& checks() { static auto* v = new std::vector<Check>; return *v; }

// ---- the session ----
sock_t g_sock = kNoSock;
Addr g_peer;
bool g_have_peer;
long long g_epoch;
void (*g_host_setup)(const std::string& card);  // set_host_setup
std::string g_host_settings;
bool g_fuzz;                 // the fuzz test: nothing is sent, a stop is an exception
bool g_quiet;                // the fuzz test: nothing is printed

std::string g_private_host;           // joiner: the host's name as the player typed it, kept out of the log
bool g_screens;                       // the frontend shows screens: started from the menu
bool g_loopback_test;                 // GCN_NETPLAY_LOOPBACK: "online", but only on 127.0.0.1

std::mutex g_m;
std::condition_variable g_cv;

// The secret and the keys from it ("the secret" above).
Digits g_secret;                      // empty: none
using Nonce = std::array<uint8_t, kNonce>;
using Tag = std::array<uint8_t, kTag>;
Nonce g_salt, g_nonce_joiner, g_nonce_host;
netplay_auth::Hash g_key_k;           // K
bool g_key_ready;                     // joiner: K is made, with the salt of the last challenge
netplay_auth::Hash g_cookie_key;      // host: random
bool g_challenged, g_challenge_wants_code;  // joiner: the challenge came
Tag g_cookie;                         // joiner: from the challenge
bool g_keyed;                         // the session's keys are there
netplay_auth::Hash g_session_key;     // what they come from
netplay_auth::Hmac g_tx{netplay_auth::Hash{}}, g_rx{netplay_auth::Hash{}};  // keyed; copied for each packet
struct Wrong { int n = 0; Clock::time_point until{}, at{}; Tag last{}; };
std::map<std::array<uint8_t, 16>, Wrong> g_wrong;  // host: the addresses that sent a wrong code
uint64_t g_wrong_in_all;

// Handshake state.
uint64_t g_disc_digest;
std::string g_reject;                 // the host's refusal, on the joiner, in this side's words
std::string g_turned_away;            // host: why the last one that tried to join did not, for the screen
bool g_welcomed;                      // joiner: the session arrived; host: it was sent
std::string g_peer_label, g_peer_toolchain;
bool g_joined, g_ready;               // joiner: it took the welcome; host: the joiner said so
bool g_pinged;                        // joiner: the host measures the round trip, so it has the READY
bool g_left;                          // host: the joiner said goodbye before the start
Clock::time_point g_peer_alive_at;    // host: when the welcome went
struct Ban { Addr addr; Clock::time_point until; };
constexpr int kBans = 8;
Ban g_bans[kBans];                    // host: addresses dropped in the handshake, ignored for a while
int g_ban_next;
Clock::time_point g_welcome_resent;
std::vector<uint8_t> g_welcome_pkt;   // host: kept, sent again on a repeated hello
Clock::time_point g_ping_sent[64];    // host: when each PING went
bool g_ping_answered[64];
std::vector<double> g_rtts;           // host: the round trips measured, ms
bool g_started, g_start_acked;        // joiner: START arrived; host: the joiner confirmed it
double g_handshake_rtt_ms = -1;       // the round trip measured in the handshake
bool g_have_peer_boot, g_have_own_boot;
uint64_t g_peer_boot[2], g_own_boot[2];
bool g_lockstep;                      // connect() is done: inputs count from here

// Lockstep state. Ticks count from 1; ticks up to the delay are neutral on both sides.
// One tick's input, and how far the sender's guest clock was behind its host clock (ms,
// 0..kMaxLagMs) when it made it: see shared_jump.
struct Slot { uint32_t tick = 0; PadState pad; uint8_t lag_ms = 0; };
constexpr uint8_t kMaxLagMs = 100;
Slot g_local[kRing], g_remote[kRing];
std::atomic<uint32_t> g_tick{0}; // SI ticks so far (the guest thread counts them)
uint32_t g_local_last;        // the last tick of local input made
uint32_t g_remote_contig;     // every remote tick up to here is in
uint32_t g_peer_ack;          // the other side has every local tick up to here
PadState g_latched[4];        // guest thread

// The pause: each side's own (the menu, or the test switch), told to the other in every INPUT
// packet.
std::atomic<bool> g_menu_paused{false}, g_test_paused{false}, g_remote_paused{false};
bool local_paused() { return g_menu_paused || g_test_paused; }
std::atomic<bool> g_waiting{false};   // the guest thread waits for the other player now
Clock::time_point g_wait_since;
Clock::time_point g_active_since;
std::atomic<int64_t> g_paused_us{0};  // the time either side's pause was on
std::atomic<uint32_t> g_frame{0}, g_first_frame{0};  // the last submitted frame, and the session's first

// The live round trip: each INPUT carries the sender's clock and an echo of the other's.
uint32_t g_peer_ms;                   // the newest sender clock seen from the other side
Clock::time_point g_peer_ms_at;       // when it came
std::atomic<double> g_rtt_ms{-1};     // smoothed

// State hashes.
struct HashReport { uint32_t frame = 0; uint64_t all = 0, checks = 0; uint32_t blocks[kBlocks] = {}; bool valid = false; };
HashReport g_own[kHashRing], g_theirs[kHashRing], g_latest_own;
uint32_t g_hash_every = kTicksPerHash;
std::atomic<uint32_t> g_compared{0};  // hash frames compared so far

// The network simulation: GCN_NETPLAY_DROP and GCN_NETPLAY_LAG.
double g_drop;                // a share, 0 to 1
int g_lag_ms, g_jitter_ms;
std::mt19937 g_rng{std::random_device{}()};
struct Delayed { Clock::time_point due; std::vector<uint8_t> data; };
std::deque<Delayed> g_delayed;
std::mutex g_send_m;

// Every INPUT has a number, so each side knows how many of the other's never came.
std::atomic<uint32_t> g_input_seq{0}, g_input_seq_in{0}, g_inputs_in{0};
double lost_share() {
    const uint32_t sent = g_input_seq_in, got = g_inputs_in;
    return sent > got ? (double)(sent - got) / sent : 0.0;
}

// Counters, for the summary at the end.
// The summary reads these from any thread (a stop), so they are atomic.
std::atomic<uint64_t> g_shared_jumps{0}, g_shared_jump_ms_total{0};  // see shared_jump
std::atomic<uint64_t> g_sent{0}, g_dropped{0}, g_received{0}, g_bad{0}, g_waits{0}, g_wait_us{0}, g_max_wait_us{0};
Clock::time_point g_last_heard = Clock::now();
const Clock::time_point g_t0 = Clock::now();

std::atomic<bool> g_net_run{false};
std::atomic<bool> g_net_alive{false};  // net_thread may still use the socket
std::thread::id g_net_thread;
std::mutex g_sock_m;                   // sending, and closing the socket

// What a log may say of an address: where it is, not what it is.
const char* addr_kind(const Addr& a) {
    if (addr_is_loopback(a)) return "this PC";
    const std::string text = addr_text(a);
    if (text[0] == '[') return text.rfind("[fe80:", 0) == 0 || text.rfind("[fd", 0) == 0 || text.rfind("[fc", 0) == 0
                                   ? "the home network" : "the internet (IPv6)";
    return portmap::is_private_ipv4(text.substr(0, text.rfind(':'))) ? "the home network" : "the internet (IPv4)";
}

// Everything netplay prints goes through here, and into the log file that a player may paste into a
// bug report. So no address and no code gets there, whoever's it is (redact).
void say(const char* fmt, ...) GCN_PRINTF_FMT(1, 2);
void say(const char* fmt, ...) {
    if (g_quiet) return;
    char b[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    fputs(redact(b).c_str(), stderr);
}
// What the player at the command line needs with its address or code: the code to give away, say.
// A session with screens shows it there and prints nothing. A test on this PC alone prints it,
// unless GCN_NETPLAY_PRIVATE_LOG is set.
void say_private(const char* fmt, ...) GCN_PRINTF_FMT(1, 2);
void say_private(const char* fmt, ...) {
    static const bool show = g_loopback_test && !getenv("GCN_NETPLAY_PRIVATE_LOG");
    if (g_quiet || (g_screens && !show)) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

// Milliseconds since start, never 0 (0 means "none" in a packet).
uint32_t now_ms() { return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - g_t0).count() | 1u; }

// The squatting test (--netplay-squat-test) collects what would be sent here.
struct Sent { Addr to; std::vector<uint8_t> data; };
std::vector<Sent>* g_sink;

void raw_send_to(const Addr& to, const uint8_t* p, size_t n) {
    if (g_sink) { g_sink->push_back(Sent{to, std::vector<uint8_t>(p, p + n)}); return; }
    if (g_fuzz) return;
    std::lock_guard<std::mutex> lk(g_sock_m);
    if (g_sock == kNoSock) return;
    sendto(g_sock, (const char*)p, (int)n, 0, (const sockaddr*)&to.ss, to.len);
}
void raw_send(const uint8_t* p, size_t n) {
    if (g_have_peer) raw_send_to(g_peer, p, n);
}

// Whether a packet of this type ends in a tag under the session's key. The others belong to the
// steps before it; a proof has a tag of its own.
bool is_sealed(uint8_t type) { return type != HELLO && type != CHALLENGE && type != PROOF && type != REJECT; }
Tag tag_of(netplay_auth::Hmac keyed, const uint8_t* p, size_t n) {
    keyed.add(p, n);
    const netplay_auth::Hash h = keyed.done();
    Tag t;
    memcpy(t.data(), h.data(), t.size());
    return t;
}
// The packet as it goes out, with its tag when its type has one. g_send_m held (the keys).
std::vector<uint8_t> sealed(const Writer& w) {
    if (w.overflow && !g_fuzz)
        fatal("netplay: a packet of type %d does not fit in %zu bytes (a text in it is too long)", w.buf[4], kMaxPacket);
    std::vector<uint8_t> v(w.buf, w.buf + w.n);
    if (is_sealed(w.buf[4])) {
        const Tag t = tag_of(g_tx, v.data(), v.size());
        v.insert(v.end(), t.begin(), t.end());
    }
    return v;
}
// `times` copies at once, past the simulated network: a last word before a stop.
void send_now(const Writer& w, int times) {
    std::lock_guard<std::mutex> lk(g_send_m);
    const std::vector<uint8_t> v = sealed(w);
    for (int i = 0; i < times; i++) raw_send(v.data(), v.size());
}

// Every packet of the session goes out through here, where the simulated network drops or holds it.
void send_bytes(std::vector<uint8_t> v);
void send(const Writer& w) {
    if (w.overflow && g_fuzz) return;
    std::lock_guard<std::mutex> lk(g_send_m);
    send_bytes(sealed(w));
}
void send_bytes(std::vector<uint8_t> v) {
    g_sent++;
    if (g_drop > 0 && std::uniform_real_distribution<double>(0, 1)(g_rng) < g_drop) {
        g_dropped++;
        return;
    }
    if (g_lag_ms > 0 || g_jitter_ms > 0) {
        int ms = g_lag_ms;
        if (g_jitter_ms > 0) ms += std::uniform_int_distribution<int>(0, g_jitter_ms)(g_rng);
        Delayed d{Clock::now() + std::chrono::milliseconds(ms), std::move(v)};
        // Packets may overtake each other under jitter, as on a real network.
        auto it = std::upper_bound(g_delayed.begin(), g_delayed.end(), d.due,
                                   [](Clock::time_point t, const Delayed& e) { return t < e.due; });
        g_delayed.insert(it, std::move(d));
        return;
    }
    raw_send(v.data(), v.size());
}

void flush_delayed() {
    std::lock_guard<std::mutex> lk(g_send_m);
    const auto now = Clock::now();
    while (!g_delayed.empty() && g_delayed.front().due <= now) {
        raw_send(g_delayed.front().data.data(), g_delayed.front().data.size());
        g_delayed.pop_front();
    }
}

// ---- versions and refusals, in words ----
// GCN_NETPLAY_TEST_VERSION and GCN_NETPLAY_TEST_PROTOCOL, with GCN_NETPLAY_LOOPBACK: this side says that
// it is another version, for a test of the refusals with one build.
const char* test_variable(const char* name) {
    const char* e = getenv("GCN_NETPLAY_LOOPBACK") ? getenv(name) : nullptr;
    return e && *e ? e : nullptr;
}
uint32_t own_protocol() {
    static const uint32_t v = [] {
        const char* e = test_variable("GCN_NETPLAY_TEST_PROTOCOL");
        return e ? (uint32_t)strtoul(e, nullptr, 10) : kProtocol;
    }();
    return v;
}
std::string own_build_id() {
    const char* e = test_variable("GCN_NETPLAY_TEST_VERSION");
    return e ? std::string("test ") + e : std::string(GCN_BUILD_ID);
}

// A version's name from the other side, to show in quotes: letters, digits and the few signs that names of
// versions have. A dot stands only between digits, and there are two in a row at most, so no web
// address and no IP address passes. Anything else is "unknown".
std::string shown_label(const std::string& s) {
    if (s.empty() || s.size() > 80) return "unknown";
    int dots = 0;
    for (size_t i = 0; i < s.size(); i++) {
        const char c = s[i];
        const bool digit = c >= '0' && c <= '9';
        if (c == '.') {
            const bool between = i > 0 && i + 1 < s.size() && s[i - 1] >= '0' && s[i - 1] <= '9' && s[i + 1] >= '0' && s[i + 1] <= '9';
            if (!between || ++dots > 2) return "unknown";
        } else if (!digit) {
            dots = 0;
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c && strchr(" ()-_+,", c)))) return "unknown";
        }
    }
    return s;
}
// The numbers of a label "vX.Y.Z" or "vX.Y.Z (...)"; false for any other.
bool read_version(const std::string& s, std::array<int, 3>& v) {
    size_t i = 0;
    if (s.empty() || s[i++] != 'v') return false;
    for (int part = 0; part < 3; part++) {
        if (part && (i >= s.size() || s[i++] != '.')) return false;
        const size_t from = i;
        int n = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9' && i - from < 6) n = n * 10 + (s[i++] - '0');
        if (i == from || i - from > 5) return false;
        v[(size_t)part] = n;
    }
    return i == s.size() || s[i] == ' ';
}
std::string version_number(const std::array<int, 3>& v) {
    return "v" + std::to_string(v[0]) + "." + std::to_string(v[1]) + "." + std::to_string(v[2]);
}
// Plain pointers, zero before any static initializer runs, so a game's may set them.
const char *g_invite_version, *g_invite_where, *g_invite_needs, *g_update_help;
// What the player with the older version does, on this PC or on the friend's.
std::string update_step(bool here) {
    std::string help = g_update_help ? g_update_help : "Get the newest version.";
    if (here) return help;
    help[0] = (char)tolower((unsigned char)help[0]);
    return "Your friend must do this: " + help;
}
// Two versions that cannot play together: `mine` is this side's, `theirs` the other side's name for its own.
std::string versions_text(const std::string& mine, const std::string& theirs) {
    std::array<int, 3> a{}, b{};
    if (read_version(mine, a) && read_version(theirs, b) && a != b) {
        const bool older = a < b;
        return std::string(older ? "Your version is older" : "Your friend's version is older") + ": you have " + version_number(a) +
               ", and your friend has " + version_number(b) + ". " + update_step(older);
    }
    const std::string get = std::string("Get the same version on both PCs") + (g_invite_where ? std::string(" from ") + g_invite_where : "") + ".";
    if (mine == theirs)
        return "Your two versions have the same name, " + mine + ", but they are not the same program. " + get;
    return "Your versions differ. You have " + mine + ". Your friend's game gives this version: \"" + shown_label(theirs) +
           "\". Both players need exactly the same version. " + get;
}
std::string protocol_text(bool mine_older) {
    return std::string(mine_older ? "Your version is older than your friend's" : "Your friend's version is older than yours") +
           ", and the two cannot play together. " + update_step(mine_older);
}
// Joiner: a REJECT in words.
std::string reject_text(Refusal why, uint32_t host_protocol) {
    if (why == Refusal::Protocol && host_protocol != own_protocol()) return protocol_text(own_protocol() < host_protocol);
    if (why == Refusal::WrongCode)
        return "The code is not the one that your friend's game gives now. Each session has a new code. Ask your friend for the "
               "current one.";
    if (why == Refusal::TooManyTries)
        return "Your friend's game got too many wrong codes from your connection. Wait a minute, then try again with the current code.";
    return "Your friend's game refused, and this version does not know the reason.";
}
std::string shown_value(const std::string& v);
// What the two sides must share and do not, in words: the same on both. `check` is the check's place in
// checks(). Of a check each side shows its own value only.
std::string difference_text(Refusal why, size_t check, const std::string& their_label) {
    if (why == Refusal::Build) return versions_text(version_label(), their_label);
    if (why == Refusal::Disc)
        return "The two discs differ: another game, revision or region. Both players need the same disc.";
    if (why == Refusal::Shared) {
        std::string s = "A setting that both players must share differs";
        if (check < checks().size()) s += std::string(": ") + checks()[check].name + ". This PC has " + shown_value(checks()[check].value());
        return s + ".";
    }
    if (why == Refusal::Damaged) return "One of the two games could not read what the other one sent. Try again.";
    return "Your friend's game refused, and this version does not know the reason.";
}

std::string checks_text() {
    std::string s;
    for (const Check& c : checks()) s += std::string(c.name) + "=" + c.value() + "\n";
    return s;
}
uint64_t checks_digest() { return digest_of(checks_text()); }

// ---- what a frontend's screens show ----
std::string g_request;                // what the menu asked to start: see set_request
std::atomic<bool> g_cancel{false};
std::atomic<Step> g_step{Step::Idle};
int g_fail_code = 1;
std::mutex g_status_m;                // the texts below
std::string g_error, g_code_text, g_lan_code;
Reach g_reach;
End g_end;
std::atomic<bool> g_ended{false};
uint16_t g_outer_port;                // host: the port the code names

constexpr const char* kUnfinished = "the program stopped without an end (a crash?)";
void write_record(const std::string& how, bool played);

// "the host refused" -> "The host refused."
std::string sentence(std::string s) {
    if (s.empty()) return s;
    s[0] = (char)toupper((unsigned char)s[0]);
    if (!strchr(".!?", s.back())) s += '.';
    return s;
}
// Why connect() or check_boot() failed: printed, and kept for the frontend, in other words for a
// player at the menu (`player`) when the printed ones are about the command line. Returns false.
bool fail(const std::string& player, const char* fmt, ...) GCN_PRINTF_FMT(2, 3);
bool fail(const std::string& player, const char* fmt, ...) {
    char b[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    say("[netplay] %s\n", b);
    std::lock_guard<std::mutex> lk(g_status_m);
    g_error = sentence(player.empty() ? b : player);
    g_step = Step::Failed;
    if (!g_cancel) write_record("it did not start: " + g_error, false);
    return false;
}
bool cancelled() { return fail("", "cancelled"); }

// ---- the stops ----
struct FuzzStop { int code; };

void release_router() {
    if (!g_fuzz) portmap::remove();
}

// Ends the network's part of the session: from here this side sends and answers nothing, and the port
// is free. A host that failed or ended must not take a player any more. Not with g_m held, which
// net_thread may wait for.
void close_network() {
    if (g_fuzz) return;
    g_net_run = false;
    if (std::this_thread::get_id() == g_net_thread) g_net_alive = false;  // its caller never goes back to the loop
    for (int i = 0; i < 400 && g_net_alive; i++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::lock_guard<std::mutex> lk(g_sock_m);
    if (g_sock != kNoSock) close_sock(g_sock);
    g_sock = kNoSock;
}
// The same for a session that did not come to a match: the other player, if there is one, is told.
void end_session() {
    bool tell;
    {
        std::lock_guard<std::mutex> lk(g_m);
        tell = g_keyed && g_have_peer && g_net_run;
    }
    if (tell) send_now(Writer(BYE), 3);
    close_network();
    release_router();
}

// Ends the session: the program too, with this exit code, or with a frontend that shows screens
// only the match, whose end `e` it then shows. `holds_m`: the caller holds g_m, which is let go
// for the frontend, as this thread never goes on.
[[noreturn]] void stop(int code, const End& e = {}, bool holds_m = false) {
    if (g_fuzz) throw FuzzStop{code};
    if (!e.how.empty()) write_record(e.how, g_lockstep);
    if (g_screens && !e.text.empty()) {
        const bool playing = g_active.exchange(false);
        {
            std::lock_guard<std::mutex> lk(g_status_m);
            if (!g_ended) g_end = e;
            g_end.before_play = !playing;
        }
        g_ended = true;
        if (holds_m) g_m.unlock();
        close_network();
        release_router();
        fflush(stderr);
        for (;;) std::this_thread::sleep_for(std::chrono::hours(1));
    }
    release_router();
    input_log_end();
    fflush(stderr);
    plat_exit_now(code);
}

// The record of the last session, for a bug report (report.cpp): saves/netplay/last-session.txt.
// How it was and how it ended, with nothing that says who or where the players are.
// GCN_NETPLAY_RECORD names another file, for a test with two instances in one folder.
const std::string kRecord = getenv("GCN_NETPLAY_RECORD") ? getenv("GCN_NETPLAY_RECORD") : "saves/netplay/last-session.txt";
void write_record(const std::string& how, bool played) {
    if (g_fuzz || g_quiet) return;
    static std::mutex m;
    static bool done = false;
    std::lock_guard<std::mutex> lk(m);
    if (done) return;
    done = how != kUnfinished;
    std::string s = std::string("Version: ") + version_label() + "\n";
    s += "Player " + std::to_string(player() + 1) + (g_host ? " (host)\n" : " (joined)\n");
    char b[256];
    const char* chosen = !g_host ? "chosen by the host" : g_delay_given ? "set by hand" : "chosen from the ping";
    if (played) {
        snprintf(b, sizeof b, "Ping: %.0f ms at the start, %.0f ms at the end\nInput delay: %d ticks (%.0f ms), %s\n",
                 std::max(0.0, g_handshake_rtt_ms), std::max(0.0, g_rtt_ms.load()), g_delay, g_delay * 1000.0 / 120, chosen);
        s += b;
        const double all_s = std::chrono::duration<double>(Clock::now() - g_active_since).count();
        const double paused_s = g_paused_us / 1e6, play_s = std::max(0.001, all_s - paused_s);
        const uint32_t frames = g_first_frame ? g_frame - g_first_frame + 1 : 0;
        snprintf(b, sizeof b, "Lost packets: %.1f%% of the other player's %u\n", lost_share() * 100, g_input_seq_in.load());
        s += b;
        snprintf(b, sizeof b, "Time: %.0f s, %.0f s of it paused; %u frames, %.1f frames/s on average\n", all_s, paused_s,
                 frames, frames / play_s);
        s += b;
        snprintf(b, sizeof b, "Waits for the other player: %llu, %.0f ms in all, the longest %.0f ms\n",
                 (unsigned long long)g_waits.load(), g_wait_us / 1000.0, g_max_wait_us / 1000.0);
        s += b;
        snprintf(b, sizeof b, "State checks passed: %u\n", g_compared.load());
        s += b;
    }
    s += "How it ended: " + how + "\n";
    s = redact(s);
    if (FILE* f = fopen(kRecord.c_str(), "wb")) {
        fwrite(s.data(), 1, s.size(), f);
        fclose(f);
    }
}

void say_summary() {
    const uint64_t waits = g_waits.load();
    say("[netplay] %u ticks, %u state hashes compared and equal; %llu packets sent (%llu dropped by "
        "GCN_NETPLAY_DROP), %llu received (%llu ignored as damaged); waited for the other player %llu times, "
        "%.1f ms in all, %.1f ms at most; round trip %.1f ms; %llu shared clock jumps (%llu ms); %.1f%% of the "
        "other player's packets lost\n",
        g_tick.load(), g_compared.load(), (unsigned long long)g_sent.load(), (unsigned long long)g_dropped.load(),
        (unsigned long long)g_received.load(), (unsigned long long)g_bad.load(), (unsigned long long)waits,
        g_wait_us.load() / 1000.0, g_max_wait_us.load() / 1000.0, g_rtt_ms.load(),
        (unsigned long long)g_shared_jumps.load(), (unsigned long long)g_shared_jump_ms_total.load(), lost_share() * 100);
}

End desync_end(uint32_t frame) {
    return {true, "The two games were not the same any more at frame " + std::to_string(frame) + ", so the match stopped.",
            "This is a fault in this program, not in your connection. Please report it: play offline, then Help > Report "
            "a problem.", false, "desync at frame " + std::to_string(frame)};
}

// Two hash reports for one frame that differ. Called with g_m held.
[[noreturn]] void desync(const HashReport& a, const HashReport& b) {
    std::string where;
    char buf[96];
    int n = 0;
    for (int i = 0; i < kBlocks; i++) {
        if (a.blocks[i] == b.blocks[i]) continue;
        if (n++ < 12) {
            if (i < (int)(RAM_SIZE / 0x100000)) snprintf(buf, sizeof buf, " RAM %08X-%08X", 0x80000000u + i * 0x100000u, 0x80000000u + (i + 1) * 0x100000u - 1);
            else snprintf(buf, sizeof buf, " ARAM a:%06X-a:%06X", (i - RAM_SIZE / 0x100000) * 0x100000u, (i - RAM_SIZE / 0x100000 + 1) * 0x100000u - 1);
            where += buf;
        }
    }
    if (n > 12) { snprintf(buf, sizeof buf, " and %d more", n - 12); where += buf; }
    if (!n && a.checks != b.checks) where = " none: a checked value changed during the session (netplay::add_check)";
    else if (!n) where = " none: the locked cache or the virtual time";
    say("\n[netplay] desync at frame %u. The two instances' guest state differs; blocks that differ:%s\n"
        "[netplay] Both input logs replay the match: replay each with GCN_STATE_HASH=%u and compare the logs "
        "(gcn-recomp/tools/state_hash_diff.py), or with GCN_RAM_DUMP_AT=%u for the bytes.\n",
        a.frame, where.c_str(), g_hash_every, a.frame);
    Writer w(DESYNC);
    w.u32(a.frame);
    send_now(w, 5);
    say_summary();
    stop(kExitDesync, desync_end(a.frame), true);
}

// With g_m held: compare whatever both sides have for the same frame.
void compare_hashes() {
    for (const HashReport& t : g_theirs) {
        if (!t.valid) continue;
        for (HashReport& o : g_own) {
            if (!o.valid || o.frame != t.frame) continue;
            if (o.all != t.all || o.checks != t.checks) desync(o, t);
            o.valid = false;  // compared
            g_compared++;
        }
    }
}

// ---- packets ----
void send_input_locked(Writer& w) {
    const uint32_t first = g_peer_ack + 1;
    const uint32_t count = g_local_last >= first ? std::min<uint32_t>(g_local_last - first + 1, kMaxInputsPerPacket) : 0;
    w.u32(++g_input_seq);
    w.u32(first);
    w.u8((uint8_t)count);
    for (uint32_t t = first; t < first + count; t++) { w.pad(g_local[t % kRing].pad); w.u8(g_local[t % kRing].lag_ms); }
    w.u32(g_remote_contig);
    w.u8((local_paused() ? 1 : 0) | (g_latest_own.frame ? 2 : 0));
    w.u32(now_ms());
    w.u32(g_peer_ms);
    const auto held = g_peer_ms ? std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - g_peer_ms_at).count() : 0;
    w.u16((uint16_t)std::clamp<long long>(held, 0, 65535));
    if (g_latest_own.frame) {
        w.u32(g_latest_own.frame);
        w.u64(g_latest_own.all);
        w.u64(g_latest_own.checks);
        for (int i = 0; i < kBlocks; i++) w.u32(g_latest_own.blocks[i]);
    }
}
void send_input() {
    Writer w(INPUT);
    {
        std::lock_guard<std::mutex> lk(g_m);
        send_input_locked(w);
    }
    send(w);
}

// `have_yours` tells the other side it need not answer: an answer to every BOOT would bounce
// between the two for ever.
void send_boot(bool have_yours) {
    Writer w(BOOT);
    w.u64(g_own_boot[0]);
    w.u64(g_own_boot[1]);
    w.u8(have_yours ? 1 : 0);
    send(w);
}

bool banned(const Addr& a, Clock::time_point now) {
    for (const Ban& b : g_bans)
        if (b.until > now && same_addr(b.addr, a)) return true;
    return false;
}

// What the host has against a joiner that proved the secret, from its READY. `check` is the place of the
// check that differs, if one does, and `label` the joiner's name for its version. g_m held.
Refusal verify_ready(Reader& r, size_t& check, std::string& label);
void drop_joiner(const char* why, bool ban = true);

// ---- the steps before the session's keys ("the secret" above) ----
netplay_auth::Hash derive(const netplay_auth::Hash& from, const char* what, const Nonce* a = nullptr, const Nonce* b = nullptr) {
    netplay_auth::Hmac h(from);
    h.add(what);
    if (a) h.add(a->data(), a->size());
    if (b) h.add(b->data(), b->size());
    return h.done();
}
netplay_auth::Hash key_from_secret(const Digits& secret, const Nonce& salt) {
    std::string text;
    for (uint8_t d : secret) text += kCodeDigits[d];
    return netplay_auth::pbkdf2(text, salt.data(), salt.size(), kKeyRounds);
}
// The session's keys, from K and both nonces: this side's for what it sends, the other's for
// what it reads. g_m held.
void make_session_keys() {
    const netplay_auth::Hash s = derive(g_key_k, "netplay session", &g_nonce_joiner, &g_nonce_host);
    const netplay_auth::Hash host = derive(s, "from the host"), joiner = derive(s, "from the joiner");
    g_session_key = s;
    std::lock_guard<std::mutex> lk(g_send_m);
    g_tx = netplay_auth::Hmac(g_host ? host : joiner);
    g_rx = netplay_auth::Hmac(g_host ? joiner : host);
    g_keyed = true;
}
// A value both must share, as the joiner sends it: a digest under the session's key, which says to a
// listener not even whether it is the value of another session. g_m held.
uint64_t shared_digest(const std::string& name, const std::string& value) {
    netplay_auth::Hmac h(derive(g_session_key, "netplay what both share"));
    h.add(name.c_str());
    h.add(value.data(), value.size());
    const netplay_auth::Hash full = h.done();
    uint64_t v;
    memcpy(&v, full.data(), sizeof v);
    return v;
}
// The address of a sender as 16 bytes, IPv4 in its IPv6 form. Without its port: a stranger can
// have as many of those as they like. Of an IPv6 address the network's half, for the same reason.
std::array<uint8_t, 16> address_key(const Addr& a) {
    std::array<uint8_t, 16> k{};
    k[10] = k[11] = 0xFF;
    if (a.ss.ss_family == AF_INET) memcpy(&k[12], &((const sockaddr_in&)a.ss).sin_addr, 4);
    else if (a.ss.ss_family == AF_INET6) {
        const uint8_t* b = ((const sockaddr_in6&)a.ss).sin6_addr.s6_addr;
        static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
        if (!memcmp(b, mapped, 12)) memcpy(k.data(), b, 16);
        else { k.fill(0); memcpy(k.data(), b, 6); }  // a home gets a /48 at most
    }
    return k;
}
uint32_t cookie_time() { return now_ms() / (kCookieS * 1000u); }
Tag cookie_for(const Addr& a, const Nonce& nonce, uint32_t when) {
    netplay_auth::Hmac h(g_cookie_key);
    const std::string who = addr_text(a);  // with the port
    h.add(who.c_str());
    h.add(nonce.data(), nonce.size());
    uint8_t t[4];
    memcpy(t, &when, 4);
    h.add(t, 4);
    const netplay_auth::Hash full = h.done();
    Tag c;
    memcpy(c.data(), full.data(), c.size());
    return c;
}
void refuse(const Addr& to, const Nonce& nonce, Refusal why) {
    Writer w(REJECT);
    w.bytes(nonce.data(), nonce.size());
    w.u16(kRefusalMark);
    w.u8((uint8_t)why);
    w.u32(own_protocol());
    raw_send_to(to, w.buf, w.n);
}
// To a joiner of a protocol that knows only a text, and shows it.
void refuse_old(const Addr& to, const Nonce& nonce) {
    Writer w(REJECT);
    w.bytes(nonce.data(), nonce.size());
    w.str("your version is older than the host's, and the two cannot play together. " + update_step(true));
    raw_send_to(to, w.buf, w.n);
}

// Host: a hello gets a challenge, whatever else goes on, and the host keeps nothing for it.
void on_hello(Reader& r, const Addr& from) {
    const uint32_t proto = r.u32();
    Nonce nonce{};
    if (r.ok && proto != own_protocol()) {
        // A hello of any version starts with its protocol and has 16 bytes after it.
        if (!r.take(nonce)) return;
        if (proto <= kLastTextProtocol) refuse_old(from, nonce);
        else refuse(from, nonce, Refusal::Protocol);
        // It showed no code, so it may be anyone.
        const std::string note = "Somebody with another version tried to join. It may be your friend. " + protocol_text(own_protocol() < proto);
        if (g_turned_away != note) say("[netplay] a player on %s speaks protocol %u, this side %u\n", addr_kind(from), proto, own_protocol());
        g_turned_away = note;
        return;
    }
    if (!r.take(nonce)) { g_bad++; return; }
    const Tag c = cookie_for(from, nonce, cookie_time());
    Writer w(CHALLENGE);
    w.bytes(nonce.data(), nonce.size());
    w.bytes(g_salt.data(), g_salt.size());
    w.bytes(c.data(), c.size());
    w.u8(g_secret.empty() ? 0 : 1);
    raw_send_to(from, w.buf, w.n);
}

// Host: whether this address may try a code now. g_m held.
bool may_try(const Addr& from, Clock::time_point now) {
    const auto it = g_wrong.find(address_key(from));
    return it == g_wrong.end() || it->second.until <= now;
}
// `tag` is the proof's: a joiner sends its proof again until it has an answer, and the same proof
// again is no new guess.
void count_wrong(const Addr& from, const Tag& tag, Clock::time_point now) {
    const auto who = address_key(from);
    auto it = g_wrong.find(who);
    if (it != g_wrong.end() && it->second.last == tag) return;
    g_wrong_in_all++;
    if (it == g_wrong.end()) {
        if (g_wrong.size() >= kWrongMost) {
            // The oldest makes room, but never one whose wait still runs: it would try again at once.
            auto old = g_wrong.end();
            for (auto x = g_wrong.begin(); x != g_wrong.end(); ++x)
                if (x->second.until <= now && (old == g_wrong.end() || x->second.at < old->second.at)) old = x;
            if (old == g_wrong.end()) return;  // thousands wait: this one is refused, but not remembered
            g_wrong.erase(old);
        }
        it = g_wrong.emplace(who, Wrong{}).first;
    }
    Wrong& w = it->second;
    w.last = tag;
    w.at = now;
    if (++w.n % kWrongPerAddress == 0) w.until = now + std::chrono::seconds(kWrongWaitS);
    // A stranger must not fill the log.
    if (g_wrong_in_all <= 20 || g_wrong_in_all % 10000 == 0)
        say("[netplay] a player on %s tried a wrong code (%d from that address, %llu in all)\n", addr_kind(from), w.n,
            (unsigned long long)g_wrong_in_all);
}

// Host: a proof. Nothing of it is used before its cookie and its tag are right. g_m held.
void on_proof(const uint8_t* p, Reader& r, const Addr& from) {
    const auto now = Clock::now();
    const uint32_t proto = r.u32();
    Nonce nonce{};
    Tag cookie{};
    if (proto != own_protocol() || !r.take(nonce) || !r.take(cookie)) { g_bad++; return; }
    const uint32_t when = cookie_time();
    const Tag a = cookie_for(from, nonce, when), b = cookie_for(from, nonce, when - 1);
    // An old cookie, or a forged address: no answer. A joiner says hello again after a while.
    if (!netplay_auth::same(a.data(), cookie.data(), kTag) && !netplay_auth::same(b.data(), cookie.data(), kTag)) return;
    if (g_have_peer) {
        // The same proof again: the welcome was lost. Again, but not faster than every 100 ms.
        // Anyone else waits.
        if (!same_addr(from, g_peer) || nonce != g_nonce_joiner || g_welcome_pkt.empty() || g_ready) return;
        if (now - g_welcome_resent < std::chrono::milliseconds(100)) return;
        g_welcome_resent = now;
        raw_send(g_welcome_pkt.data(), g_welcome_pkt.size());
        return;
    }
    if (banned(from, now)) return;
    if (!may_try(from, now)) {
        refuse(from, nonce, Refusal::TooManyTries);
        return;
    }
    const Tag want = tag_of(netplay_auth::Hmac(derive(g_key_k, "netplay proof")), p, kHelloBytes - kTag);
    if (!netplay_auth::same(want.data(), p + kHelloBytes - kTag, kTag)) {
        Tag tag;
        memcpy(tag.data(), p + kHelloBytes - kTag, kTag);
        count_wrong(from, tag, now);
        refuse(from, nonce, Refusal::WrongCode);
        return;
    }
    // From here on it is somebody with the code. What it plays with, it says in its READY, once the
    // welcome has shown it that this is the host.
    g_peer = from;
    g_have_peer = true;
    g_nonce_joiner = nonce;
    netplay_auth::random_bytes(g_nonce_host.data(), g_nonce_host.size());
    make_session_keys();
    Writer w(WELCOME);
    w.bytes(g_nonce_host.data(), g_nonce_host.size());
    w.u64((uint64_t)g_epoch);
    w.str(g_host_settings);
    w.str(GCN_BUILD_LABEL);
    w.str(GCN_BUILD_TOOLCHAIN);
    {
        std::lock_guard<std::mutex> lk(g_send_m);
        g_welcome_pkt = sealed(w);
    }
    g_welcomed = true;
    g_peer_alive_at = now;
    g_last_heard = now;
    send(w);
    say("[netplay] a player with the code is on %s; sending the session\n", addr_kind(from));
}

// Joiner: the proof for this challenge, whole. Nothing in it says what this side plays with: whoever
// answers at the host's address may not be the host.
std::vector<uint8_t> make_proof(const Tag& cookie) {
    Writer w(PROOF);
    w.u32(own_protocol());
    w.bytes(g_nonce_joiner.data(), g_nonce_joiner.size());
    w.bytes(cookie.data(), cookie.size());
    while (w.n < sizeof w.buf) w.u8(0);
    const Tag t = tag_of(netplay_auth::Hmac(derive(g_key_k, "netplay proof")), w.buf, w.n);
    std::vector<uint8_t> v(w.buf, w.buf + w.n);
    v.insert(v.end(), t.begin(), t.end());
    return v;
}
// Joiner: what verify_ready compares, for a host that has shown the secret. g_m held.
Writer make_ready() {
    Writer w(READY);
    w.str(own_build_id());
    w.str(printable(version_label(), 200));
    w.str(printable(GCN_BUILD_TOOLCHAIN, 200));
    w.u64(shared_digest("the disc", std::to_string(g_disc_digest)));
    w.u8((uint8_t)std::min<size_t>(checks().size(), 255));
    for (const Check& c : checks()) {
        w.str(c.name);
        w.u64(shared_digest(c.name, c.value()));
    }
    return w;
}

// Joiner: the host's challenge. The proof is made by connect(), which has the time for the
// key's rounds. g_m held.
void on_challenge(Reader& r) {
    Nonce nonce{}, salt{};
    Tag cookie{};
    if (!r.take(nonce) || nonce != g_nonce_joiner || !r.take(salt) || !r.take(cookie)) return;
    const bool wants = r.u8() != 0;
    if (!r.ok || g_challenged || g_welcomed) return;
    if (salt != g_salt) g_key_ready = false;
    g_salt = salt;
    g_cookie = cookie;
    g_challenge_wants_code = wants;
    g_challenged = true;
    g_cv.notify_all();
}

// Host, before the session starts: forget the would-be player 2, ignore its address for kBanS (`ban`),
// and wait for another. g_m held.
void drop_joiner(const char* why, bool ban) {
    say("[netplay] dropped the player on %s: %s; waiting for player 2 again\n", addr_kind(g_peer), why);
    if (ban) g_bans[g_ban_next++ % kBans] = Ban{g_peer, Clock::now() + std::chrono::seconds(kBanS)};
    g_turned_away = std::string(ban ? "Your friend's game stopped answering" : "Your friend left") +
                    " before the match began. Your friend can try again with the same code.";
    g_have_peer = false;
    g_keyed = false;
    g_welcomed = g_ready = g_start_acked = g_left = false;
    g_welcome_pkt.clear();
    g_rtts.clear();
    for (auto& s : g_ping_sent) s = Clock::time_point{};
    for (bool& a : g_ping_answered) a = false;
}

// Host, in the handshake: the joiner must answer the welcome within kJoinQuietS, or it is dropped:
// its connection broke, and it may come back. g_m held.
void handshake_timers(Clock::time_point now) {
    if (!g_host || !g_welcomed || g_ready) return;
    if (now - g_peer_alive_at > std::chrono::seconds(kJoinQuietS)) drop_joiner("no answer to the welcome in 3 s");
}

// One packet from the network. Anything from anyone but the other player is ignored, and
// every field is checked before it is used: the other player may be anyone on the internet.
void on_packet(const uint8_t* p, size_t n, const Addr& from) {
    if (n > kMaxPacket) { g_bad++; return; }
    Reader r(p, n);
    if (r.u32() != kMagic || !r.ok) return;
    const Type type = (Type)r.u8();
    if (!r.ok) return;
    std::unique_lock<std::mutex> lk(g_m);
    // The host's answers to strangers.
    if (type == HELLO || type == PROOF) {
        if (!g_host || n != kHelloBytes || g_lockstep) return;
        g_received++;
        if (type == HELLO) { on_hello(r, from); return; }
        Reader body(p + 5, kHelloBytes - kTag - 5);
        on_proof(p, body, from);
        return;
    }
    if (!g_have_peer || !same_addr(from, g_peer)) return;  // not the other player
    if (is_sealed(type)) {
        // The tag, before anything else of the packet. The joiner has no key before the welcome,
        // whose nonce makes it.
        if (n < 5 + kTag) { g_bad++; return; }
        n -= kTag;
        r = Reader(p, n);
        r.bytes(5);
        if (type == WELCOME && !g_host && !g_welcomed && g_challenged) {
            // Without K made from the secret, the tag would prove nothing: anyone knows zeros.
            if (!g_key_ready) return;
            if (!r.take(g_nonce_host)) { g_bad++; return; }
            make_session_keys();
        }
        if (!g_keyed) return;
        const Tag want = tag_of(g_rx, p, n);
        if (!netplay_auth::same(want.data(), p + n, kTag)) { g_bad++; return; }
    }
    g_received++;
    g_last_heard = Clock::now();
    switch (type) {
    case CHALLENGE:
        if (!g_host) on_challenge(r);
        break;
    case REJECT: {
        Nonce nonce{};
        if (g_host || g_welcomed || !r.take(nonce) || nonce != g_nonce_joiner) return;
        const uint16_t mark = r.u16();
        if (mark != kRefusalMark) {  // the length of an older host's text, which this side does not show
            if (!r.ok || mark > kMaxText || !r.bytes(mark)) { g_bad++; return; }
            g_reject = protocol_text(false);
        } else {
            const Refusal why = (Refusal)r.u8();
            const uint32_t proto = r.u32();
            if (!r.ok) { g_bad++; return; }
            g_reject = reject_text(why, proto);
        }
        g_cv.notify_all();
        break;
    }
    case WELCOME: {
        if (g_host || g_welcomed || !g_challenged) return;
        const long long epoch = (long long)r.u64();
        std::string settings_text = r.str();
        std::string label = r.str(), toolchain = r.str();
        if (!r.ok) { g_bad++; return; }
        if (epoch < kEpochMin || epoch > kEpochMax) {
            g_reject = "Your friend's game sent a start time that cannot be right. Check the date and time on both PCs.";
            g_cv.notify_all();
            return;
        }
        g_epoch = epoch;
        // Only text: settings.cpp takes from it just the keys this build marks AffectsGuest,
        // each clamped to its range (apply_logged), and nothing else.
        g_host_settings = std::move(settings_text);
        g_peer_label = printable(label, 200);
        g_peer_toolchain = printable(toolchain, 200);
        g_welcomed = true;
        g_cv.notify_all();
        break;
    }
    case READY: {
        if (!g_host || !g_welcomed || g_lockstep) return;
        g_peer_alive_at = Clock::now();
        if (g_ready) return;
        size_t check = 0;
        std::string label;
        const Refusal why = verify_ready(r, check, label);
        if (why != Refusal::None) {
            Writer w(REFUSED);
            w.u8((uint8_t)why);
            w.u8((uint8_t)check);
            w.str(printable(version_label(), 200));
            send_now(w, 3);
            const std::string text = difference_text(why, check, label);
            say("[netplay] refused the player on %s: %s\n", addr_kind(from), text.c_str());
            drop_joiner("it cannot play with this host", false);  // it may come back with the difference mended
            g_turned_away = "Your friend tried to join, but the two games cannot play together. " + text +
                            " While you wait here, your friend can try again with the same code.";
            return;
        }
        g_turned_away.clear();
        say("[netplay] player 2 joined from %s\n", addr_kind(from));
        if (!g_peer_toolchain.empty() && g_peer_toolchain != GCN_BUILD_TOOLCHAIN)
            say("[netplay] note: player 2's build was made with %s, this one with %s. The source is the same, so "
                "the games should agree; a desync check stops the match if they do not.\n",
                g_peer_toolchain.c_str(), GCN_BUILD_TOOLCHAIN);
        g_ready = true;
        g_cv.notify_all();
        break;
    }
    case REFUSED: {
        if (g_host || !g_welcomed || g_started) return;
        const Refusal why = (Refusal)r.u8();
        const size_t check = r.u8();
        const std::string label = r.str();
        if (!r.ok) { g_bad++; return; }
        g_reject = difference_text(why, check, label);
        g_cv.notify_all();
        break;
    }
    case PING: {
        if (g_host || !g_joined) return;
        const uint32_t seq = r.u32();
        if (!r.ok) return;
        g_pinged = true;
        Writer w(PONG);
        w.u32(seq);
        send(w);
        break;
    }
    case PONG: {
        if (!g_host || !g_ready) return;
        const uint32_t seq = r.u32();
        if (!r.ok || seq >= 64 || g_ping_answered[seq] || g_ping_sent[seq] == Clock::time_point{}) return;
        g_ping_answered[seq] = true;
        g_rtts.push_back(std::chrono::duration<double, std::milli>(Clock::now() - g_ping_sent[seq]).count());
        g_cv.notify_all();
        break;
    }
    case START: {
        if (g_host || !g_joined) return;
        const int delay = r.u8();
        const uint32_t rtt_us = r.u32();
        if (!r.ok) return;
        if (!g_started) {
            g_delay = std::clamp(delay, 1, kMaxDelay);
            g_handshake_rtt_ms = std::min<uint32_t>(rtt_us, 10000000u) / 1000.0;
            g_started = true;
            g_cv.notify_all();
        }
        Writer w(START_ACK);
        send(w);
        break;
    }
    case START_ACK:
        if (!g_host || !g_ready) return;
        g_start_acked = true;
        g_cv.notify_all();
        break;
    case BOOT: {
        if (!g_lockstep) return;
        const uint64_t a = r.u64(), b = r.u64();
        const bool have_mine = r.u8() != 0;
        if (!r.ok) return;
        g_peer_boot[0] = a;
        g_peer_boot[1] = b;
        if (!have_mine && g_have_own_boot) send_boot(true);
        g_have_peer_boot = true;
        g_cv.notify_all();
        break;
    }
    case INPUT: {
        if (!g_lockstep) return;
        const uint32_t seq = r.u32();
        const uint32_t first = r.u32();
        const uint32_t count = r.u8();
        if (count > kMaxInputsPerPacket) { g_bad++; return; }
        PadState pads[kMaxInputsPerPacket];
        uint8_t lags[kMaxInputsPerPacket];
        for (uint32_t i = 0; i < count; i++) { pads[i] = r.pad(); lags[i] = std::min(r.u8(), kMaxLagMs); }
        const uint32_t ack = r.u32();
        const uint8_t flags = r.u8();
        const uint32_t sent_ms = r.u32(), echo_ms = r.u32();
        const uint16_t held = r.u16();
        HashReport h;
        if (flags & 2) {
            h.frame = r.u32();
            h.all = r.u64();
            h.checks = r.u64();
            for (int i = 0; i < kBlocks; i++) h.blocks[i] = r.u32();
        }
        if (!r.ok) { g_bad++; return; }  // nothing of a damaged packet is used
        g_inputs_in++;
        if (seq > g_input_seq_in && seq - g_input_seq_in < 10000000u) g_input_seq_in = seq;
        for (uint32_t i = 0; i < count; i++) {
            const uint32_t t = first + i;
            // Within the ring, and never so far ahead that it would take the slot of a tick
            // this side has yet to play.
            if (t > g_remote_contig && t - g_remote_contig <= (uint32_t)kRing - 8 && t - g_tick.load() < (uint32_t)kRing - 8)
                g_remote[t % kRing] = Slot{t, pads[i], lags[i]};
        }
        while (g_remote[(g_remote_contig + 1) % kRing].tick == g_remote_contig + 1) g_remote_contig++;
        if (ack > g_peer_ack && ack <= g_local_last) g_peer_ack = ack;
        // The pause and the clock only from a packet newer than the last: under jitter an
        // old one may arrive late.
        if (sent_ms && (int32_t)(sent_ms - g_peer_ms) > 0) {
            g_peer_ms = sent_ms;
            g_peer_ms_at = Clock::now();
            const bool paused = (flags & 1) != 0;
            if (paused != g_remote_paused)
                say(paused ? "[netplay] player %d paused the game\n" : "[netplay] player %d resumed the game\n", 2 - player());
            g_remote_paused = paused;
            if (echo_ms) {
                const double rtt = (double)(int32_t)(now_ms() - echo_ms) - held;
                const double old = g_rtt_ms.load();
                if (rtt >= 0 && rtt < 5000) g_rtt_ms = old < 0 ? rtt : old + (rtt - old) / 16;
            }
        }
        if (flags & 2) {
            h.valid = true;
            bool known = false;
            for (const HashReport& t : g_theirs) known |= t.valid && t.frame == h.frame;
            if (!known) {
                g_theirs[(h.frame / g_hash_every) % kHashRing] = h;
                compare_hashes();
            }
        }
        g_cv.notify_all();
        break;
    }
    case DESYNC: {
        if (!g_lockstep) return;
        const uint32_t frame = r.u32();
        lk.unlock();
        say("\n[netplay] the other player's instance found a desync at frame %u and stopped; stopping too\n", frame);
        say_summary();
        stop(kExitDesync, desync_end(frame));
    }
    case BYE:
        if (!g_welcomed) return;
        if (g_host && !g_lockstep) {  // before the start: another may join
            if (g_ready) g_left = true;  // for host_measure_and_start
            else drop_joiner("it left", false);
            g_cv.notify_all();
            return;
        }
        lk.unlock();
        say("\n[netplay] the other player left the session; stopping\n");
        say_summary();
        stop(0, {false, g_active ? "The other player left the match." : "The other player left before the match began.", "", false,
                 g_active ? "finished: the other player left" : "the other player left before the start"});
    default:
        g_bad++;
        break;
    }
}

void receive_all() {
    uint8_t buf[2048];
    for (;;) {
        Addr from;
        socklen_t fl = sizeof from.ss;
        const int n = (int)recvfrom(g_sock, (char*)buf, sizeof buf, 0, (sockaddr*)&from.ss, &fl);
        if (n < 0) {
#ifdef _WIN32
            // Too large for the buffer: Windows drops the rest and says so. Read on.
            if (WSAGetLastError() == WSAEMSGSIZE) { g_bad++; continue; }
#endif
            break;
        }
        from.len = fl;
        if (n > 0) on_packet(buf, (size_t)n, from);
    }
}

void net_thread() {
    g_net_thread = std::this_thread::get_id();
    struct Over { ~Over() { g_net_alive = false; } } over;
    auto last_input = Clock::now();
    auto last_ready = Clock::now();
    auto last_turn = Clock::now();
    while (g_net_run) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(g_sock, &rd);
        timeval tv{0, 1000};
        if (select((int)g_sock + 1, &rd, nullptr, nullptr, &tv) > 0) receive_all();
        flush_delayed();
        const auto now = Clock::now();
        if (g_active && (local_paused() || g_remote_paused))
            g_paused_us += std::chrono::duration_cast<std::chrono::microseconds>(now - last_turn).count();
        last_turn = now;
        // Inputs again every 4 ms while the session runs, so a lost packet costs at most that
        // much, and the acknowledgements, the pause and the hash keep flowing while a guest
        // is held up.
        if (g_active && now - last_input >= std::chrono::milliseconds(4)) {
            last_input = now;
            send_input();
        }
        bool silent;
        {
            std::lock_guard<std::mutex> lk(g_m);
            handshake_timers(now);
            // The joiner's READY again until the session starts: the last one may be lost.
            if (!g_host && g_joined && !g_started && now - last_ready > std::chrono::milliseconds(100)) {
                last_ready = now;
                send(make_ready());
            }
            silent = now - g_last_heard > std::chrono::seconds(kPeerTimeoutS);
        }
        // A pause does not stop this: a player may sit in the menu for long, but both sides send
        // packets all the while (the inputs above), so only a side that is gone falls silent.
        if (g_active && silent) {
            say("\n[netplay] nothing from the other player for %d s; stopping\n", kPeerTimeoutS);
            say_summary();
            stop(kExitPeerGone, {true, "The connection to the other player is lost: nothing came for " + std::to_string(kPeerTimeoutS) + " seconds.",
                                 "Check the internet connection on both sides. A cable is more reliable than Wi-Fi.", false,
                                 "connection lost: nothing came for " + std::to_string(kPeerTimeoutS) + " s"});
        }
    }
}

// ---- digests of what both must have ----
FILE* open_utf8(const std::string& path) {
#ifdef _WIN32
    const int k = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w((size_t)k, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, w.data(), k);
    return _wfopen(w.c_str(), L"rb");
#else
    return fopen(path.c_str(), "rb");
#endif
}

// The disc as the game sees it, from a plain image or a CISO (hw/di.cpp has the format).
struct Disc {
    FILE* f = nullptr;
    uint32_t block = 0;             // CISO block size; 0 for a plain image
    std::vector<int32_t> map;       // disc block -> stored block, -1 if absent
    uint64_t size = 0;              // what can be read
    ~Disc() { if (f) fclose(f); }
    bool open(const std::string& path) {
        f = open_utf8(path);
        if (!f) return false;
        uint8_t hdr[0x8000];
        const size_t got = fread(hdr, 1, sizeof hdr, f);
        if (got == sizeof hdr && !memcmp(hdr, "CISO", 4)) {
            block = (uint32_t)hdr[4] | (uint32_t)hdr[5] << 8 | (uint32_t)hdr[6] << 16 | (uint32_t)hdr[7] << 24;
            if (!block || block > (64u << 20)) return false;
            map.assign(sizeof hdr - 8, -1);
            int32_t stored = 0;
            for (size_t i = 0; i < map.size(); i++)
                if (hdr[8 + i] == 1) map[i] = stored++;
            size = (uint64_t)map.size() * block;
        } else {
            namespace fs = std::filesystem;
            std::error_code ec;
            size = fs::file_size(fs::path(std::u8string(path.begin(), path.end())), ec);
            if (ec) return false;
        }
        return true;
    }
    bool read_at(uint64_t off, void* dst, size_t len) {
        if (off > size || len > size - off) return false;
        uint8_t* p = (uint8_t*)dst;
        while (len) {
            uint64_t file_off;
            size_t n = len;
            if (block) {
                const uint64_t blk = off / block;
                const uint32_t in = (uint32_t)(off % block);
                n = (size_t)std::min<uint64_t>(len, block - in);
                if (map[blk] < 0) { memset(p, 0, n); p += n; off += n; len -= n; continue; }
                file_off = 0x8000 + (uint64_t)map[blk] * block + in;
            } else {
                file_off = off;
            }
#ifdef _WIN32
            if (_fseeki64(f, (long long)file_off, SEEK_SET) != 0) return false;
#else
            if (fseeko(f, (off_t)file_off, SEEK_SET) != 0) return false;
#endif
            if (fread(p, 1, n, f) != n) return false;
            p += n; off += n; len -= n;
        }
        return true;
    }
};

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

// A digest of what the game can read from the disc: the disc header and its second part
// (boot.bin, bi2.bin), the apploader, main.dol, the file table and every file it names, each
// with its place on the disc. Nothing else: the space between files differs between a full
// image (where it holds the disc's filler) and a CISO or a trimmed image (where it is zeros
// or absent). So the .iso and the .ciso of one disc give one digest, and a different
// revision or a changed file gives another. False when the image is not a GameCube disc.
bool disc_content_digest(const std::string& path, uint64_t& out, std::string& why) {
    Disc d;
    if (!d.open(path)) { why = "cannot read it"; return false; }
    Digest h;
    std::vector<uint8_t> buf(4u << 20);
    auto add_range = [&](uint64_t off, uint64_t len) {
        h.add_u64(off);
        h.add_u64(len);
        while (len) {
            const size_t n = (size_t)std::min<uint64_t>(len, buf.size());
            if (!d.read_at(off, buf.data(), n)) return false;
            h.add(buf.data(), n);
            off += n;
            len -= n;
        }
        return true;
    };
    uint8_t head[0x2440 + 0x20];
    if (!d.read_at(0, head, sizeof head)) { why = "it is too short for a disc"; return false; }
    if (be32(head + 0x1C) != 0xC2339F3D) { why = "it is not a GameCube disc (no disc magic)"; return false; }
    const uint32_t dol_off = be32(head + 0x420), fst_off = be32(head + 0x424), fst_size = be32(head + 0x428);
    const uint32_t app_size = 0x20 + be32(head + 0x2440 + 0x14) + be32(head + 0x2440 + 0x18);
    if (!add_range(0, 0x2440) || !add_range(0x2440, app_size)) { why = "its header or apploader is out of range"; return false; }
    uint8_t dh[0x100];
    if (!d.read_at(dol_off, dh, sizeof dh)) { why = "its main.dol is out of range"; return false; }
    uint32_t dol_size = 0x100;
    for (int i = 0; i < 18; i++) dol_size = std::max(dol_size, be32(dh + i * 4) + be32(dh + 0x90 + i * 4));
    if (!add_range(dol_off, dol_size)) { why = "its main.dol is out of range"; return false; }
    if (fst_size < 12 || fst_size > (64u << 20)) { why = "its file table is damaged"; return false; }
    std::vector<uint8_t> fst(fst_size);
    if (!d.read_at(fst_off, fst.data(), fst_size)) { why = "its file table is out of range"; return false; }
    h.add_u64(fst_off);
    h.add(fst.data(), fst.size());
    const uint32_t entries = be32(fst.data() + 8);
    if (entries == 0 || entries > fst_size / 12) { why = "its file table is damaged"; return false; }
    for (uint32_t i = 1; i < entries; i++) {
        const uint8_t* e = fst.data() + i * 12;
        if (e[0] != 0) continue;  // a folder
        if (!add_range(be32(e + 4), be32(e + 8))) { why = "a file in its file table is out of range"; return false; }
    }
    out = h.done();
    return true;
}

// The disc's digest, kept in saves/netplay/disc-content.txt by the image's path, size and time,
// since reading a whole image takes seconds.
bool disc_digest(const char* iso, uint64_t& out) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string iso_s = iso;
    const fs::path p(std::u8string(iso_s.begin(), iso_s.end()));
    const uint64_t size = fs::file_size(p, ec);
    if (ec) return false;
    const long long when = (long long)fs::last_write_time(p, ec).time_since_epoch().count();
    char key[64];
    snprintf(key, sizeof key, "%llu %lld ", (unsigned long long)size, when);
    const std::u8string abs = fs::absolute(p, ec).u8string();
    const std::string id = key + std::string(abs.begin(), abs.end());
    const std::string cache = "saves/netplay/disc-content.txt";
    if (FILE* f = fopen(cache.c_str(), "rb")) {
        char line[4096];
        while (fgets(line, sizeof line, f)) {
            unsigned long long h;
            int used = 0;
            if (sscanf(line, "%16llx %n", &h, &used) != 1) continue;
            std::string rest = line + used;
            while (!rest.empty() && (rest.back() == '\n' || rest.back() == '\r')) rest.pop_back();
            if (rest == id) { fclose(f); out = h; return true; }
        }
        fclose(f);
    }
    say("[netplay] reading the disc image once for its digest (kept in %s)\n", cache.c_str());
    std::string why;
    if (!disc_content_digest(iso, out, why)) {
        say("[netplay] the disc image %s: %s\n", iso, why.c_str());
        return false;
    }
    if (FILE* f = fopen(cache.c_str(), "ab")) {
        fprintf(f, "%016llx %s\n", (unsigned long long)out, id.c_str());
        fclose(f);
    }
    return true;
}


std::string shown_value(const std::string& v) { return v.empty() ? "nothing" : printable(v, 300); }
Refusal verify_ready(Reader& r, size_t& check, std::string& label) {
    const std::string id = r.str();
    label = r.str();
    const std::string toolchain = r.str();
    const uint64_t disc = r.u64();
    if (!r.ok) return Refusal::Damaged;
    // The same source has the same checks and the same rest of this packet.
    if (id != own_build_id() || !strcmp(GCN_BUILD_ID, "unknown")) {
        say("[netplay] the builds differ: %s here, %s there\n", own_build_id().c_str(), printable(id, 20).c_str());
        return Refusal::Build;
    }
    if (disc != shared_digest("the disc", std::to_string(g_disc_digest))) return Refusal::Disc;
    const size_t n = r.u8();
    if (!r.ok || n != std::min<size_t>(checks().size(), 255)) return Refusal::Damaged;
    for (size_t i = 0; i < n; i++) {
        const std::string name = r.str();
        const uint64_t digest = r.u64();
        const Check& mine = checks()[i];
        if (!r.ok || name != mine.name) return Refusal::Damaged;
        if (digest == shared_digest(name, mine.value())) continue;
        check = i;
        return Refusal::Shared;
    }
    g_peer_toolchain = printable(toolchain, 200);
    return Refusal::None;
}

// ---- the socket ----
// Where Windows keeps the permission. It asks once: after a wrong answer only this page helps.
constexpr const char* kFirewallPage = "Windows Security > Firewall & network protection > Allow an app through firewall";
// What Windows asks, said before the socket that makes it ask is opened. In full the first
// time (saves/netplay/firewall-notice.txt remembers), in a line after that.
void firewall_notice(const char* bind_text, int port) {
    const char* marker = "saves/netplay/firewall-notice.txt";
    bool seen = false;
    if (FILE* f = fopen(marker, "rb")) { seen = true; fclose(f); }
#ifdef _WIN32
    const char* asks = "Windows Defender Firewall may now show a \"Windows Security Alert\" window for this program";
    const char* where = kFirewallPage;
#else
    const char* asks = "Your firewall may now ask to allow this program";
    const char* where = "your firewall's settings";
#endif
    if (seen) {
        say("[netplay] online: UDP port %d on %s. %s, as it did before.\n", port, bind_text, asks);
        return;
    }
    say("\n[netplay] Online play opens UDP port %d on %s, so the other player's packets can reach this PC.\n"
        "[netplay] %s. It asks because a program wants packets from the network.\n"
        "[netplay] Allow it for the kind of network this PC is on (at home, mostly Private). Without it the other "
        "player cannot reach you.\n"
        "[netplay] The game asks only for online play: a session on one PC uses 127.0.0.1 and never asks.\n"
        "[netplay] You can take the permission away later in %s.\n\n",
        port, bind_text, asks, where);
    if (FILE* f = fopen(marker, "wb")) {
        fprintf(f, "The firewall notice for online play was shown once. Delete this file to see it in full again.\n");
        fclose(f);
    }
}

void net_start() {
#ifdef _WIN32
    static bool started = [] { WSADATA wsa; return WSAStartup(MAKEWORD(2, 2), &wsa) == 0; }();
    (void)started;
#endif
}

bool make_socket(int port, int family) {
    // The address to bind: loopback unless the network was asked for.
    std::string bind_text = g_bind;
    sockaddr_storage a{};
    socklen_t alen = 0;
    if (g_bind.empty() && g_online && !g_loopback_test) {
        if (family == AF_INET6) {
            auto& s6 = (sockaddr_in6&)a;
            s6.sin6_family = AF_INET6;
            s6.sin6_addr = in6addr_any;
            s6.sin6_port = htons((uint16_t)port);
            alen = sizeof s6;
            bind_text = "every address (IPv4 and IPv6)";
        } else {
            auto& s4 = (sockaddr_in&)a;
            s4.sin_family = AF_INET;
            s4.sin_addr.s_addr = htonl(INADDR_ANY);
            s4.sin_port = htons((uint16_t)port);
            alen = sizeof s4;
            bind_text = "every address";
        }
    } else {
        const std::string b = g_bind.empty() ? (family == AF_INET6 ? "::1" : "127.0.0.1") : g_bind;
        auto& s4 = (sockaddr_in&)a;
        auto& s6 = (sockaddr_in6&)a;
        if (inet_pton(AF_INET, b.c_str(), &s4.sin_addr) == 1) {
            s4.sin_family = AF_INET;
            s4.sin_port = htons((uint16_t)port);
            alen = sizeof s4;
        } else if (inet_pton(AF_INET6, b.c_str(), &s6.sin6_addr) == 1) {
            s6.sin6_family = AF_INET6;
            s6.sin6_port = htons((uint16_t)port);
            alen = sizeof s6;
        } else {
            return fail("", "--netplay-bind expects an IPv4 or IPv6 address, not %s", b.c_str());
        }
        bind_text = b;
    }
    Addr bound;
    memcpy(&bound.ss, &a, sizeof a);
    bound.len = alen;
    if (!addr_is_loopback(bound)) firewall_notice(bind_text.c_str(), port);
    g_sock = socket(a.ss_family, SOCK_DGRAM, 0);
    if (g_sock == kNoSock && a.ss_family == AF_INET6 && g_bind.empty() && g_online) {
        // No IPv6 on this PC: IPv4 alone.
        return make_socket(port, AF_INET);
    }
    if (g_sock == kNoSock) return fail("", "cannot make a UDP socket");
    // Not for the program that plat_relaunch starts: with the socket it would keep the port, and
    // its own next session could not have it.
#ifdef _WIN32
    SetHandleInformation((HANDLE)g_sock, HANDLE_FLAG_INHERIT, 0);
#else
    fcntl(g_sock, F_SETFD, FD_CLOEXEC);
#endif
    if (a.ss_family == AF_INET6 && g_bind.empty() && g_online) {
        int off = 0;  // one socket for IPv4 and IPv6
        setsockopt(g_sock, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&off, sizeof off);
    }
    int big = 1 << 20;
    setsockopt(g_sock, SOL_SOCKET, SO_RCVBUF, (const char*)&big, sizeof big);
    setsockopt(g_sock, SOL_SOCKET, SO_SNDBUF, (const char*)&big, sizeof big);
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(g_sock, FIONBIO, &nb);
    // A packet to a port nobody listens on yet (the joiner's first hellos) would otherwise make
    // the next receive fail with WSAECONNRESET.
    BOOL no = FALSE;
    DWORD out = 0;
    WSAIoctl(g_sock, SIO_UDP_CONNRESET, &no, sizeof no, nullptr, 0, &out, nullptr, nullptr);
#else
    fcntl(g_sock, F_SETFL, fcntl(g_sock, F_GETFL, 0) | O_NONBLOCK);
#endif
    if (bind(g_sock, (const sockaddr*)&a, alen) != 0)
        return fail("Another program uses UDP port " + std::to_string(port) + " (another copy of this game?). Close it and try again",
                    "cannot listen on UDP port %d (another program has it?)", port);
    return true;
}

// What a player types to join this host's address and port by hand, with the key when there is one.
std::string join_text(const std::string& host, unsigned port) {
    return host + ":" + std::to_string(port) + (g_secret.empty() ? "" : "/" + make_key(g_secret));
}

// The join code for player 2, from --netplay-public or else the router's public address. Only
// a public address makes a code: a router that gives a private, loopback or invalid one is
// wrong or behind another NAT, and the host is told to check its public address.
void give_code(const std::string& router_ip, uint16_t port) {
    const bool from_router = g_public.empty();
    const std::string ip = from_router ? router_ip : g_public;
    const std::string how = "Check your public address (the router's status page shows it) and start again with "
                            "--netplay-public=<that address>, or give player 2 the address, the port and the key: "
                            "--netplay-join=" + join_text("<address>", port);
    in_addr a{};
    if (ip.empty() || inet_pton(AF_INET, ip.c_str(), &a) != 1) {
        if (from_router) say_private("[netplay] the code for player 2 needs your public address, and the router did not give it. %s\n", how.c_str());
        else say_private("[netplay] --netplay-public=%s is not an IPv4 address, so there is no code. %s\n", printable(ip, 60).c_str(), how.c_str());
        return;
    }
    if (!portmap::is_public_ipv4(ip)) {
        const uint32_t v = ntohl(a.s_addr);
        const bool behind_nat = (v >> 24) == 10 || (v >> 20) == (172u << 4 | 1) || (v >> 16) == (192u << 8 | 168) ||
                                (v >> 22) == (100u << 2 | 1);
        if (behind_nat && from_router) {
            {
                std::lock_guard<std::mutex> lk(g_status_m);
                g_reach.behind_nat = true;
            }
            say_private("[netplay] the router says its public address is %s, which is a private one: your provider may put the "
                "router behind another NAT (carrier-grade NAT), and then player 2 cannot reach you. Let player 2 host, "
                "or ask your provider for a public address. %s\n", ip.c_str(), how.c_str());
        } else
            say_private("[netplay] %s %s cannot be a public address, so there is no code. %s\n",
                from_router ? "the router's answer" : "--netplay-public=", ip.c_str(), how.c_str());
        return;
    }
    const std::string code = make_code(a, port, g_secret);
    {
        std::lock_guard<std::mutex> lk(g_status_m);
        g_code_text = code;
        g_reach.public_ok = true;
    }
    say_private("[netplay] give player 2 this code:  %s\n"
        "[netplay] they start with --netplay-join=%s\n"
        "[netplay] whoever has the code can join, and can read your public address from it: send it only to player 2, "
        "in private. The next session has another code\n",
        code.c_str(), code.c_str());
    if (from_router)
        say_private("[netplay] the router says your public address is %s. If player 2 cannot join, check your public address "
            "on the router's status page and give it to --netplay-public\n", ip.c_str());
}

// The code for a player on the host's own network.
void give_lan_code(const std::string& lan, int port) {
    in_addr a{};
    if (lan.empty() || inet_pton(AF_INET, lan.c_str(), &a) != 1) return;
    const std::string code = make_code(a, (uint16_t)port, g_secret);
    say_private("[netplay] on the same network as this PC (%s), player 2 takes this code instead:  %s\n", lan.c_str(), code.c_str());
    std::lock_guard<std::mutex> lk(g_status_m);
    g_lan_code = code;
}

// The host on the internet: the router's port, and the code to give player 2.
void open_router(int port) {
    const std::string lan = portmap::local_address();
    g_step = Step::Router;
    g_outer_port = (uint16_t)port;
    // What the frontend shows of it, once give_code has added what it knows.
    auto done = [&](const portmap::Result& r) {
        std::lock_guard<std::mutex> lk(g_status_m);
        g_reach.mapped = r.mapped;
        g_reach.method = r.method;
        g_reach.lan_ip = r.local_ip.empty() ? lan : r.local_ip;
        g_reach.done = true;
        say("[netplay] the connection check: %s; the public address is %s\n",
            g_reach.direct ? "no router" : r.mapped ? ("the router forwards the port by " + r.method).c_str()
                     : ("the router does not forward the port" + (r.error.empty() ? "" : " (" + r.error + ")")).c_str(),
            g_reach.behind_nat ? "a private one" : g_reach.public_ok ? "known" : "not known");
    };
    // A PC straight on the internet (a modem without a router): nothing to forward, and its own
    // address is the one for the code.
    if (portmap::is_public_ipv4(lan)) {
        say("[netplay] this PC has a public address of its own, so there is no router to ask\n");
        {
            std::lock_guard<std::mutex> lk(g_status_m);
            g_reach.direct = true;
        }
        give_code(lan, (uint16_t)port);
        done({});
        return;
    }
    // A test on 127.0.0.1 asks only the router it names.
    const bool ask = g_portmap && !(g_loopback_test && !getenv("GCN_PORTMAP_SSDP") && !getenv("GCN_PORTMAP_GATEWAY"));
    if (!ask) {
        say_private("[netplay] no router mapping (--netplay-no-portmap): UDP port %d must be forwarded to this PC (%s) by hand\n",
            port, lan.empty() ? "its address on your network" : lan.c_str());
        give_code(std::string(), (uint16_t)port);
        give_lan_code(lan, port);
        done({});
        return;
    }
    say("[netplay] asking the router to forward UDP port %d to this PC (UPnP, then NAT-PMP)\n", port);
    const portmap::Result r = portmap::add_udp((uint16_t)port, "GameCube netplay (gcn-recomp)");
    const std::string local = r.local_ip.empty() ? lan : r.local_ip;
    if (!r.mapped) {
        say_private("[netplay] the router did not forward the port (%s).\n"
            "[netplay] Forward UDP port %d on your router to this PC (%s) by hand, or player 2 cannot reach you.\n",
            r.error.c_str(), port, local.empty() ? "its address on your network" : local.c_str());
    } else {
        say_private("[netplay] %s: the router forwards UDP port %u to this PC (%s); the mapping goes when the game closes\n",
            r.method.c_str(), r.external_port, local.c_str());
    }
    if (r.mapped) g_outer_port = r.external_port;
    give_code(r.mapped ? r.external_ip : std::string(), g_outer_port);
    give_lan_code(local, port);
    done(r);
}

bool read_whole(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    out.clear();
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    fclose(f);
    return true;
}

void read_env() {
    if (const char* e = getenv("GCN_NETPLAY_DROP")) g_drop = std::clamp(atof(e) / 100.0, 0.0, 0.95);
    if (const char* e = getenv("GCN_NETPLAY_LAG")) {
        g_lag_ms = std::max(0, atoi(e));
        if (const char* c = strchr(e, ':')) g_jitter_ms = std::max(0, atoi(c + 1));
    }
    g_loopback_test = getenv("GCN_NETPLAY_LOOPBACK") != nullptr;
    if (const char* e = getenv("GCN_NETPLAY_HASH_EVERY")) g_hash_every = (uint32_t)std::max(1, atoi(e));
}

// The input delay for a measured round trip: enough ticks to cover the trip one way, plus
// a margin for the frame's bursts and the network's jitter, and no more, since each tick is
// 8.3 ms more input lag.
int delay_for(std::vector<double> rtts) {
    if (rtts.empty()) return 4;
    std::sort(rtts.begin(), rtts.end());
    const double median = rtts[rtts.size() / 2];
    const double high = rtts[std::min(rtts.size() - 1, rtts.size() * 9 / 10)];
    const double one_way = median / 2 + (high - median) / 2;  // the slow trips count, by half
    const double ms = one_way + 6.0;
    return std::clamp((int)std::ceil(ms * 120.0 / 1000.0), 1, kMaxDelay);
}

// The host's part of the handshake once player 2 is ready: the round trip, the delay, START. A player
// that stops answering does not hold the host: it is dropped, and the host waits on (Gone).
enum class Start { Done, Gone, Cancelled };
Start host_measure_and_start() {
    std::unique_lock<std::mutex> lk(g_m);
    const auto t0 = Clock::now();
    int seq = 0;
    auto gone = [&](const char* why, bool ban) {
        Writer w(BYE);  // so that it does not wait for a start
        send_now(w, 3);
        drop_joiner(why, ban);
        g_step = Step::Waiting;
        return Start::Gone;
    };
    g_step = Step::Measuring;
    while (seq < 64) {
        if (g_cancel) return Start::Cancelled;
        if (g_left) return gone("it left", false);
        // kPings pings 25 ms apart; more (up to 64, 3 s) while few answers have come.
        if (seq >= kPings && (g_rtts.size() >= 3 || Clock::now() - t0 > std::chrono::seconds(3))) break;
        g_ping_sent[seq] = Clock::now();
        Writer w(PING);
        w.u32((uint32_t)seq);
        seq++;
        lk.unlock();
        send(w);
        lk.lock();
        g_cv.wait_for(lk, std::chrono::milliseconds(25));
    }
    g_cv.wait_for(lk, std::chrono::milliseconds(300), [&] { return (int)g_rtts.size() >= seq; });  // the last answers
    if (g_rtts.empty()) return gone("it answered no ping in 3 s", true);
    std::vector<double> sorted = g_rtts;
    std::sort(sorted.begin(), sorted.end());
    g_handshake_rtt_ms = sorted[sorted.size() / 2];
    g_rtt_ms = g_handshake_rtt_ms;
    if (!g_delay_given) g_delay = delay_for(g_rtts);
    const int lost = seq - (int)g_rtts.size();
    if (lost > seq / 4) say("[netplay] %d of %d pings got no answer: the connection loses packets\n", lost, seq);
    const auto until = Clock::now() + std::chrono::seconds(kStartS);
    while (!g_start_acked) {
        if (g_cancel) return Start::Cancelled;
        if (g_left) return gone("it left", false);
        if (Clock::now() > until) return gone("it did not confirm the start in 10 s", true);
        Writer w(START);
        w.u8((uint8_t)g_delay);
        w.u32((uint32_t)std::min(g_handshake_rtt_ms * 1000.0, 1e7));
        lk.unlock();
        send(w);
        lk.lock();
        g_cv.wait_for(lk, std::chrono::milliseconds(50));
    }
    return Start::Done;
}

void say_delay() {
    say("[netplay] ping %.1f ms; input delay %d ticks (%.1f ms), %s\n", g_handshake_rtt_ms, g_delay, g_delay * 1000.0 / 120,
        g_host ? (g_delay_given ? "set by --netplay-delay" : "chosen from the ping") : "chosen by the host");
}

// A build made with GCN_NETPLAY_ONLINE=OFF plays netplay on this PC only: no router, no port
// open to the network, no peer elsewhere. --netplay-bind is refused too, since it can bind to
// the network without --netplay-online.
bool local_only_ok() {
#ifdef GCN_NETPLAY_LOCAL_ONLY
    if (g_online || !g_bind.empty()) {
        return fail("", "this build plays netplay on this PC only. Netplay over the network is off "
            "(rebuild with -DGCN_NETPLAY_ONLINE=ON to test it).");
    }
#endif
    return true;
}

bool connect_inner(const char* iso, const char* card, int timeout_s) {
    g_step = Step::Preparing;
    read_env();
    net_start();  // before any name is looked up
    plat_make_dirs("saves/netplay");
    if (!strcmp(GCN_BUILD_ID, "unknown")) {
        return fail("", "this build has no build ID (gcn_build_id.h was not made): rebuild with CMake");
    }
    if (!disc_digest(iso, g_disc_digest)) return fail("The disc image cannot be read", "cannot read the disc image %s", iso);
    auto deadline = Clock::now() + std::chrono::seconds(timeout_s);
    if (g_host) {
        if (g_port <= 0 || g_port > 65535) return fail("", "--netplay-host: expected a UDP port");
        if (!local_only_ok()) return false;
        // Neither player's own card goes into a session. What a match may share of the host's (what it
        // has unlocked) the game project reads now, into settings of its own that the guest reads.
        if (g_host_setup) g_host_setup(card ? card : "");
        g_epoch = (long long)time(nullptr);
        g_host_settings = settings::guest_values();
        if (g_host_settings.size() > kMaxText) {
            return fail("", "the settings both players share are %zu bytes, more than netplay can send (%zu)",
                g_host_settings.size(), kMaxText);
        }
        // The session's secret ("the secret" above): on the network always, and a new one each time.
        Addr bound;
        std::string why;
        const std::string bind_text = g_bind.empty() ? "127.0.0.1" : g_bind.find(':') != std::string::npos ? "[" + g_bind + "]" : g_bind;
        if (!g_bind.empty()) resolve(bind_text + ":1", bound, why);
        const bool reachable = g_bind.empty() ? g_online : !addr_is_loopback(bound);
        if (!g_key.empty()) {
            if (reachable) {
                return fail("", "--netplay-key=<key> is for a test on this PC: on the network each session has a new key");
            }
            if (!read_key(g_key, g_secret, why)) return fail("", "--netplay-key: %s", why.c_str());
        } else if (reachable || g_key_wanted) {
            g_secret = new_secret();
        }
        netplay_auth::random_bytes(g_salt.data(), g_salt.size());
        netplay_auth::random_bytes(g_cookie_key.data(), g_cookie_key.size());
        g_key_k = key_from_secret(g_secret, g_salt);
        if (g_cancel) return cancelled();
        if (!make_socket(g_port, g_online && g_bind.empty() && !g_loopback_test ? AF_INET6 : AF_INET)) return false;
        if (g_online && g_bind.empty()) open_router(g_port);
        else if (!g_secret.empty()) say_private("[netplay] player 2 joins with --netplay-join=%s\n", join_text(bind_text, (unsigned)g_port).c_str());
        if (g_cancel) return cancelled();
        g_step = Step::Waiting;
        deadline = Clock::now() + std::chrono::seconds(timeout_s);  // the wait for player 2 starts now
        g_net_run = g_net_alive = true;
        std::thread(net_thread).detach();
        say("[netplay] hosting on UDP port %d (build %s, %s); waiting for player 2\n", g_port, GCN_BUILD_ID, GCN_BUILD_LABEL);
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(g_m);
                const bool woke = g_cv.wait_until(lk, deadline, [] { return g_ready || g_cancel; });
                if (g_cancel) return cancelled();
                if (!woke) {
                    lk.unlock();
                    return fail("Nobody joined in " + std::to_string(timeout_s / 60) + " minutes", "nobody joined in %d s", timeout_s);
                }
            }
            const Start s = host_measure_and_start();
            if (s == Start::Cancelled) return cancelled();
            if (s == Start::Done) break;
        }
    } else {
        std::string why;
        if (looks_like_code(g_join)) {
            std::string hostport;
            if (!read_code(g_join, hostport, g_secret, why)) return fail(why, "--netplay-join: %s", why.c_str());
            if (g_loopback_test) hostport = "127.0.0.1" + hostport.substr(hostport.rfind(':'));
            say_private("[netplay] the code says the host is at %s\n", hostport.c_str());
            g_join = hostport;
            // A code is an address on the internet; one that is this PC (a test) stays on loopback.
            if (hostport.rfind("127.", 0) != 0) g_online = true;
        } else if (const size_t slash = g_join.find('/'); slash != std::string::npos) {
            if (!read_key(g_join.substr(slash + 1), g_secret, why)) return fail(why, "--netplay-join: %s", why.c_str());
            g_join.resize(slash);
            // From the menu an address needs no switch beside it, as a code needs none.
            if (g_screens) {
                if (g_loopback_test && g_join.rfind(':') != std::string::npos) g_join = "127.0.0.1" + g_join.substr(g_join.rfind(':'));
                g_online = g_join.rfind("127.", 0) != 0;
            }
        }
        // A name says as much as an address, and redact cannot tell it from a word.
        if (const size_t colon = g_join.rfind(':'); colon != std::string::npos && g_join.find('[') == std::string::npos &&
            g_join.substr(0, colon).find_first_not_of("0123456789.") != std::string::npos)
            g_private_host = g_join.substr(0, colon);
        if (g_cancel) return cancelled();
        if (!local_only_ok()) return false;
        if (!resolve(g_join, g_peer, why)) return fail(why, "--netplay-join=%s: %s", g_join.c_str(), why.c_str());
        Addr bound;
        if (!g_bind.empty()) resolve((g_bind.find(':') != std::string::npos ? "[" + g_bind + "]" : g_bind) + ":1", bound, why);
        const bool bind_local = g_bind.empty() ? !g_online : addr_is_loopback(bound);
        if (!addr_is_loopback(g_peer) && bind_local) {
            return fail("", "%s is not on this PC. For a game over the network add --netplay-online (the firewall "
                "may then ask to allow this program; it says why first).", g_join.c_str());
        }
        if (make_ready().overflow) return fail("", "there are more checks than netplay can send");
        g_have_peer = true;
        if (!make_socket(0, g_peer.ss.ss_family)) return false;
        g_net_run = g_net_alive = true;
        std::thread(net_thread).detach();
        g_step = Step::Joining;
        say("[netplay] joining a host on %s\n", addr_kind(g_peer));
        netplay_auth::random_bytes(g_nonce_joiner.data(), g_nonce_joiner.size());
        std::vector<uint8_t> hello, proof;
        {
            Writer w(HELLO);
            w.u32(own_protocol());
            w.bytes(g_nonce_joiner.data(), g_nonce_joiner.size());
            hello.assign(w.buf, w.buf + w.n);
            hello.resize(kHelloBytes, 0);  // padded: see kHelloBytes
        }
        // What this side sends until the welcome: the hello, and once the challenge is there the
        // proof. g_m held; it is let go for the key's rounds and for the sending. False with a
        // reason when this side cannot go on.
        Clock::time_point proof_since{};
        auto knock = [&](std::unique_lock<std::mutex>& lk, std::string& stop_why) {
            // A proof that gets no answer: its cookie may be too old.
            if (g_challenged && !proof.empty() && Clock::now() - proof_since > std::chrono::seconds(kJoinQuietS)) {
                g_challenged = false;
                proof.clear();
            }
            if (g_challenged && proof.empty()) {
                if (g_challenge_wants_code && g_secret.empty()) {
                    stop_why = "this host takes only a player with its join code. Ask the host for the code (or, for an "
                               "address, the key: <address>:<port>/<key>)";
                    return false;
                }
                if (!g_challenge_wants_code && !g_secret.empty()) {
                    stop_why = "the host at this address did not ask for your code, so it is not the host the code is from";
                    return false;
                }
                const Nonce salt = g_salt;
                const Tag cookie = g_cookie;
                if (!g_key_ready) {  // until then on_packet takes no welcome
                    lk.unlock();
                    const netplay_auth::Hash k = key_from_secret(g_secret, salt);
                    lk.lock();
                    g_key_k = k;
                    g_key_ready = true;
                }
                proof = make_proof(cookie);
                proof_since = Clock::now();
            }
            const std::vector<uint8_t> out = proof.empty() ? hello : proof;
            lk.unlock();
            {
                std::lock_guard<std::mutex> sl(g_send_m);
                send_bytes(out);
            }
            lk.lock();
            return true;
        };
        std::unique_lock<std::mutex> lk(g_m);
        Clock::time_point welcomed_at{}, pinged_at{};
        while (!g_started) {
            if (g_cancel) return cancelled();
            if (g_ended) return false;  // the host left: the frontend shows that end
            const auto now = Clock::now();
            if (!g_reject.empty()) {
                g_fail_code = kExitRefused;
                return fail(g_reject, "the host refused: %s", g_reject.c_str());
            }
            if (g_pinged && pinged_at == Clock::time_point{}) pinged_at = now;
            if ((g_welcomed && now > deadline + std::chrono::seconds(kJoinStartS)) ||
                (g_pinged && now - pinged_at > std::chrono::seconds(kJoinStartS)))
                return fail("Your friend's game stopped answering before the match began", "the host did not start the session");
            if (!g_welcomed && now > deadline) {
                if (g_challenged)
                    return fail("Your friend's game answers, but did not let you in. It may have a player already",
                                "the host at %s answers, but did not let this player in in %d s (it may have a player already)", g_join.c_str(), timeout_s);
                return fail("Your friend's game did not answer. Ask your friend: does the game still wait on the \"Host a match\" "
                            "screen? Is this the newest code? Did the connection check there find a problem? Does the "
                            "firewall there allow the game? In Windows on your friend's PC, this page shows it: " +
                            std::string(kFirewallPage) + ". You can also try the other way around: you host and your "
                            "friend joins",
                            "no answer from %s in %d s", g_join.c_str(), timeout_s);
            }
            if (!g_welcomed) {
                if (!knock(lk, why)) return fail("", "%s", why.c_str());
                g_cv.wait_for(lk, std::chrono::milliseconds(100), [&] { return g_welcomed || !g_reject.empty() || (g_challenged && proof.empty()); });
                continue;
            }
            if (!g_joined) {
                welcomed_at = now;
                g_joined = true;  // from here net_thread sends READY until the session starts
                g_step = Step::Measuring;
                send(make_ready());
            } else if (!g_pinged && now - welcomed_at > std::chrono::seconds(kJoinQuietS + 1)) {
                // The host may have dropped this side: no READY of it came through.
                say("[netplay] the host does not go on; saying hello to it again\n");
                g_welcomed = g_joined = g_challenged = false;
                g_step = Step::Joining;
                proof.clear();
                continue;
            }
            g_cv.wait_for(lk, std::chrono::milliseconds(100));
        }
        lk.unlock();
        if (!g_peer_toolchain.empty() && g_peer_toolchain != GCN_BUILD_TOOLCHAIN)
            say("[netplay] note: the host's build was made with %s, this one with %s. The source is the same, so the "
                "games should agree; a desync check stops the match if they do not.\n",
                g_peer_toolchain.c_str(), GCN_BUILD_TOOLCHAIN);
        say("[netplay] joined: player 2, the host's build %s\n", g_peer_label.c_str());
        if (g_delay_given) say("[netplay] --netplay-delay is the host's: the joiner takes the host's delay\n");
    }
    // Both play on an empty card that each PC makes, the same bytes on both. In memory: in a file,
    // another session that runs in the same folder could change it before the boot reads it.
    g_memcard_empty_since = g_epoch;
    say_delay();
    g_step = Step::Loading;
    set_neutral_host(true);
    rtc_set_base((time_t)g_epoch);
    // The clock's catch-up jumps depend on the host's speed; in lockstep they would part the two.
    clock_set_catchup(false);
    {
        std::lock_guard<std::mutex> lk(g_m);
        g_local_last = g_remote_contig = g_peer_ack = (uint32_t)g_delay;
        g_lockstep = true;
    }
    for (int c = 0; c < 2; c++) g_latched[c].connected = true;  // the players' channels; the rest are empty
    return true;
}

// ---- the tests (run_test) ----

// The packet parser against random, mutated and truncated packets, on both sides and at
// each step of a session. Checks after each packet that nothing went out of its bounds.
int fuzz() {
    g_fuzz = g_quiet = true;
    std::mt19937_64 rng(g_fuzz_seed);
    auto rnd = [&](uint64_t n) { return n ? rng() % n : 0; };
    Addr peer, stranger;
    {
        auto& a = (sockaddr_in&)peer.ss;
        a.sin_family = AF_INET;
        a.sin_port = htons(7000);
        a.sin_addr.s_addr = htonl(0x7F000001);
        peer.len = sizeof a;
        stranger = peer;
        ((sockaddr_in&)stranger.ss).sin_port = htons(7001);
    }
    // Valid packets of every type, to mutate.
    std::vector<std::vector<uint8_t>> templates;
    auto keep = [&](const Writer& w) { templates.emplace_back(w.buf, w.buf + w.n); };
    netplay_auth::random_bytes(g_cookie_key.data(), g_cookie_key.size());
    g_key_k = key_from_secret(g_secret, g_salt);
    g_key_ready = true;
    {
        Writer w(HELLO); w.u32(kProtocol); w.bytes(g_nonce_joiner.data(), kNonce);
        while (w.n < sizeof w.buf) w.u8(0);
        keep(w);
        templates.back().resize(kHelloBytes, 0);
    }
    templates.push_back(make_proof(cookie_for(peer, g_nonce_joiner, cookie_time())));
    { Writer w(CHALLENGE); w.bytes(g_nonce_joiner.data(), kNonce); w.bytes(g_salt.data(), kNonce); w.bytes(g_salt.data(), kTag); w.u8(1); keep(w); }
    { Writer w(REJECT); w.bytes(g_nonce_joiner.data(), kNonce); w.str("no\x1b[31m red"); keep(w); }  // an older host's
    for (uint8_t why = 0; why < 10; why++) {
        Writer w(REJECT); w.bytes(g_nonce_joiner.data(), kNonce); w.u16(kRefusalMark); w.u8(why); w.u32(kProtocol + why % 3 - 1); keep(w);
    }
    {
        Writer w(WELCOME); w.bytes(g_nonce_host.data(), kNonce); w.u64(1700000000); w.str("a.b=1\nc=2\n"); w.str("x"); w.str("y"); keep(w);
    }
    keep(make_ready());
    for (uint8_t why = 0; why < 10; why++) { Writer w(REFUSED); w.u8(why); w.u8(why); w.str(why % 2 ? "v1.2.3 (x)" : "no\x1b[31m red"); keep(w); }
    { Writer w(PING); w.u32(3); keep(w); }
    { Writer w(PONG); w.u32(3); keep(w); }
    { Writer w(START); w.u8(4); w.u32(30000); keep(w); }
    { Writer w(START_ACK); keep(w); }
    { Writer w(BOOT); w.u64(1); w.u64(2); w.u8(0); keep(w); }
    for (int withhash = 0; withhash < 2; withhash++) {
        Writer w(INPUT); w.u32(9); w.u32(3); w.u8(20);
        for (int i = 0; i < 20; i++) { PadState s; s.buttons = 0xFFFF; w.pad(s); w.u8(250); }
        w.u32(2); w.u8(withhash ? 3 : 1); w.u32(1234); w.u32(1000); w.u16(5);
        if (withhash) { w.u32(60); w.u64(9); w.u64(8); for (int i = 0; i < kBlocks; i++) w.u32((uint32_t)i); }
        keep(w);
    }
    { Writer w(DESYNC); w.u32(60); keep(w); }
    { Writer w(BYE); keep(w); }

    // A fresh session at step `stage`: 0 nothing yet, 1 welcomed, 2 ready, 3 lockstep.
    auto reset = [&](bool host, int stage) {
        g_host = host;
        g_have_peer = !host || stage > 0;
        g_peer = peer;
        g_reject.clear();
        g_nonce_joiner = Nonce{};
        g_challenged = host || stage >= 1 || rnd(2);
        g_keyed = false;
        if (stage >= 1) make_session_keys();
        g_wrong.clear();
        g_wrong_in_all = 0;
        g_welcomed = stage >= 1;
        g_welcome_pkt.clear();
        if (host && stage >= 1) g_welcome_pkt.assign(8, 0);
        g_joined = g_ready = stage >= 2;
        g_pinged = g_left = false;
        g_peer_alive_at = Clock::now();
        for (Ban& b : g_bans) b = Ban{};
        g_started = g_start_acked = false;
        g_rtts.clear();
        for (auto& s : g_ping_sent) s = Clock::now();
        for (bool& a : g_ping_answered) a = false;
        g_lockstep = stage >= 3;
        g_have_peer_boot = false;
        g_have_own_boot = stage >= 3;
        g_delay = 2;
        g_local_last = g_remote_contig = g_peer_ack = stage >= 3 ? 2 : 0;
        for (auto& s : g_remote) s = Slot{};
        for (auto& h : g_own) h = HashReport{};
        for (auto& h : g_theirs) h = HashReport{};
        g_peer_ms = 0;
        g_welcome_resent = Clock::time_point{};
    };
    auto check = [&](const char* what) {
        const char* bad = nullptr;
        if (g_delay < 1 || g_delay > kMaxDelay) bad = "delay out of range";
        else if (g_peer_ack > g_local_last) bad = "an acknowledgement past the last input";
        else if (g_host_settings.size() > kMaxText) bad = "settings text too long";
        else if (g_reject.size() > 1000) bad = "refusal text too long";
        else if (g_lockstep && g_remote_contig > g_tick.load() + (uint32_t)kRing) bad = "remote inputs past the window";
        else if (g_rtt_ms > 5000) bad = "round trip out of range";
        else if (g_epoch && (g_epoch < kEpochMin || g_epoch > kEpochMax)) bad = "start time out of range";
        for (char c : g_reject) if (c < 0x20 || c >= 0x7F) bad = "unprintable refusal text";
        for (uint32_t t = 1; t <= 4 && g_lockstep; t++) {
            const Slot& s = g_remote[(g_remote_contig + t) % kRing];
            if (s.tick && (s.pad.buttons & ~kPadButtons)) bad = "a button that does not exist";
            if (s.tick && s.lag_ms > kMaxLagMs) bad = "a clock lag out of range";
        }
        if (bad) fprintf(stderr, "[netplay fuzz] FAILED after %s: %s\n", what, bad);
        return bad == nullptr;
    };

    // What the other player can send: the right tag on whatever is in the packet. One in eight
    // goes without, as a stranger's.
    auto seal = [&](std::vector<uint8_t>& v) {
        if (v.size() < 5 || rnd(8) == 0) return;
        if (v[4] == PROOF) {
            v.resize(kHelloBytes, 0);
            const Tag t = tag_of(netplay_auth::Hmac(derive(g_key_k, "netplay proof")), v.data(), kHelloBytes - kTag);
            memcpy(v.data() + kHelloBytes - kTag, t.data(), kTag);
        } else if (v[4] == HELLO) {
            v.resize(kHelloBytes, 0);
        } else if (is_sealed(v[4])) {
            netplay_auth::Hmac key = g_rx;
            if (v[4] == WELCOME && !g_host && !g_welcomed && v.size() >= 5 + kNonce) {
                Nonce nh;
                memcpy(nh.data(), v.data() + 5, kNonce);
                key = netplay_auth::Hmac(derive(derive(g_key_k, "netplay session", &g_nonce_joiner, &nh), "from the host"));
            }
            const Tag t = tag_of(key, v.data(), v.size());
            v.insert(v.end(), t.begin(), t.end());
        }
    };

    uint64_t stops = 0, done = 0;
    std::vector<uint8_t> pkt;
    for (; done < g_fuzz_packets;) {
        reset(rnd(2) == 0, (int)rnd(4));
        g_epoch = 0;
        for (int k = 0; k < 64 && done < g_fuzz_packets; k++, done++) {
            const int kind = (int)rnd(4);
            if (kind == 0) {  // random bytes, sometimes behind the magic
                pkt.resize(rnd(1600));
                for (auto& b : pkt) b = (uint8_t)rng();
                if (pkt.size() >= 5 && rnd(2)) { const uint32_t m = kMagic; memcpy(pkt.data(), &m, 4); pkt[4] = (uint8_t)(1 + rnd(REFUSED + 1)); }
            } else {
                pkt = templates[rnd(templates.size())];
                if (pkt[4] == READY) {  // with this session's digests, so that some are right
                    const Writer w = make_ready();
                    pkt.assign(w.buf, w.buf + w.n);
                }
                if (kind == 1) pkt.resize(rnd(pkt.size() + 1));  // truncated
                else if (kind == 2) {                             // a few bytes changed
                    const int flips = 1 + (int)rnd(8);
                    for (int f = 0; f < flips; f++) {
                        const size_t at = 4 + rnd(pkt.size() > 4 ? pkt.size() - 4 : 1);
                        if (at < pkt.size()) pkt[at] = rnd(3) == 0 ? 0xFF : (uint8_t)rng();
                    }
                } else {                                          // grown with junk
                    const size_t more = rnd(200);
                    for (size_t i = 0; i < more; i++) pkt.push_back((uint8_t)rng());
                }
            }
            seal(pkt);
            try {
                on_packet(pkt.data(), pkt.size(), rnd(8) == 0 ? stranger : peer);
            } catch (const FuzzStop&) {
                stops++;
                reset(rnd(2) == 0, (int)rnd(4));
            }
            if (!check("a packet")) {
                fprintf(stderr, "[netplay fuzz] the packet (%zu bytes):", pkt.size());
                for (size_t i = 0; i < std::min<size_t>(pkt.size(), 64); i++) fprintf(stderr, " %02x", pkt[i]);
                fprintf(stderr, "\n");
                return 1;
            }
        }
    }
    fprintf(stderr, "[netplay fuzz] %llu packets (seed %u): no crash, every bound held; %llu stops (a desync or a "
                    "goodbye from the other side), %llu ignored as damaged\n",
            (unsigned long long)done, g_fuzz_seed, (unsigned long long)stops, (unsigned long long)g_bad.load());
    return 0;
}

// --netplay-squat-test: what a stranger can do to a waiting host, on on_packet and
// handshake_timers with what would be sent collected (g_sink); no socket is opened. A hello holds
// nothing and gets less back than it sent; a proof counts only with a cookie of its own address;
// a wrong code gets a refusal that says nothing about the host, and a few of them a pause, which
// guesses from thousands of other addresses do not end. Then the real joiner joins, and packets with
// a forged address change nothing.
int squat_test() {
    g_fuzz = g_quiet = true;
    std::vector<Sent> sink;
    g_sink = &sink;
    auto addr = [](uint32_t ip, uint16_t port) {
        Addr a;
        auto& s4 = (sockaddr_in&)a.ss;
        s4.sin_family = AF_INET;
        s4.sin_port = htons(port);
        s4.sin_addr.s_addr = htonl(ip);
        a.len = sizeof s4;
        return a;
    };
    const Addr squatter = addr(0x7F000002, 7001), joiner = addr(0x7F000003, 7002);
    auto host_state = [&] {
        g_host = true;
        g_have_peer = g_welcomed = g_ready = g_keyed = g_left = g_start_acked = false;
        g_welcome_pkt.clear();
        g_wrong.clear();
        for (Ban& b : g_bans) b = Ban{};
        g_wrong_in_all = 0;
    };
    host_state();
    g_epoch = 1700000000;
    g_secret = new_secret();
    netplay_auth::random_bytes(g_salt.data(), g_salt.size());
    netplay_auth::random_bytes(g_cookie_key.data(), g_cookie_key.size());
    const netplay_auth::Hash right = key_from_secret(g_secret, g_salt), wrong = key_from_secret(new_secret(), g_salt);
    g_key_k = right;

    int fails = 0;
    auto expect = [&](bool ok, const char* what) {
        if (!ok) { fprintf(stderr, "[netplay squat test] FAILED: %s\n", what); fails++; }
    };
    auto bytes_to = [&](const Addr& a, Type t) {
        size_t n = 0;
        for (const Sent& x : sink)
            if (same_addr(x.to, a) && (t == 0 || (x.data.size() > 4 && x.data[4] == t))) n += x.data.size();
        return n;
    };
    size_t from_squatter = 0;
    auto feed = [&](const std::vector<uint8_t>& v, const Addr& a) {
        if (same_addr(a, squatter)) from_squatter += v.size();
        on_packet(v.data(), v.size(), a);
    };
    auto hello = [&](const Nonce& nonce, uint32_t proto = kProtocol) {
        Writer w(HELLO);
        w.u32(proto);
        w.bytes(nonce.data(), nonce.size());
        std::vector<uint8_t> v(w.buf, w.buf + w.n);
        v.resize(kHelloBytes, 0);
        return v;
    };
    // The cookie in the last challenge to an address.
    auto cookie_of = [&](const Addr& a) {
        Tag c{};
        for (const Sent& x : sink)
            if (same_addr(x.to, a) && x.data.size() == 5 + kNonce + kNonce + kTag + 1 && x.data[4] == CHALLENGE)
                memcpy(c.data(), x.data.data() + 5 + 2 * kNonce, kTag);
        return c;
    };
    // A proof as a joiner with this key makes it.
    auto proof = [&](const netplay_auth::Hash& k, const Nonce& nonce, const Tag& cookie) {
        g_nonce_joiner = nonce;
        g_key_k = k;
        std::vector<uint8_t> v = make_proof(cookie);
        g_key_k = right;
        g_nonce_joiner = Nonce{};
        return v;
    };
    // The last refusal to an address: its reason, or None with the text for an old joiner in `old_text`.
    std::string old_text;
    auto refusal = [&](const Addr& a) {
        Refusal why = Refusal::None;
        for (const Sent& x : sink)
            if (same_addr(x.to, a) && x.data.size() > 5 + kNonce && x.data[4] == REJECT) {
                Reader r(x.data.data() + 5 + kNonce, x.data.size() - 5 - kNonce), old = r;
                old_text.clear();
                if (r.u16() == kRefusalMark) {
                    why = (Refusal)r.u8();
                    expect(r.u32() == kProtocol && r.ok && r.i == r.n, "a refusal says more than its reason and its protocol");
                } else {
                    why = Refusal::None;
                    old_text = old.str();
                }
            }
        return why;
    };
    // The joiner's own packets, with the session's tag.
    auto from_joiner = [&](const Writer& w, bool forged = false, const Addr* as = nullptr) {
        std::vector<uint8_t> v(w.buf, w.buf + w.n);
        Tag t = tag_of(g_rx, v.data(), v.size());
        if (forged) t[0] ^= 1;
        v.insert(v.end(), t.begin(), t.end());
        feed(v, as ? *as : joiner);
    };
    Nonce ns, nj;
    netplay_auth::random_bytes(ns.data(), ns.size());
    netplay_auth::random_bytes(nj.data(), nj.size());

    {
        std::vector<uint8_t> short_one = hello(ns);
        short_one.resize(kHelloBytes - 1);
        feed(short_one, squatter);  // an unpadded hello: no answer at all
        expect(sink.empty() && !g_have_peer, "a short hello got an answer");
    }
    for (int i = 0; i < 200; i++) feed(hello(ns), squatter);
    expect(!g_have_peer && !g_welcomed, "a hello took the host");
    expect(bytes_to(squatter, CHALLENGE) > 0 && bytes_to(squatter, CHALLENGE) == bytes_to(squatter, (Type)0), "a hello got something other than a challenge");
    expect(bytes_to(squatter, (Type)0) * 10 <= from_squatter, "hellos got more than a tenth of their size back");
    feed(hello(ns, kProtocol + 1), squatter);
    expect(refusal(squatter) == Refusal::Protocol, "a hello of a newer version was not told so");
    expect(g_turned_away.find("Your version is older") != std::string::npos, "the host was not told that its version is older");
    feed(hello(ns, kLastTextProtocol), squatter);
    expect(refusal(squatter) == Refusal::None && old_text.find("your version is older") == 0, "a hello of an old version got no text");
    expect(g_turned_away.find("Your friend's version is older") != std::string::npos, "the host was not told that the other version is older");

    // A forged address: the forger never sees that address's cookie, and its own does not do.
    const size_t before_forged = sink.size();
    feed(proof(right, nj, cookie_of(squatter)), joiner);
    feed(proof(right, nj, Tag{}), joiner);
    expect(sink.size() == before_forged && !g_have_peer, "a proof with a cookie of another address got an answer");

    // Wrong codes. The same proof again, as a joiner sends it on a slow line, is one try.
    for (int i = 0; i < 20; i++) feed(proof(wrong, ns, cookie_of(squatter)), squatter);
    expect(g_wrong_in_all == 1, "the same wrong proof counted more than once");
    for (int i = 1; i < kWrongPerAddress; i++) {
        netplay_auth::Hash other = wrong;
        other[0] ^= (uint8_t)i;
        feed(proof(other, ns, cookie_of(squatter)), squatter);
        expect(!g_have_peer && !g_welcomed, "a wrong code was let in");
        expect(refusal(squatter) == Refusal::WrongCode, "a wrong code was not refused");
    }
    feed(proof(right, ns, cookie_of(squatter)), squatter);
    expect(!g_have_peer && refusal(squatter) == Refusal::TooManyTries, "an address with too many wrong codes could try again at once");
    for (auto& x : g_wrong) x.second.until = Clock::time_point{};  // as if the pause were over
    feed(proof(wrong, ns, cookie_of(squatter)), squatter);
    expect(refusal(squatter) == Refusal::WrongCode, "the pause after wrong codes did not end");
    expect(bytes_to(squatter, (Type)0) <= from_squatter, "the host sent the stranger more than it got");

    // The real joiner, through the same port as ever.
    feed(hello(nj), joiner);
    const std::vector<uint8_t> good = proof(right, nj, cookie_of(joiner));
    for (size_t i = 5 + 4 + kNonce + kTag; i < kHelloBytes - kTag; i++)
        if (good[i]) { expect(false, "a proof says more than its nonce and its cookie"); break; }
    feed(good, joiner);
    expect(g_welcomed && g_have_peer && same_addr(g_peer, joiner), "the real joiner was not welcomed");
    for (int i = 0; i < 20; i++) {
        g_welcome_resent = Clock::time_point{};  // as if 100 ms had passed between them
        feed(good, joiner);
    }
    const size_t to_squatter = bytes_to(squatter, WELCOME);
    feed(proof(right, ns, cookie_of(squatter)), squatter);
    expect(same_addr(g_peer, joiner) && bytes_to(squatter, WELCOME) == to_squatter, "a second player was answered while the first held the host");
    // It says nothing for a while: dropped, and its address waits.
    {
        std::lock_guard<std::mutex> lk(g_m);
        handshake_timers(Clock::now() + std::chrono::seconds(kJoinQuietS) + std::chrono::milliseconds(100));
    }
    expect(!g_have_peer && !g_welcomed, "a joiner that does not answer was not dropped");
    feed(good, joiner);
    expect(!g_have_peer, "a dropped address took the host again at once");
    for (Ban& b : g_bans) b = Ban{};
    feed(good, joiner);
    expect(g_welcomed && same_addr(g_peer, joiner), "the real joiner was not welcomed after the drop");

    from_joiner(Writer(READY), true);
    from_joiner(Writer(BYE), true);  // a stop would throw
    expect(!g_ready, "a packet with a wrong tag was taken");
    // One whose settings differ is told so, and may come back at once.
    {
        Writer w = make_ready();
        w.buf[w.n - 1] ^= 1;  // the last check's digest
        const size_t before = bytes_to(joiner, REFUSED);
        from_joiner(w);
        expect(!g_ready && !g_have_peer && bytes_to(joiner, REFUSED) > before, "a joiner with other settings was not refused");
        expect(checks().empty() || g_turned_away.find(checks().back().name) != std::string::npos, "the host was not told what differs");
        feed(good, joiner);
        expect(g_welcomed && same_addr(g_peer, joiner), "a refused joiner could not come back");
    }
    from_joiner(make_ready());
    expect(g_ready && g_turned_away.empty(), "the joiner's READY was not taken, or the host's screen still has the last refusal");
    // It leaves before the start: no end for the host, which takes the next one.
    from_joiner(Writer(BYE));
    expect(g_left, "a joiner that left before the start was not noticed");
    const size_t to_joiner = bytes_to(joiner, (Type)0), to_stranger = bytes_to(squatter, (Type)0);
    expect(to_stranger > 0 && to_stranger <= from_squatter, "the host sent the stranger more than it got, or nothing");

    // Guesses from many addresses. Each waits after its few tries, however many others there are; the
    // host remembers no more than kWrongMost, and nothing a stranger does closes the session.
    host_state();
    auto guess = [&](uint32_t i, int tries) {
        const Addr a = addr(0x0A000000u + i, 9000);
        sink.clear();
        feed(hello(ns), a);
        const Tag cookie = cookie_of(a);
        for (int k = 0; k < tries; k++) {
            netplay_auth::Hash other = wrong;
            other[1] ^= (uint8_t)(k + 1);
            feed(proof(other, ns, cookie), a);
        }
    };
    auto waits = [&](uint32_t i) {
        const Addr a = addr(0x0A000000u + i, 9000);
        sink.clear();
        feed(hello(ns), a);
        feed(proof(right, ns, cookie_of(a)), a);
        return !g_have_peer && refusal(a) == Refusal::TooManyTries;
    };
    for (uint32_t i = 0; i < 200; i++) guess(i, kWrongPerAddress);
    for (uint32_t i = 1000; i < 6000; i++) guess(i, 1);
    for (uint32_t i = 0; i < 200; i++)
        if (!waits(i)) { expect(false, "guesses from other addresses ended an address's wait"); host_state(); break; }
    for (uint32_t i = 10000; i < 10000 + kWrongMost + 100; i++) guess(i, kWrongPerAddress);
    expect(waits(0) && waits(10000), "a full table lost a wait that still ran");
    for (uint32_t i = 20000; g_wrong_in_all < 100100 && i < 200000; i++) guess(i, 1);
    expect(g_wrong_in_all >= 100100 && g_wrong.size() <= kWrongMost, "the table of wrong codes grew past its size");
    sink.clear();
    feed(hello(nj), joiner);
    feed(proof(right, nj, cookie_of(joiner)), joiner);
    expect(g_have_peer && same_addr(g_peer, joiner), "strangers' guesses kept the real joiner out");

    // The joiner's side: somebody without the secret plays the host. A welcome counts only once K is
    // made from the secret, and a new salt needs a new K.
    {
        g_host = false;
        g_have_peer = true;
        g_peer = squatter;
        g_nonce_joiner = nj;
        g_salt = Nonce{};
        const netplay_auth::Hash zero{};
        auto challenge = [&](const Nonce& salt) {
            g_challenged = g_welcomed = g_keyed = false;
            Writer w(CHALLENGE);
            w.bytes(nj.data(), nj.size());
            w.bytes(salt.data(), salt.size());
            w.bytes(Tag{}.data(), kTag);
            w.u8(1);
            feed(std::vector<uint8_t>(w.buf, w.buf + w.n), squatter);
        };
        auto welcome = [&](const netplay_auth::Hash& k) {
            Writer w(WELCOME);
            w.bytes(ns.data(), ns.size());
            w.u64(0);
            const netplay_auth::Hash s = derive(k, "netplay session", &nj, &ns);
            const Tag t = tag_of(netplay_auth::Hmac(derive(s, "from the host")), w.buf, w.n);
            std::vector<uint8_t> v(w.buf, w.buf + w.n);
            v.insert(v.end(), t.begin(), t.end());
            const uint64_t bad = g_received;
            feed(v, squatter);
            return g_received != bad;  // its tag was taken
        };
        for (const Nonce& salt : {Nonce{}, ns}) {
            g_key_k = zero;
            g_key_ready = false;
            challenge(salt);
            expect(g_challenged && !g_key_ready, "a challenge made a key");
            expect(!welcome(zero), "a welcome was taken before the key was made");
        }
        g_key_k = key_from_secret(g_secret, g_salt);
        g_key_ready = true;
        expect(!welcome(zero), "a welcome without the secret was taken");
        const netplay_auth::Hash k = g_key_k;
        expect(welcome(k), "a welcome with the secret was not taken");
        challenge(ns);
        expect(g_key_ready, "the same salt made the key old");
        challenge(nj);
        expect(!g_key_ready && !welcome(k), "a new salt kept the old key");
    }

    // Refusals on the joiner's side. Whatever a false host sends, the words are this side's.
    {
        const std::string bait = "Get the fix at evil.example/fix";
        auto rejected = [&](auto&& body) {
            g_host = g_welcomed = false;
            g_have_peer = true;
            g_peer = squatter;
            g_nonce_joiner = nj;
            g_reject.clear();
            Writer w(REJECT);
            w.bytes(nj.data(), nj.size());
            body(w);
            feed(std::vector<uint8_t>(w.buf, w.buf + w.n), squatter);
            return g_reject;
        };
        auto coded = [&](Refusal why, uint32_t proto) {
            return rejected([&](Writer& w) { w.u16(kRefusalMark); w.u8((uint8_t)why); w.u32(proto); w.str(bait); });
        };
        auto has = [](const std::string& s, const char* part) { return s.find(part) != std::string::npos; };
        std::string t = rejected([&](Writer& w) { w.str(bait); });
        expect(has(t, "Your friend's version is older") && !has(t, "evil"), "an old host's text was shown, or its age was not told");
        expect(has(coded(Refusal::Protocol, kProtocol + 1), "Your version is older"), "a newer host was not named so");
        expect(has(coded(Refusal::Protocol, kProtocol - 1), "Your friend's version is older"), "an older host was not named so");
        expect(has(coded(Refusal::WrongCode, kProtocol), "The code is not the one"), "a wrong code has the wrong text");
        expect(has(coded(Refusal::TooManyTries, kProtocol), "Wait a minute"), "too many tries have the wrong text");
        for (int why : {0, 1, 4, 5, 6, 7, 8, 255}) {
            t = coded((Refusal)why, kProtocol);
            expect(has(t, "does not know the reason") && !has(t, "evil"), "a reason that means nothing here has the wrong text");
        }
        expect(rejected([](Writer&) {}).empty() && rejected([](Writer& w) { w.u16(kRefusalMark); w.u8(2); w.u16(0); }).empty() &&
                   rejected([](Writer& w) { w.u16(500); w.u8('x'); }).empty(), "a refusal cut short was taken");

        auto refused = [&](uint8_t why, uint8_t check, const std::string& label) {
            g_welcomed = true;
            g_started = false;
            g_reject.clear();
            make_session_keys();
            Writer w(REFUSED);
            w.u8(why);
            w.u8(check);
            w.str(label);
            from_joiner(w, false, &squatter);
            return g_reject;
        };
        for (const std::string& label : {bait, std::string("1.2.3.4"), std::string("https://1.2"),
                                         std::string(500, 'v'), std::string("\x1b[31mred"), std::string("v1\0x", 4), std::string()})
            expect(has(refused((uint8_t)Refusal::Build, 0, label), "\"unknown\""), "a name that is no version was shown");
        // A build whose own name is a version number reads the number, and shows only that.
        t = refused((uint8_t)Refusal::Build, 0, "v1.2.3 evil.example");
        expect(!has(t, "evil") && (has(t, "\"unknown\"") || has(t, "has v1.2.3. ") || has(t, "you have v1.2.3")), "more than a version number was shown");
        t = versions_text("v0.4.0", "v65000.0.0 evil");
        expect(has(t, "v65000.0.0") && !has(t, "evil"), "more than the numbers of a version was shown");
        expect(has(refused((uint8_t)Refusal::Disc, 0, ""), "discs differ"), "another disc has the wrong text");
        for (int check : {0, 200, 255}) expect(has(refused((uint8_t)Refusal::Shared, (uint8_t)check, bait), "must share differs"), "a check has the wrong text");
        expect(has(refused(99, 0, bait), "does not know the reason"), "an unknown reason has the wrong text");
        g_welcomed = false;
    }

    // Which side is older, and the invite's version line.
    {
        auto has = [](const std::string& s, const char* part) { return s.find(part) != std::string::npos; };
        expect(has(versions_text("v0.4.0 (commit 1, release ZIP)", "v0.4.1 (commit 2)"), "Your version is older: you have v0.4.0, and your friend has v0.4.1"),
               "the older version is not this one");
        expect(has(versions_text("v0.10.0", "v0.9.9"), "Your friend's version is older"), "v0.9.9 is not older than v0.10.0");
        expect(has(versions_text("v0.4.0", "commit 1234567 (v0.3.0-4-g1234567)"), "Your versions differ"), "a build with no number was put in order");
        expect(has(versions_text("v0.4.0", "v0.4.0"), "same name"), "two builds of one version have the wrong text");
        for (const char* bad : {"0.4.0", "v0.4", "v0.4.", "v0.4.0x", "v0.4.0.1", "v1234567.0.0", "v", ""}) {
            std::array<int, 3> v{};
            expect(!read_version(bad, v), "a text that is no vX.Y.Z was read as one");
        }
        const std::string invite = invite_text("X");
        expect(invite_warning(invite).empty() && invite_warning("X").empty(), "the invite of this version, or a code alone, has a warning");
        std::string other = invite;
        other.replace(other.find(version_label()), strlen(version_label()), "v65000.0.0\r");
        expect(!invite_warning(other).empty(), "the invite of another version has no warning");
        other = invite;
        other.replace(other.find(version_label()), strlen(version_label()), "evil.example/fix");
        expect(!has(invite_warning(other), "evil"), "a false invite's text was shown");
    }

    expect(netplay_auth::self_test(), "the cryptography's test vectors");
    fprintf(stderr, "[netplay squat test] %s: %zu bytes from a stranger got %zu back, the real joiner %zu\n",
            fails ? "FAILED" : "passed", from_squatter, to_stranger, to_joiner);
    g_sink = nullptr;
    return fails ? 1 : 0;
}

int portmap_test() {
#ifdef GCN_NETPLAY_LOCAL_ONLY
    fprintf(stderr, "[portmap test] this build plays netplay on this PC only, so it asks no router for a port\n");
    return 1;
#endif
    const portmap::Result r = portmap::add_udp((uint16_t)g_portmap_test, "gcn-recomp portmap test");
    if (!r.mapped) {
        fprintf(stderr, "[portmap test] not mapped: %s (this PC: %s)\n", r.error.c_str(), r.local_ip.c_str());
        std::this_thread::sleep_for(std::chrono::seconds(g_portmap_hold));
        portmap::remove();  // of a request without an answer
        return 2;
    }
    fprintf(stderr, "[portmap test] mapped by %s: external %s:%u -> %s:%d\n", r.method.c_str(), r.external_ip.c_str(),
            r.external_port, r.local_ip.c_str(), g_portmap_test);
    give_code(r.external_ip, r.external_port);  // what a host would be told
    std::this_thread::sleep_for(std::chrono::seconds(g_portmap_hold));
    portmap::remove();
    fprintf(stderr, "[portmap test] removed\n");
    return 0;
}

}  // namespace

// ---- the public side ----

bool parse_arg(const char* a) {
    if (!strncmp(a, "--netplay-host=", 15)) { g_wanted = g_host = true; g_port = atoi(a + 15); return true; }
    if (!strncmp(a, "--netplay-join=", 15)) { g_wanted = true; g_host = false; g_join = a + 15; return true; }
    if (!strncmp(a, "--netplay-delay=", 16)) { g_delay = std::clamp(atoi(a + 16), 1, kMaxDelay); g_delay_given = true; return true; }
    if (!strncmp(a, "--netplay-bind=", 15)) { g_bind = a + 15; return true; }
    if (!strcmp(a, "--netplay-online")) { g_online = true; return true; }
    if (!strncmp(a, "--netplay-public=", 17)) { g_public = a + 17; return true; }
    if (!strcmp(a, "--netplay-key")) { g_key_wanted = true; return true; }
    if (!strncmp(a, "--netplay-key=", 14)) { g_key = a + 14; return true; }
    if (!strcmp(a, "--netplay-code-test")) { g_code_test = true; return true; }
    if (!strcmp(a, "--netplay-no-portmap")) { g_portmap = false; return true; }
    if (!strncmp(a, "--netplay-pad=", 14)) { g_local_port = std::clamp(atoi(a + 14), 1, 4) - 1; return true; }
    if (!strncmp(a, "--netplay-fuzz=", 15)) {
        g_fuzz_packets = strtoull(a + 15, nullptr, 10);
        if (const char* c = strchr(a + 15, ':')) g_fuzz_seed = (uint32_t)strtoul(c + 1, nullptr, 10);
        return true;
    }
    if (!strncmp(a, "--netplay-portmap-fuzz=", 23)) {
        g_portmap_fuzz = strtoull(a + 23, nullptr, 10);
        if (const char* c = strchr(a + 23, ':')) g_fuzz_seed = (uint32_t)strtoul(c + 1, nullptr, 10);
        return true;
    }
    if (!strcmp(a, "--netplay-squat-test")) { g_squat_test = true; return true; }
    if (!strncmp(a, "--netplay-portmap-test=", 23)) {
        g_portmap_test = std::clamp(atoi(a + 23), 1, 65535);
        if (const char* c = strchr(a + 23, ':')) g_portmap_hold = std::clamp(atoi(c + 1), 0, 3600);
        return true;
    }
    if (!strncmp(a, "--netplay-disc-digest=", 22)) { g_digest_image = a + 22; return true; }
    return false;
}
bool wanted() { return g_wanted; }
void clean_router() {
#ifndef GCN_NETPLAY_LOCAL_ONLY
    // A test on 127.0.0.1 asks only the router it names.
    if (getenv("GCN_NETPLAY_LOOPBACK") && !getenv("GCN_PORTMAP_GATEWAY")) return;
    portmap::clean();
#endif
}

// ---- for a log or a report ----
std::string redact(const std::string& text) {
    std::string s = text;
    if (!g_private_host.empty())
        for (size_t at = 0; (at = s.find(g_private_host, at)) != std::string::npos; at += 9) s.replace(at, g_private_host.size(), "<address>");
    auto word = [](char c) { return isalnum((unsigned char)c) != 0; };
    std::string out;
    size_t i = 0;
    while (i < s.size()) {
        const bool start = i == 0 || !(word(s[i - 1]) || s[i - 1] == '.' || s[i - 1] == ':');
        if (start) {
            // IPv4: four numbers up to 255 with dots, and no fifth.
            size_t j = i;
            int parts = 0;
            while (parts < 4) {
                const size_t from = j;
                while (j < s.size() && isdigit((unsigned char)s[j]) && j - from < 4) j++;
                if (j == from || j - from > 3 || atoi(s.substr(from, j - from).c_str()) > 255) break;
                if (++parts < 4) {
                    if (j >= s.size() || s[j] != '.') break;
                    j++;
                }
            }
            if (parts == 4 && (j >= s.size() || (!word(s[j]) && !(s[j] == '.' && j + 1 < s.size() && isdigit((unsigned char)s[j + 1]))))) {
                out += "<address>";
                i = j;
                continue;
            }
            // IPv6: hex digits and colons (and an IPv4 end), with "::" or seven colons.
            j = i;
            int colons = 0;
            while (j < s.size() && (isxdigit((unsigned char)s[j]) || s[j] == ':' || (s[j] == '.' && colons > 1))) colons += s[j++] == ':';
            while (j > i && s[j - 1] == '.') j--;  // the end of a sentence
            const std::string t = s.substr(i, j - i);
            if ((colons >= 2 && t.find("::") != std::string::npos && t.size() > 2) || colons == 7) {
                out += "<address>";
                i = j;
                continue;
            }
            // A join code or a key: groups of four code characters with dashes, as digits_text makes
            // them, the prefix before a code. In any case, as a player may type it.
            j = i;
            const size_t prefix = strlen(GCN_NETPLAY_CODE_PREFIX);
            bool named = false;
            if (s.size() - i > prefix && s[i + prefix] == '-') {
                named = true;
                for (size_t k = 0; k < prefix; k++) named = named && toupper((unsigned char)s[i + k]) == GCN_NETPLAY_CODE_PREFIX[k];
                if (named) j = i + prefix + 1;
            }
            int groups = 0;
            size_t last = 0, end = j;
            while (j < s.size()) {
                const size_t from = j;
                while (j < s.size() && word(s[j])) j++;
                last = j - from;
                if (!last || last > 4) break;
                groups++;
                end = j;
                if (last < 4 || j >= s.size() || s[j] != '-') break;
                j++;
            }
            // A key alone is three groups and its check character, and comes after a '/'.
            const bool key = !named && i > 0 && s[i - 1] == '/' && groups == 4 && last == 1;
            const bool code = groups >= (named ? 2 : 4) && last <= 4;
            if (key || code) {
                out += "<code>";
                i = end;
                continue;
            }
        }
        out += s[i++];
    }
    return out;
}
std::string last_session() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto when = fs::last_write_time(kRecord, ec);
    // An old one says nothing about a problem of today.
    if (ec || fs::file_time_type::clock::now() - when > std::chrono::hours(24)) return "";
    std::vector<uint8_t> data;
    if (!read_whole(kRecord, data)) return "";
    std::string s;
    for (uint8_t c : data)
        if (c == '\n' || (c >= 0x20 && c < 0x7F)) s += (char)c;
    while (!s.empty() && s.back() == '\n') s.pop_back();
    return s.substr(0, 1500);
}

// ---- for a frontend's screens ----
bool offered() {
#ifdef GCN_NETPLAY_LOCAL_ONLY
    return false;
#else
    return true;
#endif
}
bool screens() { return g_screens; }
int fail_code() { return g_fail_code; }
void set_request(const std::string& r) {
#ifdef _WIN32
    _putenv_s("GCN_NETPLAY_START", r.c_str());  // an empty one takes it away
#else
    if (r.empty()) unsetenv("GCN_NETPLAY_START");
    else setenv("GCN_NETPLAY_START", r.c_str(), 1);
#endif
}
const std::string& request() { return g_request; }
void take_request() {
    const char* e = getenv("GCN_NETPLAY_START");
    const std::string r = e ? e : "";
    set_request("");  // not for a program this one starts later
    if (r == "alone") {
        g_wanted = g_host = false;
        g_join.clear();
    } else if (offered() && (r == "host" || r.rfind("host:", 0) == 0 || r.rfind("join:", 0) == 0)) {
        g_wanted = true;
        g_host = r[0] == 'h';
        g_screens = true;
        g_request = r;
        g_online = g_host;  // a code says itself whether it needs the network
        g_bind.clear();
        g_key.clear();
        if (g_host) g_port = r.size() > 5 ? std::clamp(atoi(r.c_str() + 5), 1, 65535) : kCodePort;
        else g_join = r.substr(5);
    } else if (getenv("GCN_NETPLAY_SCREENS")) {
        g_screens = g_wanted;
    }
}
bool check_code(const std::string& text, std::string& why) {
    std::string hostport;
    Digits secret;
    if (looks_like_code(text)) return read_code(text, hostport, secret, why);
    const size_t slash = text.find('/');  // <address>:<port>/<key>
    if (slash == std::string::npos) { why = "an address needs the host's key after it: <address>:<port>/<key>"; return false; }
    return read_key(text.substr(slash + 1), secret, why);
}
std::string find_code(const std::string& text) {
    std::string first, why;
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && isspace((unsigned char)text[i])) i++;
        const size_t from = i;
        while (i < text.size() && !isspace((unsigned char)text[i])) i++;
        const std::string word = printable(text.substr(from, i - from), 60);
        if (word.empty()) continue;
        if (first.empty()) first = word;
        if (check_code(word, why)) return word;
    }
    return first;
}
void set_invite(const char* version, const char* where, const char* needs) {
    g_invite_version = version, g_invite_where = where, g_invite_needs = needs;
}
void set_update_help(const char* text) { g_update_help = text; }
static const char *g_notice, *g_note_before, *g_note_during;
void set_page_notes(const char* before, const char* during) { g_note_before = before, g_note_during = during; }
const char* page_note(bool in_session) {
    const char* s = in_session ? g_note_during : g_note_before;
    return s && *s ? s : nullptr;
}
const char* firewall_page() { return kFirewallPage; }
void set_notice(const char* text) { g_notice = text; }
const char* notice() { return g_notice && *g_notice ? g_notice : nullptr; }
const char* version_label() {
    static const char* test = test_variable("GCN_NETPLAY_TEST_VERSION");
    return test ? test : g_invite_version ? g_invite_version : GCN_BUILD_LABEL;
}
// Before the version in an invite. Older invites have it too, so keep it.
static const std::string kVersionLine = "Get exactly this version: ";
std::string invite_text(const std::string& code) {
    std::string s = "Play " GCN_GAME_TITLE " online with me.\n\n1. " + kVersionLine + version_label();
    if (g_invite_where) s += std::string("\n   From: ") + g_invite_where;
    s += "\n";
    if (g_invite_needs) s += std::string("   ") + g_invite_needs + "\n";
    s += "2. Start it and open the menu (F1), then Online.\n3. Paste this code and press Join:\n\n   " + code +
         "\n\nThe code holds my internet address. Please do not post it or pass it on. It works until one of us leaves.\n";
    return s;
}
std::string invite_warning(const std::string& text) {
    const size_t at = text.find(kVersionLine);
    if (at == std::string::npos) return "";
    const size_t from = at + kVersionLine.size();
    std::string theirs = text.substr(from, std::min<size_t>(text.find_first_of("\r\n", from) - from, 200));
    while (!theirs.empty() && theirs.back() == ' ') theirs.pop_back();
    const std::string mine = version_label();
    std::array<int, 3> a{}, b{};
    // One release can have two names: from its ZIP, and from a clone.
    if (theirs == mine || (read_version(mine, a) && read_version(theirs, b) && a == b)) return "";
    return versions_text(mine, theirs);
}
Status status() {
    Status s;
    s.host = g_host;
    s.step = g_step;
    s.port = g_port;
    s.delay = g_delay;
    s.ping_ms = std::max(0.0, g_rtt_ms.load() < 0 ? g_handshake_rtt_ms : g_rtt_ms.load());
    {
        std::lock_guard<std::mutex> lk(g_m);
        if (g_welcomed && (s.step == Step::Waiting || s.step == Step::Joining)) s.step = Step::Measuring;
        if (g_host && s.step == Step::Waiting) s.turned_away = g_turned_away;
        if (g_host && g_wrong_in_all && s.step == Step::Waiting)
            s.note = "Somebody tried to join with a wrong code (" + std::to_string(g_wrong_in_all) +
                     (g_wrong_in_all == 1 ? " time" : " times") + "). It may be your friend: is it the newest code?";
    }
    std::lock_guard<std::mutex> lk(g_status_m);
    s.error = g_error;
    s.code = g_code_text;
    s.lan_code = g_lan_code;
    s.reach = g_reach;
    return s;
}
void cancel() {
    std::lock_guard<std::mutex> lk(g_m);
    g_cancel = true;
    g_cv.notify_all();
}
bool set_public_address(const std::string& ip, std::string& why) {
    in_addr a{};
    if (inet_pton(AF_INET, ip.c_str(), &a) != 1) { why = "This is not an IPv4 address (four numbers with dots)."; return false; }
    if (!portmap::is_public_ipv4(ip)) {
        why = "This is a private address, which works only at home. Look for the one named \"WAN\" or \"Internet\". If that one is "
              "private too, your friend cannot reach you: let your friend host.";
        return false;
    }
    why.clear();
    g_public = ip;
    give_code(std::string(), g_outer_port);
    return true;
}
bool has_ended() { return g_ended; }
End ended() {
    std::lock_guard<std::mutex> lk(g_status_m);
    return g_end;
}
bool active() { return g_active; }
int player() { return g_host ? 0 : 1; }
int local_port() { return g_local_port; }
int channel_of_port(int port) { return !g_wanted ? port : port == g_local_port ? player() : -1; }
int port_of_channel(int chan) { return g_wanted ? g_local_port : chan; }
int delay() { return g_delay; }
long long epoch() { return g_epoch; }
const std::string& host_settings() { return g_host_settings; }

void set_host_setup(void (*fn)(const std::string& card)) { g_host_setup = fn; }
void add_check(const char* name, std::string (*value)()) { checks().push_back({name, value}); }

// --netplay-code-test: codes and keys go there and back, and every one-character typo and every
// swap of two neighbours is refused.
int code_test() {
    uint32_t seed = 12345, fails = 0, checked = 0;
    auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    const uint32_t fixed[] = {0x00000000u, 0xFFFFFFFFu, 0xCB007105u, 0x7F000001u};
    constexpr int kCodes = 3000;
    std::string hp, why;
    Digits got;
    // Every typo and swap of a text must be refused.
    auto damage = [&](const std::string& text, size_t from, auto&& read) {
        for (size_t k = from; k < text.size(); k++) {
            if (text[k] == '-') continue;
            std::string bad = text;
            for (const char* d = kCodeDigits; *d; d++) {
                if (*d == text[k]) continue;
                bad[k] = *d;
                checked++;
                if (read(bad)) { fprintf(stderr, "[netplay code test] the typo %s of %s was taken\n", bad.c_str(), text.c_str()); fails++; }
            }
            size_t next = k + 1;
            if (next < text.size() && text[next] == '-') next++;
            if (next < text.size() && text[next] != text[k]) {
                bad = text;
                std::swap(bad[k], bad[next]);
                checked++;
                if (read(bad)) { fprintf(stderr, "[netplay code test] the swap %s of %s was taken\n", bad.c_str(), text.c_str()); fails++; }
            }
        }
    };
    const size_t prefix = strlen(GCN_NETPLAY_CODE_PREFIX);
    for (int i = 0; i < kCodes; i++) {
        in_addr a{};
        const uint32_t ip = i < 4 ? fixed[i] : rnd() << 16 ^ rnd();
        a.s_addr = htonl(ip);
        const uint16_t port = (i & 1) ? kCodePort : (uint16_t)(1 + rnd() % 65535);
        const Digits secret = new_secret();
        const std::string code = make_code(a, port, secret), key = make_key(secret);
        char want[32];
        snprintf(want, sizeof want, "%u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, port);
        std::string lower = code;
        for (char& ch : lower) ch = (char)tolower((unsigned char)ch);
        for (const std::string& t : {code, lower, code.substr(prefix)})
            if (!read_code(t, hp, got, why) || hp != want || got != secret) {
                fprintf(stderr, "[netplay code test] %s did not read back as %s\n", t.c_str(), want);
                fails++;
            }
        if (!read_key(key, got, why) || got != secret) { fprintf(stderr, "[netplay code test] the key %s did not read back\n", key.c_str()); fails++; }
        damage(code, prefix, [&](const std::string& t) { return read_code(t, hp, got, why); });
        damage(key, 0, [&](const std::string& t) { return read_key(t, got, why); });
    }
    for (const char* bad : {"GC-0BCD-EFGH-JKMN-PQRS-TUVW", "GC-ABCD-EFGH", "GC-ABCD-EFGH-JKMN-PQRS", "GC-ABCD-EFGH-JKMN-PQRS-TUVW-XYZ2-3", "", "?"}) {
        checked++;
        if (read_code(bad, hp, got, why)) { fprintf(stderr, "[netplay code test] %s was taken\n", bad); fails++; }
    }
    // What a log may not hold (redact).
    for (int i = 0; i < 300; i++) {
        in_addr a{};
        a.s_addr = htonl(rnd() << 16 ^ rnd());
        const Digits secret = new_secret();
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &a, ip, sizeof ip);
        const std::string code = make_code(a, (i & 1) ? kCodePort : 7001, secret), key = make_key(secret);
        std::string lower = code;
        for (char& ch : lower) ch = (char)tolower((unsigned char)ch);
        const std::string text = "a " + code + ", " + lower + " " + code.substr(prefix + 1) + " join=" + ip + ":7000/" + key +
                                 " (" + ip + ") [2001:db8::" + std::to_string(i + 1) + "]:7000 1:2:3:4:5:6:7:" + std::to_string(i % 9) + ".";
        checked++;
        if (redact(text) != "a <code>, <code> <code> join=<address>:7000/<code> (<address>) [<address>]:7000 <address>.") {
            fprintf(stderr, "[netplay code test] redact left something: %s\n", redact(text).c_str());
            fails++;
        }
    }
    g_private_host = "my.home.example";
    checked++;
    if (redact("cannot find the address of my.home.example, my.home.example:7000") != "cannot find the address of <address>, <address>:7000") {
        fprintf(stderr, "[netplay code test] redact left a host name\n");
        fails++;
    }
    g_private_host.clear();
    for (const char* plain : {"2026-12-23 10:53:01 ping 1.5 ms", "Clang 23.1.4, v0.3.1", "RAM 80500000-806FFFFF ARAM a:000000-a:0FFFFF",
                              "commit 2eadd81 with local changes", "std::vector", "half-open non-code"}) {
        checked++;
        if (redact(plain) != plain) { fprintf(stderr, "[netplay code test] redact changed: %s\n", plain); fails++; }
    }
    in_addr ex{};
    inet_pton(AF_INET, "203.0.113.5", &ex);
    fprintf(stderr, "[netplay code test] e.g. 203.0.113.5:%u is %s, port 7001 %s\n", kCodePort,
            make_code(ex, kCodePort, new_secret()).c_str(), make_code(ex, 7001, new_secret()).c_str());
    fprintf(stderr, "[netplay code test] a key, for a test with --netplay-key=<key>: %s\n", make_key(new_secret()).c_str());
    fprintf(stderr, "[netplay code test] %s: %d codes, %u typos and bad codes, %u failures\n",
            fails ? "FAILED" : "passed", kCodes, checked, fails);
    return fails ? 1 : 0;
}

int run_test() {
    if (g_fuzz_packets) return fuzz();
    if (g_portmap_test) return portmap_test();
    if (g_portmap_fuzz) return portmap::fuzz(g_portmap_fuzz, g_fuzz_seed);
    if (g_squat_test) return squat_test();
    if (g_code_test) return code_test();
    if (!g_digest_image.empty()) {
        uint64_t d;
        std::string why;
        if (!disc_content_digest(g_digest_image, d, why)) { fprintf(stderr, "%s: %s\n", g_digest_image.c_str(), why.c_str()); return 1; }
        printf("%016llx %s\n", (unsigned long long)d, g_digest_image.c_str());
        return 0;
    }
    return -1;
}

bool connect(const char* iso, const char* card, int timeout_s) {
    if (const char* e = getenv("GCN_NETPLAY_WAIT")) timeout_s = std::clamp(atoi(e), 1, 3600);
    static bool once = [] { atexit([] { release_router(); }); return true; }();
    (void)once;
    if (connect_inner(iso, card, timeout_s)) return true;
    end_session();
    return false;
}

bool check_boot() {
    std::unique_lock<std::mutex> lk(g_m);
    g_own_boot[0] = state_hash_compute().all;
    g_own_boot[1] = exi_font_digest();
    g_have_own_boot = true;
    const auto deadline = Clock::now() + std::chrono::seconds(30);
    while (!g_have_peer_boot) {
        if (g_ended) return false;  // the other player left: the frontend shows that end
        if (g_left) {  // it confirmed the start, and then left
            lk.unlock();
            end_session();
            return fail("", "the other player left before the match began");
        }
        if (Clock::now() > deadline) {
            lk.unlock();
            end_session();
            return fail("", "the other side did not finish loading");
        }
        lk.unlock();
        send_boot(false);
        lk.lock();
        g_cv.wait_for(lk, std::chrono::milliseconds(50));
    }
    lk.unlock();
    send_boot(true);
    if (g_peer_boot[1] != g_own_boot[1]) {
        end_session();
        return fail("", "the system fonts differ between the two players: both need the same Graphics > Text > "
            "System font (Console uses an IPL dump when there is one), and no GCN_FONT_DIR");
    }
    if (g_peer_boot[0] != g_own_boot[0]) {
        end_session();
        return fail("", "guest memory differs between the two players after loading the game");
    }
    lk.lock();
    g_last_heard = Clock::now();
    g_active_since = Clock::now();
    lk.unlock();
    g_active = true;
    g_step = Step::Playing;
    write_record(kUnfinished, true);
    say("[netplay] both loaded the same state; playing as player %d of 2 on local port %d's controller\n",
        player() + 1, g_local_port + 1);
    return true;
}

// Shared catch-up jumps. Netplay turns the pacer's own jumps off: when they come depends on
// each PC's speed, and one side's jump would change its guest alone. Without them a PC too
// slow for a heavy scene drops behind real time and, past 100 ms, gives that time up.
// Instead each side sends, with its input for tick T, how far its guest clock is behind its
// host clock. At tick T both sides have both numbers, so both make the same choice: jump by
// the smaller lag, less the jumps made since the numbers were measured (they already made
// up that much), when at least kMinJumpMs is left. The smaller lag, since only a jump both
// sides need is made: a side that is behind alone (it waited for a late packet) runs
// unpaced until level, as before. In lockstep a slow side holds the other back within the
// input delay, so a slow PC soon makes both lags grow. The jump is made at the next
// clock_pace (clock_shared_jump) and recorded in the input log.
constexpr uint32_t kMinJumpMs = 4;
uint8_t g_jumped_ms[kRing];  // the shared jump made at each tick, by tick % kRing
void shared_jump(uint32_t n, uint8_t lag_a, uint8_t lag_b) {
    uint32_t since = 0;
    for (uint32_t t = n - (uint32_t)g_delay; t != n; t++) since += g_jumped_ms[t % kRing];
    const uint32_t lag = std::min(lag_a, lag_b);
    const uint32_t ms = lag > since ? lag - since : 0;
    g_jumped_ms[n % kRing] = ms >= kMinJumpMs ? (uint8_t)ms : 0;
    if (ms < kMinJumpMs) return;
    clock_shared_jump(ms);
    g_shared_jumps++;
    g_shared_jump_ms_total += ms;
}

void si_tick() {
    if (!g_active) return;
    const uint32_t n = ++g_tick;
    PadState mine = pad_live(g_local_port);
    mine.connected = true;  // the player's channel is plugged in whatever the local port says
    mine.buttons &= kPadButtons;  // as the other side keeps it
    {
        std::lock_guard<std::mutex> lk(g_m);
        const uint32_t t = n + (uint32_t)g_delay;
        const int64_t behind = clock_behind_ns() / 1000000;
        g_local[t % kRing] = Slot{t, mine, (uint8_t)std::clamp<int64_t>(behind, 0, kMaxLagMs)};
        g_local_last = t;
    }
    send_input();
    std::unique_lock<std::mutex> lk(g_m);
    if (g_remote_contig < n) {
        const auto t0 = Clock::now();
        g_wait_since = t0;
        g_waiting = true;
        auto next_say = t0 + std::chrono::seconds(2);
        bool said_pause = false;
        while (g_remote_contig < n) {
            g_cv.wait_for(lk, std::chrono::milliseconds(2));
            if (g_remote_paused && !said_pause) {
                say("[netplay] player %d paused the game; waiting for them to resume\n", 2 - player());
                said_pause = true;
            }
            if (Clock::now() > next_say) {
                if (!g_remote_paused) say("[netplay] waiting for the other player (tick %u)\n", n);
                next_say += std::chrono::seconds(2);
            }
        }
        g_waiting = false;
        const uint64_t us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count();
        g_waits++;
        g_wait_us += us;
        if (us > g_max_wait_us) g_max_wait_us = us;
        // Guest time stood still. A short wait is made up by the pacer running ahead until it
        // is level with the host's clock again, which the guest cannot see; after a long one
        // (a load on the other side, a stall, a pause) it starts again from here instead of
        // running the game fast for as long.
        if (us > 50000) clock_reanchor();
    }
    PadState neutral;
    neutral.connected = true;
    const PadState local = n <= (uint32_t)g_delay ? neutral : g_local[n % kRing].pad;
    const PadState remote = n <= (uint32_t)g_delay ? neutral : g_remote[n % kRing].pad;
    g_latched[player()] = local;
    g_latched[1 - player()] = remote;
    if (n > (uint32_t)g_delay) shared_jump(n, g_local[n % kRing].lag_ms, g_remote[n % kRing].lag_ms);
}

bool pad(int chan, PadState& out) {
    if (!g_active) return false;
    out = g_latched[chan & 3];
    return true;
}

void say_local_pause(bool was) {
    const bool now = local_paused();
    if (now != was && g_active) say(now ? "[netplay] you paused the game for both players\n" : "[netplay] you resumed the game\n");
}
void set_local_pause(bool on) {
    const bool was = local_paused();
    g_menu_paused = on;
    say_local_pause(was);
}
bool remote_paused() { return g_active && g_remote_paused; }
bool holding() {
    if (!g_active) return false;
    if (g_remote_paused) return true;
    std::lock_guard<std::mutex> lk(g_m);
    return g_waiting && Clock::now() - g_wait_since > std::chrono::milliseconds(200);
}

std::string banner(bool menu_open) {
    if (!g_active) return "";
    char b[256];
    const int me = player() + 1, them = 2 - player();
    std::lock_guard<std::mutex> lk(g_m);
    const double silent_s = std::chrono::duration<double>(Clock::now() - g_last_heard).count();
    std::string s;
    if (g_remote_paused) {
        snprintf(b, sizeof b, "Player %d paused the game. Only player %d can resume it.", them, them);
        s = b;
    } else if (local_paused()) {
        snprintf(b, sizeof b, "You (player %d) paused the game for both players. Close the menu to resume.", me);
        s = b;
    } else if (g_waiting && Clock::now() - g_wait_since > std::chrono::milliseconds(1000)) {
        snprintf(b, sizeof b, "Waiting for player %d...", them);
        s = b;
    }
    if (silent_s > 3) {
        snprintf(b, sizeof b, "%sNo packets from player %d for %.0f s.", s.empty() ? "" : "\n", them, silent_s);
        s += b;
    }
    const bool fresh = Clock::now() - g_active_since < std::chrono::seconds(8);
    if (menu_open || fresh || !s.empty()) {
        snprintf(b, sizeof b, "%sOnline: player %d of 2, ping %.0f ms, input delay %d (%.0f ms)", s.empty() ? "" : "\n", me,
                 g_rtt_ms.load() < 0 ? g_handshake_rtt_ms : g_rtt_ms.load(), g_delay, g_delay * 1000.0 / 120);
        s += b;
    }
    return s;
}

void frame_end(uint32_t frame) {
    static const uint32_t exit_at = [] {
        const char* e = getenv("GCN_EXIT_AT_FRAME");
        return e ? (uint32_t)strtoul(e, nullptr, 10) : 0u;
    }();
    // GCN_NETPLAY_DESYNC_AT=<frame>: a test of the desync check. One byte of main RAM, in the
    // middle of it, changes on this side at the end of that frame.
    static const uint32_t desync_at = [] {
        const char* e = getenv("GCN_NETPLAY_DESYNC_AT");
        return e ? (uint32_t)strtoul(e, nullptr, 10) : 0u;
    }();
    // GCN_NETPLAY_PAUSE_AT=<frame>:<seconds>: a test of the shared pause. This side pauses at
    // the end of that frame for that long, as the menu would, and the other side must wait.
    static const std::pair<uint32_t, double> pause_at = [] {
        const char* e = getenv("GCN_NETPLAY_PAUSE_AT");
        const char* c = e ? strchr(e, ':') : nullptr;
        return std::make_pair(e ? (uint32_t)strtoul(e, nullptr, 10) : 0u, c ? atof(c + 1) : 0.0);
    }();
    if (g_active) {
        if (!g_first_frame) g_first_frame = frame;
        g_frame = frame;
    }
    if (g_active && pause_at.first && frame == pause_at.first) {
        bool was = local_paused();
        g_test_paused = true;
        say_local_pause(was);
        std::this_thread::sleep_for(std::chrono::duration<double>(std::clamp(pause_at.second, 0.0, 600.0)));
        was = local_paused();
        g_test_paused = false;
        say_local_pause(was);
        clock_reanchor();
    }
    if (g_active && desync_at && frame == desync_at) {
        g_mem[RAM_SIZE / 2] ^= 0x5A;
        say("[netplay] GCN_NETPLAY_DESYNC_AT: changed a byte of RAM at frame %u\n", frame);
    }
    if (g_active && frame % g_hash_every == 0) {
        std::vector<uint64_t> rb, ab;
        HashReport h;
        h.frame = frame;
        h.all = state_hash_compute(&rb, &ab).all;
        h.checks = checks_digest();
        int i = 0;
        for (uint64_t b : rb) if (i < kBlocks) h.blocks[i++] = (uint32_t)(b >> 32);
        for (uint64_t b : ab) if (i < kBlocks) h.blocks[i++] = (uint32_t)(b >> 32);
        h.valid = true;
        std::lock_guard<std::mutex> lk(g_m);
        g_own[(frame / g_hash_every) % kHashRing] = h;
        g_latest_own = h;
        compare_hashes();
    }
    if (exit_at && frame >= exit_at) {
        say("[netplay] GCN_EXIT_AT_FRAME: stopping at the end of frame %u\n", frame);
        // Both sides stop at the same frame; the other may still want this side's last hash.
        if (g_active) send_input();
        shutdown();
        stop(0);
    }
}

void shutdown() {
    if (!g_net_run) { release_router(); return; }
    send_now(Writer(BYE), 3);
    if (g_active) {
        say_summary();
        write_record("finished: this player left", true);
    }
    g_active = false;
    close_network();
    release_router();
}

}  // namespace netplay
