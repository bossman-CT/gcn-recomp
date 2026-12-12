// Netplay in delay-based lockstep. See netplay.h.
#include "netplay.h"
#include "runtime.h"
#include "platform.h"
#include "settings.h"
#include "input_log.h"
#include "hw/memcard.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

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
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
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
constexpr uint32_t kProtocol = 1;
enum Type : uint8_t { HELLO = 1, REJECT, WELCOME, CARD, CARD_ACK, READY, BOOT, INPUT, DESYNC, BYE };
constexpr int kTicksPerHash = 60;          // submitted frames between state hashes (GCN_NETPLAY_HASH_EVERY)
constexpr int kMaxDelay = 30;              // ticks
constexpr size_t kMaxPacket = 1400;
constexpr uint32_t kCardChunk = 1024;
constexpr uint32_t kCardWindow = 32;       // chunks in flight
constexpr int kRing = 1024;                // ticks of input kept, each side
constexpr int kHashRing = 8;
constexpr int kBlocks = (RAM_SIZE + ARAM_SIZE) / 0x100000;
constexpr int kPeerTimeoutS = 20;          // no packet for this long: the other side is gone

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
    uint64_t done() {
        memset(tail + ntail, 0, 32 - ntail);
        if (ntail) block(tail);
        uint64_t h = rotl(a, 1) + rotl(b, 7) + rotl(c, 12) + rotl(d, 18) + len;
        h ^= h >> 33; h *= P2; h ^= h >> 29; h *= P3; h ^= h >> 32;
        return h;
    }
};
uint64_t digest_of(const std::string& s) { Digest d; d.add(s.data(), s.size()); return d.done(); }

struct Writer {
    uint8_t buf[kMaxPacket];
    size_t n = 0;
    explicit Writer(Type t) { u32(kMagic); u8(t); }
    void u8(uint8_t v) { if (n < sizeof buf) buf[n++] = v; }
    void u16(uint16_t v) { u8((uint8_t)v); u8((uint8_t)(v >> 8)); }
    void u32(uint32_t v) { u16((uint16_t)v); u16((uint16_t)(v >> 16)); }
    void u64(uint64_t v) { u32((uint32_t)v); u32((uint32_t)(v >> 32)); }
    void bytes(const void* p, size_t k) { k = std::min(k, sizeof buf - n); memcpy(buf + n, p, k); n += k; }
    void str(const std::string& s) { const uint16_t k = (uint16_t)std::min<size_t>(s.size(), 1000); u16(k); bytes(s.data(), k); }
    void pad(const PadState& p) {
        u8(p.connected ? 1 : 0); u16(p.buttons);
        u8(p.stick_x); u8(p.stick_y); u8(p.cstick_x); u8(p.cstick_y); u8(p.trig_l); u8(p.trig_r);
    }
};
struct Reader {
    const uint8_t* p;
    size_t n, i = 0;
    bool ok = true;
    Reader(const uint8_t* p_, size_t n_) : p(p_), n(n_) {}
    bool need(size_t k) { if (i + k > n) ok = false; return ok; }
    uint8_t u8() { return need(1) ? p[i++] : 0; }
    uint16_t u16() { const uint16_t lo = u8(); return (uint16_t)(lo | (u8() << 8)); }
    uint32_t u32() { const uint32_t lo = u16(); return lo | ((uint32_t)u16() << 16); }
    uint64_t u64() { const uint64_t lo = u32(); return lo | ((uint64_t)u32() << 32); }
    const uint8_t* bytes(size_t k) { if (!need(k)) return nullptr; const uint8_t* q = p + i; i += k; return q; }
    std::string str() { const uint16_t k = u16(); const uint8_t* q = bytes(k); return q ? std::string((const char*)q, k) : std::string(); }
    PadState pad() {
        PadState s;
        s.connected = u8() != 0; s.buttons = u16();
        s.stick_x = u8(); s.stick_y = u8(); s.cstick_x = u8(); s.cstick_y = u8(); s.trig_l = u8(); s.trig_r = u8();
        return s;
    }
};

// ---- configuration (the command line) ----
bool g_wanted, g_host;
int g_port;
std::string g_join;          // address:port
int g_delay = 2;
// The local address the socket is bound to. Loopback by default: a socket bound to every
// address is a listening program to the OS firewall, which on Windows asks the user (a
// "Windows Security Alert" window, once for each new program path). Play over a network asks
// for it on purpose with --netplay-bind=0.0.0.0.
std::string g_bind = "127.0.0.1";
int g_local_port;            // 0 to 3: the local controller port this player's pad comes from
std::atomic<bool> g_active{false};

