// Port mapping on the home router, for a netplay host on the internet (netplay.h).
//
// A host behind a router's NAT can only be reached when the router forwards the host's UDP
// port to it. Many routers let a program ask for that: UPnP IGD (an SSDP search on the
// local network, then SOAP over HTTP to the router's WANIPConnection or WANPPPConnection
// service) and NAT-PMP (RFC 6886, UDP to the default gateway's port 5351; PCP routers
// mostly answer it too). add_udp() tries UPnP, then NAT-PMP. On success the router also
// says the public address, which the host gives the joiner.
//
// Only a session that asked for online play calls add_udp(). remove() takes the mapping away
// again; netplay calls it on every way out. Each mapping is noted in saves/netplay/router-*.txt
// before the router is asked, until the router confirms that it is gone. So one that a crash, a late
// answer or a refused removal left is taken back at the next start (clean(), or the next add_udp()),
// after the router has said that it still belongs to this PC. The lease is limited too (kLeaseS, or
// less when a NAT-PMP gateway grants less), so a mapping also expires on a router that honours
// leases. A thread renews it at half the lease until remove(), and again soon when the router did
// not take it, so a long match keeps it. A router that knows only permanent mappings needs none.
//
// Test switches, so the code can run against a fake router on 127.0.0.1 (tools/fake_router.py)
// and never touch a real one:
//   GCN_PORTMAP_SSDP=<ip>:<port>     send the SSDP search there, not to 239.255.255.250:1900
//   GCN_PORTMAP_GATEWAY=<ip>[:<port>] NAT-PMP's gateway, not the default route's (port 5351)
//   GCN_PORTMAP_ONLY=upnp|natpmp     try only one of the two
//   GCN_PORTMAP_LEASE=<seconds>      ask for this lease, to see it renewed soon
// With a 127.x target the sockets bind to 127.0.0.1, so a test opens nothing to the network.
//
// What the router says is not trusted blindly. Any device on the network can answer an SSDP
// search, and a description can name any address. So only the gateway (the default route's
// next hop, which must be a private address; GCN_PORTMAP_GATEWAY in a test) is asked anything:
// an SSDP answer counts only from it, and its LOCATION, URLBase and control address must all
// be on it. With no gateway known, a private address whose answers name only itself is taken.
// A path goes into a request only without spaces or control characters. Responses are read to
// 256 KB at most, chunk sizes are checked before use, at most 4 descriptions are tried, and
// the UPnP part stops after 8 s. The public address comes from that gateway alone, and
// netplay makes a join code only from a public one (is_public_ipv4).
#pragma once
#include <cstdint>
#include <string>

namespace portmap {

constexpr int kLeaseS = 7200;

struct Result {
    bool mapped = false;
    std::string method;        // "UPnP" or "NAT-PMP"
    std::string external_ip;   // the router's public address, when it said
    uint16_t external_port = 0;
    std::string local_ip;      // this PC's address on the router's network, when known
    std::string error;         // why nothing was mapped, for the host's message
};

// Asks the router to forward UDP `port` (the same port outside) to this PC. Blocks for a
// few seconds at most.
Result add_udp(uint16_t port, const char* description);
// Takes away the mapping add_udp made. Safe to call more than once, from any thread.
void remove();
// Takes back what an earlier run left, in a thread of its own. Does nothing, and asks the router
// nothing, when nothing is left over.
void clean();

// This PC's address on the way to the internet (a UDP socket's address after connect(),
// which sends nothing). Empty when it has none.
std::string local_address();
// Whether an IPv4 address is private, shared (carrier-grade NAT, 100.64/10) or loopback:
// a router whose public address is one of these is itself behind another NAT.
bool is_private_ipv4(const std::string& ip);
// Whether an IPv4 address can be a public one: not private, shared, loopback, 0/8, multicast
// or reserved.
bool is_public_ipv4(const std::string& ip);

// The parser test: `count` random and damaged responses, SSDP answers and descriptions
// through the parsers, which must never take a control address off the gateway, an unsafe
// path or a chunk larger than what came. Returns the exit code.
int fuzz(uint64_t count, uint32_t seed);

}  // namespace portmap