struct Check { const char* name; std::string (*value)(); };
// A game's static initializers may add checks before this file's statics exist.
std::vector<Check>& checks() { static auto* v = new std::vector<Check>; return *v; }

// ---- the session ----
sock_t g_sock = kNoSock;
sockaddr_in g_peer{};
bool g_have_peer;
long long g_epoch;
std::string g_host_settings;

std::mutex g_m;
std::condition_variable g_cv;

// Handshake state.
std::string g_reject;                 // the host's refusal, on the joiner
bool g_welcomed;                      // joiner: the session arrived; host: it was sent
std::vector<uint8_t> g_card;          // host: what it sends; joiner: what has arrived
uint32_t g_card_size;                 // the whole card
uint64_t g_card_digest;
uint32_t g_card_got;                  // joiner: bytes in order so far; host: what the joiner has acknowledged
bool g_card_done, g_ready;            // joiner: card complete; host: the joiner said so
Clock::time_point g_card_sent;
std::vector<uint8_t> g_welcome_pkt;   // host: kept, sent again on a repeated hello
bool g_have_peer_boot, g_have_own_boot;
uint64_t g_peer_boot[2], g_own_boot[2];

// Lockstep state. Ticks count from 1; ticks up to the delay are neutral on both sides.
struct Slot { uint32_t tick = 0; PadState pad; };
Slot g_local[kRing], g_remote[kRing];
uint32_t g_tick;              // guest thread: SI ticks so far
uint32_t g_local_last;        // the last tick of local input made
uint32_t g_remote_contig;     // every remote tick up to here is in
uint32_t g_peer_ack;          // the other side has every local tick up to here
PadState g_latched[4];        // guest thread

// State hashes.
struct HashReport { uint32_t frame = 0; uint64_t all = 0, checks = 0; uint32_t blocks[kBlocks] = {}; bool valid = false; };
HashReport g_own[kHashRing], g_theirs[kHashRing], g_latest_own;
uint32_t g_hash_every = kTicksPerHash;
uint32_t g_compared;          // hash frames compared so far

// The network simulation: GCN_NETPLAY_DROP and GCN_NETPLAY_LAG.
double g_drop;                // a share, 0 to 1
int g_lag_ms, g_jitter_ms;
std::mt19937 g_rng{std::random_device{}()};
struct Delayed { Clock::time_point due; std::vector<uint8_t> data; };
std::deque<Delayed> g_delayed;
std::mutex g_send_m;

// Counters, for the summary at the end.
std::atomic<uint64_t> g_sent{0}, g_dropped{0}, g_received{0}, g_waits{0}, g_wait_us{0}, g_max_wait_us{0};
Clock::time_point g_last_heard = Clock::now();

std::atomic<bool> g_net_run{false};

bool host_addr(const std::string& spec, sockaddr_in& out) {
    const size_t colon = spec.rfind(':');
    if (colon == std::string::npos) return false;
    const std::string host = spec.substr(0, colon);
    const int port = atoi(spec.c_str() + colon + 1);
    if (port <= 0 || port > 65535) return false;
    memset(&out, 0, sizeof out);
    out.sin_family = AF_INET;
    out.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host.c_str(), &out.sin_addr) == 1) return true;
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
    out.sin_addr = ((sockaddr_in*)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return true;
}

void raw_send(const uint8_t* p, size_t n) {
    if (!g_have_peer) return;
    sendto(g_sock, (const char*)p, (int)n, 0, (const sockaddr*)&g_peer, sizeof g_peer);
}

// Every packet goes out through here, where the simulated network drops or holds it.
void send(const Writer& w) {
    std::lock_guard<std::mutex> lk(g_send_m);
    g_sent++;
    if (g_drop > 0 && std::uniform_real_distribution<double>(0, 1)(g_rng) < g_drop) {
        g_dropped++;
        return;
    }
    if (g_lag_ms > 0 || g_jitter_ms > 0) {
        int ms = g_lag_ms;
        if (g_jitter_ms > 0) ms += std::uniform_int_distribution<int>(0, g_jitter_ms)(g_rng);
        Delayed d{Clock::now() + std::chrono::milliseconds(ms), std::vector<uint8_t>(w.buf, w.buf + w.n)};
        // Packets may overtake each other under jitter, as on a real network.
        auto it = std::upper_bound(g_delayed.begin(), g_delayed.end(), d.due,
                                   [](Clock::time_point t, const Delayed& e) { return t < e.due; });
        g_delayed.insert(it, std::move(d));
        return;
    }
    raw_send(w.buf, w.n);
}

void flush_delayed() {
    std::lock_guard<std::mutex> lk(g_send_m);
    const auto now = Clock::now();
    while (!g_delayed.empty() && g_delayed.front().due <= now) {
        raw_send(g_delayed.front().data.data(), g_delayed.front().data.size());
        g_delayed.pop_front();
    }
}

std::string checks_text() {
    std::string s;
    for (const Check& c : checks()) s += std::string(c.name) + "=" + c.value() + "\n";
    return s;
}
uint64_t checks_digest() { return digest_of(checks_text()); }

// The first check whose value differs between the host's checks_text() and the joiner's.
std::string first_check_difference(const std::string& host, const std::string& joiner) {
    auto lines = [](const std::string& s) {
        std::vector<std::string> v;
        size_t a = 0;
        while (a < s.size()) {
            size_t b = s.find('\n', a);
            if (b == std::string::npos) b = s.size();
            v.push_back(s.substr(a, b - a));
            a = b + 1;
        }
        return v;
    };
    const auto m = lines(host), t = lines(joiner);
    for (size_t i = 0; i < std::max(m.size(), t.size()); i++) {
        const std::string a = i < m.size() ? m[i] : "", b = i < t.size() ? t[i] : "";
        if (a != b) return "the host has " + (a.empty() ? std::string("nothing") : a) + ", the joiner " +
                           (b.empty() ? std::string("nothing") : b);
    }
    return "";
}

// ---- the stops ----
[[noreturn]] void stop(int code) {
    input_log_end();
    fflush(stderr);
    plat_exit_now(code);
}

void say_summary() {
    const uint64_t waits = g_waits.load();
    fprintf(stderr, "[netplay] %u ticks, %u state hashes compared and equal; %llu packets sent (%llu dropped by "
                    "GCN_NETPLAY_DROP), %llu received; waited for the other player %llu times, %.1f ms in all, "
                    "%.1f ms at most\n",
            g_tick, g_compared, (unsigned long long)g_sent.load(), (unsigned long long)g_dropped.load(),
            (unsigned long long)g_received.load(), (unsigned long long)waits, g_wait_us.load() / 1000.0,
            g_max_wait_us.load() / 1000.0);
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
    fprintf(stderr, "\n[netplay] desync at frame %u. The two instances' guest state differs; blocks that differ:%s\n"
                    "[netplay] Both input logs replay the match: replay each with GCN_STATE_HASH=%u and compare the logs "
                    "(gcn-recomp/tools/state_hash_diff.py), or with GCN_RAM_DUMP_AT=%u for the bytes.\n",
            a.frame, where.c_str(), g_hash_every, a.frame);
    Writer w(DESYNC);
    w.u32(a.frame);
    for (int i = 0; i < 5; i++) raw_send(w.buf, w.n);
    say_summary();
    stop(kExitDesync);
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
    const uint32_t count = g_local_last >= first ? std::min<uint32_t>(g_local_last - first + 1, 100) : 0;
    w.u32(first);
    w.u8((uint8_t)count);
    for (uint32_t t = first; t < first + count; t++) w.pad(g_local[t % kRing].pad);
    w.u32(g_remote_contig);
    w.u8(g_latest_own.frame ? 1 : 0);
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

void send_card_window() {
    // g_m held by the caller.
    for (uint32_t i = 0; i < kCardWindow; i++) {
        const uint32_t off = g_card_got + i * kCardChunk;
        if (off >= g_card_size) break;
        Writer w(CARD);
        const uint32_t len = std::min(kCardChunk, g_card_size - off);
        w.u32(off);
        w.u16((uint16_t)len);
        w.bytes(g_card.data() + off, len);
        send(w);
    }
    g_card_sent = Clock::now();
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

// The host's answer to a hello. g_m held.
std::string verify_hello(Reader& r);

void on_packet(const uint8_t* p, size_t n, const sockaddr_in& from) {
    Reader r(p, n);
    if (r.u32() != kMagic) return;
    const Type type = (Type)r.u8();
    std::unique_lock<std::mutex> lk(g_m);
    if (g_host && !g_have_peer) {
        if (type != HELLO) return;
        g_peer = from;
        g_have_peer = true;
    } else if (g_have_peer && (from.sin_addr.s_addr != g_peer.sin_addr.s_addr || from.sin_port != g_peer.sin_port)) {
        return;  // not the other player
    }
    g_received++;
    g_last_heard = Clock::now();
    switch (type) {
    case HELLO: {
        if (!g_host) return;
        if (!g_welcome_pkt.empty()) {
            raw_send(g_welcome_pkt.data(), g_welcome_pkt.size());
            if (!g_ready) send_card_window();
            return;
        }
        const std::string why = verify_hello(r);
        if (!why.empty()) {
            Writer w(REJECT);
            w.str(why);
            for (int i = 0; i < 3; i++) raw_send(w.buf, w.n);
            fprintf(stderr, "[netplay] refused the player who joined: %s\n", why.c_str());
            g_have_peer = false;  // the next to say hello may match
            return;
        }
        Writer w(WELCOME);
        w.u32(kProtocol);
        w.u64((uint64_t)g_epoch);
        w.u8((uint8_t)g_delay);
        w.u32(g_card_size);
        w.u64(g_card_digest);
        w.str(g_host_settings);
        g_welcome_pkt.assign(w.buf, w.buf + w.n);
        g_welcomed = true;
        send(w);
        send_card_window();
        char a[64];
        inet_ntop(AF_INET, &from.sin_addr, a, sizeof a);
        fprintf(stderr, "[netplay] player 2 joined from %s:%u; sending the session and the %u-byte memory card\n", a,
                ntohs(from.sin_port), g_card_size);
        break;
    }
    case REJECT:
        if (g_host) return;
        g_reject = r.str();
        if (g_reject.empty()) g_reject = "refused";
        g_cv.notify_all();
        break;
    case WELCOME: {
        if (g_host || g_welcomed) return;
        const uint32_t proto = r.u32();
        const long long epoch = (long long)r.u64();
        const int delay = r.u8();
        const uint32_t size = r.u32();
        const uint64_t dig = r.u64();
        std::string settings_text = r.str();
        if (!r.ok || proto != kProtocol || size == 0 || size > (16u << 20)) return;
        g_epoch = epoch;
        g_delay = std::clamp(delay, 1, kMaxDelay);
        g_card_size = size;
        g_card_digest = dig;
        g_card.assign(size, 0);
        g_card_got = 0;
        g_host_settings = std::move(settings_text);
        g_welcomed = true;
        g_cv.notify_all();
        break;
    }
    case CARD: {
        if (g_host || !g_welcomed) return;
        const uint32_t off = r.u32();
        const uint16_t len = r.u16();
        const uint8_t* data = r.bytes(len);
        if (!data) return;
        if (off == g_card_got && off + len <= g_card_size) {
            memcpy(g_card.data() + off, data, len);
            g_card_got += len;
        }
        Writer w(CARD_ACK);
        w.u32(g_card_got);
        send(w);
        if (g_card_got == g_card_size && !g_card_done) {
            Digest d;
            d.add(g_card.data(), g_card.size());
            if (d.done() != g_card_digest) {
                fprintf(stderr, "[netplay] the memory card arrived damaged; asking again\n");
                g_card_got = 0;
                return;
            }
            g_card_done = true;
            g_cv.notify_all();
        }
        if (g_card_done) {
            Writer rd(READY);
            send(rd);
        }
        break;
    }
    case CARD_ACK: {
        if (!g_host) return;
        const uint32_t got = r.u32();
        if (got > g_card_got && got <= g_card_size) {
            g_card_got = got;
            send_card_window();
        }
        break;
    }
    case READY:
        if (!g_host) return;
        g_card_got = g_card_size;
        g_ready = true;
        g_cv.notify_all();
        break;
    case BOOT:
        g_peer_boot[0] = r.u64();
        g_peer_boot[1] = r.u64();
        if (r.u8() == 0 && r.ok && g_have_own_boot) send_boot(true);
        if (!r.ok) return;
        g_have_peer_boot = true;
        g_cv.notify_all();
        break;
    case INPUT: {
        const uint32_t first = r.u32();
        const uint32_t count = r.u8();
        for (uint32_t i = 0; i < count; i++) {
            const PadState s = r.pad();
            if (!r.ok) return;
            const uint32_t t = first + i;
            if (t > g_remote_contig && t <= g_remote_contig + kRing - 8) g_remote[t % kRing] = Slot{t, s};
        }
        while (g_remote[(g_remote_contig + 1) % kRing].tick == g_remote_contig + 1) g_remote_contig++;
        const uint32_t ack = r.u32();
        if (r.ok && ack > g_peer_ack && ack <= g_local_last) g_peer_ack = ack;
        if (r.u8() && r.ok) {
            HashReport h;
            h.frame = r.u32();
            h.all = r.u64();
            h.checks = r.u64();
            for (int i = 0; i < kBlocks; i++) h.blocks[i] = r.u32();
            h.valid = r.ok;
            if (h.valid) {
                bool known = false;
                for (const HashReport& t : g_theirs) known |= t.frame == h.frame;
                if (!known) {
                    HashReport& slot = g_theirs[(h.frame / g_hash_every) % kHashRing];
                    slot = h;
                    compare_hashes();
                }
            }
        }
        g_cv.notify_all();
        break;
    }
    case DESYNC: {
        const uint32_t frame = r.u32();
        lk.unlock();
        fprintf(stderr, "\n[netplay] the other player's instance found a desync at frame %u and stopped; stopping too\n", frame);
        say_summary();
        stop(kExitDesync);
    }
    case BYE:
        lk.unlock();
        fprintf(stderr, "\n[netplay] the other player left the session; stopping\n");
        say_summary();
        stop(0);
    }
}

void net_thread() {
    auto last_input = Clock::now();
    uint8_t buf[2048];
    while (g_net_run) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(g_sock, &rd);
        timeval tv{0, 1000};
        const int ready = select((int)g_sock + 1, &rd, nullptr, nullptr, &tv);
        if (ready > 0) {
            for (;;) {
                sockaddr_in from{};
                socklen_t fl = sizeof from;
                const int n = (int)recvfrom(g_sock, (char*)buf, sizeof buf, 0, (sockaddr*)&from, &fl);
                if (n <= 0) break;
                on_packet(buf, (size_t)n, from);
            }
        }
        flush_delayed();
        const auto now = Clock::now();
        // Inputs again every 4 ms while the session runs, so a lost packet costs at most that
        // much, and the acknowledgements and the hash keep flowing while a guest is held up.
        if (g_active && now - last_input >= std::chrono::milliseconds(4)) {
            last_input = now;
            send_input();
        }
        {
            std::lock_guard<std::mutex> lk(g_m);
            if (g_host && g_welcomed && !g_ready && now - g_card_sent > std::chrono::milliseconds(40)) send_card_window();
        }
        bool silent;
        {
            std::lock_guard<std::mutex> lk(g_m);
            silent = now - g_last_heard > std::chrono::seconds(kPeerTimeoutS);
        }
        if (g_active && silent) {
            fprintf(stderr, "\n[netplay] nothing from the other player for %d s; stopping\n", kPeerTimeoutS);
            say_summary();
            stop(kExitPeerGone);
        }
    }
}

// ---- digests of what both must have ----
std::string exe_path() {
#ifdef _WIN32
    wchar_t w[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, w, (DWORD)(sizeof w / sizeof w[0]));
    if (!n) return "";
    const int k = WideCharToMultiByte(CP_UTF8, 0, w, (int)n, nullptr, 0, nullptr, nullptr);
    std::string s((size_t)k, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, (int)n, s.data(), k, nullptr, nullptr);
    return s;
#elif defined(__APPLE__)
    char p[4096];
    uint32_t sz = sizeof p;
    return _NSGetExecutablePath(p, &sz) == 0 ? std::string(p) : std::string();
#else
    char p[4096];
    const ssize_t n = readlink("/proc/self/exe", p, sizeof p - 1);
    return n > 0 ? std::string(p, (size_t)n) : std::string();
#endif
}

bool digest_file(const std::string& path, uint64_t& out) {
    std::FILE* f = nullptr;
#ifdef _WIN32
    const int k = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w((size_t)k, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, w.data(), k);
    f = _wfopen(w.c_str(), L"rb");
#else
    f = fopen(path.c_str(), "rb");
#endif
    if (!f) return false;
    std::vector<uint8_t> buf(4u << 20);
    Digest d;
    size_t n;
    while ((n = fread(buf.data(), 1, buf.size(), f)) > 0) d.add(buf.data(), n);
    fclose(f);
    out = d.done();
    return true;
}

// The disc's digest, kept in saves/netplay/disc.txt by the image's path, size and time, since
// reading a whole image takes seconds.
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
    const std::string cache = "saves/netplay/disc.txt";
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
    fprintf(stderr, "[netplay] hashing the disc image once (kept in %s)\n", cache.c_str());
    if (!digest_file(iso, out)) return false;
    if (FILE* f = fopen(cache.c_str(), "ab")) {
        fprintf(f, "%016llx %s\n", (unsigned long long)out, id.c_str());
        fclose(f);
    }
    return true;
}

uint64_t g_exe_digest, g_disc_digest;

std::string verify_hello(Reader& r) {
    const uint32_t proto = r.u32();
    const uint64_t exe = r.u64(), disc = r.u64();
    const std::string checks = r.str();
    if (!r.ok) return "a damaged hello";
    if (proto != kProtocol) return "the two builds speak different netplay protocols (" + std::to_string(kProtocol) + " and " + std::to_string(proto) + ")";
    if (exe != g_exe_digest) return "the two game builds differ (the executables are not the same file): both players need the same build";
    if (disc != g_disc_digest) return "the two disc images differ: both players need the same disc, in the same format (.iso or .ciso)";
    const std::string mine = checks_text();
    if (checks != mine) return "a setting both players must share differs: " + first_check_difference(mine, checks);
    return "";
}

void make_socket(int port) {
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_sock == kNoSock) fatal("netplay: cannot make a UDP socket");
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
    sockaddr_in a{};
    a.sin_family = AF_INET;
    if (inet_pton(AF_INET, g_bind.c_str(), &a.sin_addr) != 1)
        fatal("netplay: --netplay-bind expects an IPv4 address, not %s", g_bind.c_str());
    a.sin_port = htons((uint16_t)port);
    if (bind(g_sock, (const sockaddr*)&a, sizeof a) != 0)
        fatal("netplay: cannot listen on UDP port %d (another program has it?)", port);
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
bool write_whole(const std::string& path, const std::vector<uint8_t>& data) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    return fclose(f) == 0 && ok;
}

void read_env() {
    if (const char* e = getenv("GCN_NETPLAY_DROP")) g_drop = std::clamp(atof(e) / 100.0, 0.0, 0.95);
    if (const char* e = getenv("GCN_NETPLAY_LAG")) {
        g_lag_ms = std::max(0, atoi(e));
        if (const char* c = strchr(e, ':')) g_jitter_ms = std::max(0, atoi(c + 1));
    }
    if (const char* e = getenv("GCN_NETPLAY_HASH_EVERY")) g_hash_every = (uint32_t)std::max(1, atoi(e));
}

}  // namespace

// ---- the public side ----

bool parse_arg(const char* a) {
    if (!strncmp(a, "--netplay-host=", 15)) { g_wanted = g_host = true; g_port = atoi(a + 15); return true; }
    if (!strncmp(a, "--netplay-join=", 15)) { g_wanted = true; g_host = false; g_join = a + 15; return true; }
    if (!strncmp(a, "--netplay-delay=", 16)) { g_delay = std::clamp(atoi(a + 16), 1, kMaxDelay); return true; }
    if (!strncmp(a, "--netplay-bind=", 15)) { g_bind = a + 15; return true; }
    if (!strncmp(a, "--netplay-pad=", 14)) { g_local_port = std::clamp(atoi(a + 14), 1, 4) - 1; return true; }
    return false;
}
bool wanted() { return g_wanted; }
bool active() { return g_active; }
int player() { return g_host ? 0 : 1; }
int delay() { return g_delay; }
long long epoch() { return g_epoch; }
const std::string& host_settings() { return g_host_settings; }

void add_check(const char* name, std::string (*value)()) { checks().push_back({name, value}); }

bool connect(const char* iso, const char* card, std::string& scratch_card, int timeout_s) {
    read_env();
    plat_make_dirs("saves/netplay");
    if (!digest_file(exe_path(), g_exe_digest)) { fprintf(stderr, "[netplay] cannot read this program's own file\n"); return false; }
    if (!disc_digest(iso, g_disc_digest)) { fprintf(stderr, "[netplay] cannot read the disc image %s\n", iso); return false; }
    scratch_card = std::string("saves/netplay/memcard_p") + (g_host ? "1" : "2") + ".raw";
    const auto deadline = Clock::now() + std::chrono::seconds(timeout_s);
    if (g_host) {
        if (g_port <= 0 || g_port > 65535) { fprintf(stderr, "--netplay-host: expected a UDP port\n"); return false; }
        // The host's card, on its scratch copy: opened once as the game will open it, so that a
        // card that needs a fix (a zero serial) or does not exist yet (formatted) is fixed or
        // formatted here, once, and both sides start from the same bytes.
        std::vector<uint8_t> real;
        remove(scratch_card.c_str());
        if (card && read_whole(card, real) && !write_whole(scratch_card, real)) {
            fprintf(stderr, "[netplay] cannot write %s\n", scratch_card.c_str());
            return false;
        }
        { MemCard settle(scratch_card, 4); settle.flush(); }
        if (!read_whole(scratch_card, g_card) || g_card.empty()) { fprintf(stderr, "[netplay] cannot read %s\n", scratch_card.c_str()); return false; }
        g_card_size = (uint32_t)g_card.size();
        Digest d;
        d.add(g_card.data(), g_card.size());
        g_card_digest = d.done();
        g_epoch = (long long)time(nullptr);
        g_host_settings = settings::guest_values();
        make_socket(g_port);
        g_net_run = true;
        std::thread(net_thread).detach();
        fprintf(stderr, "[netplay] hosting on UDP port %d, input delay %d ticks (%.1f ms); waiting for player 2\n", g_port,
                g_delay, g_delay * 1000.0 / 120);
        std::unique_lock<std::mutex> lk(g_m);
        if (!g_cv.wait_until(lk, deadline, [] { return g_ready; })) {
            fprintf(stderr, "[netplay] nobody joined in %d s\n", timeout_s);
            return false;
        }
    } else {
        if (!host_addr(g_join, g_peer)) { fprintf(stderr, "--netplay-join: expected <address>:<port>, not %s\n", g_join.c_str()); return false; }
        const bool peer_local = (ntohl(g_peer.sin_addr.s_addr) >> 24) == 127;
        in_addr bound{};
        const bool bind_local = inet_pton(AF_INET, g_bind.c_str(), &bound) == 1 && (ntohl(bound.s_addr) >> 24) == 127;
        if (!peer_local && bind_local) {
            fprintf(stderr, "[netplay] %s is not on this PC. Netplay binds to 127.0.0.1 unless --netplay-bind=0.0.0.0 "
                            "asks for the network (the OS firewall may then ask to allow this program).\n", g_join.c_str());
            return false;
        }
        g_have_peer = true;
        make_socket(0);
        g_net_run = true;
        std::thread(net_thread).detach();
        fprintf(stderr, "[netplay] joining %s\n", g_join.c_str());
        Writer hello(HELLO);
        hello.u32(kProtocol);
        hello.u64(g_exe_digest);
        hello.u64(g_disc_digest);
        hello.str(checks_text());
        std::unique_lock<std::mutex> lk(g_m);
        while (!g_welcomed && g_reject.empty()) {
            if (Clock::now() > deadline) { fprintf(stderr, "[netplay] no answer from %s in %d s\n", g_join.c_str(), timeout_s); return false; }
            lk.unlock();
            send(hello);
            lk.lock();
            g_cv.wait_for(lk, std::chrono::milliseconds(100));
        }
        if (!g_reject.empty()) {
            fprintf(stderr, "[netplay] the host refused: %s\n", g_reject.c_str());
            lk.unlock();
            stop(kExitRefused);
        }
        while (!g_card_done) {
            if (Clock::now() > deadline) { fprintf(stderr, "[netplay] the memory card did not arrive\n"); return false; }
            lk.unlock();
            lk.lock();
            if (g_card_got == 0) {  // the welcome may come again with the card behind it
                lk.unlock();
                send(hello);
                lk.lock();
            }
            g_cv.wait_for(lk, std::chrono::milliseconds(100));
        }
        if (!write_whole(scratch_card, g_card)) { fprintf(stderr, "[netplay] cannot write %s\n", scratch_card.c_str()); return false; }
        fprintf(stderr, "[netplay] joined: player 2, input delay %d ticks (%.1f ms), the host's memory card (%u bytes)\n",
                g_delay, g_delay * 1000.0 / 120, g_card_size);
    }
    rtc_set_base((time_t)g_epoch);
    // The clock's catch-up jumps depend on the host's speed; in lockstep they would part the two.
    clock_set_catchup(false);
    g_local_last = g_remote_contig = g_peer_ack = (uint32_t)g_delay;
    for (int c = 0; c < 2; c++) g_latched[c].connected = true;  // the players' channels; the rest are empty
    return true;
}

bool check_boot() {
    std::unique_lock<std::mutex> lk(g_m);
    g_own_boot[0] = state_hash_compute().all;
    g_own_boot[1] = exi_font_digest();
    g_have_own_boot = true;
    const auto deadline = Clock::now() + std::chrono::seconds(30);
    while (!g_have_peer_boot) {
        if (Clock::now() > deadline) { fprintf(stderr, "[netplay] the other side did not finish loading\n"); return false; }
        lk.unlock();
        send_boot(false);
        lk.lock();
        g_cv.wait_for(lk, std::chrono::milliseconds(50));
    }
    lk.unlock();
    send_boot(true);
    if (g_peer_boot[1] != g_own_boot[1]) {
        fprintf(stderr, "[netplay] the system fonts differ between the two players: both need the same Graphics > Text > "
                        "System font (Console uses an IPL dump when there is one), and no GCN_FONT_DIR\n");
        return false;
    }
    if (g_peer_boot[0] != g_own_boot[0]) {
        fprintf(stderr, "[netplay] guest memory differs between the two players after loading the game\n");
        return false;
    }
    lk.lock();
    g_last_heard = Clock::now();
    lk.unlock();
    g_active = true;
    fprintf(stderr, "[netplay] both loaded the same state; playing as player %d of 2 on local port %d's controller\n",
            player() + 1, g_local_port + 1);
    return true;
}

void si_tick() {
    if (!g_active) return;
    const uint32_t n = ++g_tick;
    PadState mine = pad_live(g_local_port);
    mine.connected = true;  // the player's channel is plugged in whatever the local port says
    {
        std::lock_guard<std::mutex> lk(g_m);
        const uint32_t t = n + (uint32_t)g_delay;
        g_local[t % kRing] = Slot{t, mine};
        g_local_last = t;
    }
    send_input();
    std::unique_lock<std::mutex> lk(g_m);
    if (g_remote_contig < n) {
        const auto t0 = Clock::now();
        auto next_say = t0 + std::chrono::seconds(2);
        while (g_remote_contig < n) {
            g_cv.wait_for(lk, std::chrono::milliseconds(2));
            if (Clock::now() > next_say) {
                fprintf(stderr, "[netplay] waiting for the other player (tick %u)\n", n);
                next_say += std::chrono::seconds(2);
            }
        }
        const uint64_t us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count();
        g_waits++;
        g_wait_us += us;
        if (us > g_max_wait_us) g_max_wait_us = us;
        // Guest time stood still. A short wait is made up by the pacer running ahead until it
        // is level with the host's clock again, which the guest cannot see; after a long one
        // (a load on the other side, a stall) it starts again from here instead of running
        // the game fast for as long.
        if (us > 50000) clock_reanchor();
    }
    PadState neutral;
    neutral.connected = true;
    const PadState local = n <= (uint32_t)g_delay ? neutral : g_local[n % kRing].pad;
    const PadState remote = n <= (uint32_t)g_delay ? neutral : g_remote[n % kRing].pad;
    g_latched[player()] = local;
    g_latched[1 - player()] = remote;
}

bool pad(int chan, PadState& out) {
    if (!g_active) return false;
    out = g_latched[chan & 3];
    return true;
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
    if (g_active && desync_at && frame == desync_at) {
        g_mem[RAM_SIZE / 2] ^= 0x5A;
        fprintf(stderr, "[netplay] GCN_NETPLAY_DESYNC_AT: changed a byte of RAM at frame %u\n", frame);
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
        fprintf(stderr, "[netplay] GCN_EXIT_AT_FRAME: stopping at the end of frame %u\n", frame);
        // Both sides stop at the same frame; the other may still want this side's last hash.
        if (g_active) send_input();
        shutdown();
        stop(0);
    }
}

void shutdown() {
    if (!g_net_run) return;
    Writer w(BYE);
    for (int i = 0; i < 3; i++) raw_send(w.buf, w.n);
    if (g_active) say_summary();
    g_active = false;
}

}  // namespace netplay
