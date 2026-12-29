// Netplay: two players, each running the game on their own instance, in delay-based lockstep.
//
// Only controller inputs cross the network. Both instances boot from the same state and are
// fed the same inputs at the same instants of guest time, so both compute the same game (the
// virtual clock in runtime.h makes the guest's timeline a function of its own execution).
//
//   host:   --netplay-host=<port> [--netplay-online] [--netplay-public=<IPv4>] [--netplay-delay=<ticks>]
//           [--netplay-pad=<n>]
//   joiner: --netplay-join=<code> [--netplay-pad=<n>]
//           --netplay-join=<address>:<port>[/<key>] [--netplay-online] [--netplay-pad=<n>]
//
// <address> is an IPv4 address, a host name, or an IPv6 address in brackets ([2001:db8::1]:7000).
// <code> is a join code (PREFIX-XXXX-XXXX-XXXX-XXXX-XXXX, the prefix from gcn_add_game's
// CODE_PREFIX): the host's IPv4 address and port and a secret of 12 random digits, in base 31
// with no look-alike characters and with a check character, so a typo is refused before
// anything is sent. The host prints it when it knows its public address: from the router (UPnP
// or NAT-PMP) or from --netplay-public. The code is made and read here alone; no server is
// asked. Whoever has it can join and knows the host's address, so it goes to player 2 alone, in
// private. Each session has a new secret. A code implies --netplay-online. <key> is the secret
// alone, for a host reached by name or IPv6.
//
// The socket binds to 127.0.0.1, so a session on one PC opens nothing to the network. Only
// --netplay-online binds to every address (IPv4 and IPv6 on one socket where the PC has
// IPv6), since only a socket open to the network makes the OS firewall ask; the player is
// told what the firewall will ask, and why, before the socket opens. On the host,
// --netplay-online also asks the router to forward the port (portmap.h: UPnP, then NAT-PMP;
// --netplay-no-portmap skips it), prints the join code to give the joiner, or which port to
// forward by hand, and takes the mapping away on the way out. --netplay-bind=<a>
// binds to one local address instead (for a LAN, with no router mapping).
//
// The host's player is player 1 (the game's first channel), the joiner's player 2. Each
// instance sends only the pad of its own local port <n> (1 to 4, default 1): with several
// controllers on one PC, each instance is told which one is its player's.
//
// The steps, in order:
//
//   1. connect(), before the boot loader: the joiner proves that it has the secret, and the host's
//      answer proves the same of the host (netplay.cpp, "the secret", has the steps). Only then does
//      the joiner send its build ID and digests of its disc's content and of its checks
//      (add_check); the host compares them, and refuses with a number for the first that
//      differs, or starts the session. Each side writes the reason in its own words, and says
//      which version is older when both are vX.Y.Z. A joiner that stops answering before the start is dropped,
//      and the host waits on. The host's answer comes
//      with the session: its start time (for the RTC), the values of its settings the guest
//      reads (settings.h, AffectsGuest). No memory card goes between the players: each PC
//      makes the same empty card (saves/netplay/, formatted at the session's start time) and
//      the game plays on it, so neither player's own card is written, and what the game saves
//      during a session is thrown away. What a match needs from the host's own card (what it
//      has unlocked, say) the game project reads and puts into settings of its own
//      (set_host_setup). Then the host measures the round trip (20 pings) and picks the input delay from it, unless --netplay-delay gave one, and
//      tells the joiner (START).
//
//      The build ID (tools/build_id.py, made at build time) is a hash of the source: the
//      runtime, the recompiler, and the game's tables, symbols and sources. Two players
//      build from their own discs, so their executables differ, but the same source gives
//      the same ID with any compiler. A different compiler is safe because the generated
//      code is built with -ffp-contract=off and no fast-math, so every floating-point
//      operation is one IEEE operation that rounds the same on any x86-64 compiler; the
//      handshake still says when the two compilers or systems differ, since a host C
//      library's maths (pow) can differ, and the state hashes stop a match that parts.
//      The ID includes the architecture: x86-64 and ARM64 never play each other.
//
//      The disc digest covers what the game can read: the header, the apploader, main.dol,
//      the file table and every file in it, at their places. So a .iso, a .ciso and a trimmed
//      image of one disc match, and another revision does not.
//   2. check_boot(), after the boot loader, before the guest's first instruction: both
//      compare a hash of guest memory and of the system fonts, which the loader read.
//   3. Then the guest runs. The SI's 120 Hz poll timer is the input clock. At its tick T
//      (si_tick, guest thread) the instance reads its local pad and sends it for tick
//      T + delay, waits until the other player's input for T is in, and latches both. Every
//      read of the pad registers until the next tick returns the latched state (pad). For
//      the first `delay` ticks both players hold a neutral pad. The wait stops guest time;
//      the clock's catch-up jumps (cpu.cpp) are off for the whole session, since their
//      timing depends on the host's speed and would part the two instances.
//   4. Every 60 submitted frames (frame_end) each side hashes guest state
//      (state_hash_compute) and sends the hash with its per-megabyte block hashes. Two
//      different hashes for one frame stop both instances with "desync at frame N" and the
//      blocks that differ. The input log of either side then replays the match exactly.
//
// Packets are UDP, one per tick and again every 4 ms, each carrying every input the other
// side has not acknowledged, so a lost packet is covered by the next. Each also carries the
// sender's pause (the menu) and clock, for the live round trip. The other player may be
// anyone on the internet, so every field of every packet is checked before use: lengths,
// ranges, the delay, the start time; buttons that do not exist are cleared,
// text is printed only as printable ASCII, and from the host's settings the joiner takes only
// its own AffectsGuest keys, each clamped to its range (settings.cpp).
//
// A host on the network takes only a player with the secret, and keeps nothing for a hello: a
// stranger can neither hold it nor learn from it more than that it is there. Hellos and proofs
// are padded to kHelloBytes, a shorter one gets no answer, and no answer is larger, so a forged
// sender address gains nothing. Five wrong codes from one address make it wait for a minute,
// and no number of wrong codes closes the session. From the welcome on, every packet ends in a tag under a
// key that only the two sides have. The packets are not encrypted: who can listen on the way can
// read the inputs and the settings. A joiner that does not answer the welcome for 3 s is dropped,
// its address ignored for 10 s, and the host waits for player 2 again. The 20 s peer-gone timeout
// holds while either side is paused, since both keep sending. Two variables test a bad
// network: GCN_NETPLAY_DROP=<percent> drops that share of outgoing packets, and
// GCN_NETPLAY_LAG=<ms>[:<jitter ms>] holds each one back that long. See docs/diagnostics.md.
#pragma once
#include "hw/pad.h"
#include <cstdint>
#include <string>

namespace netplay {

// The command line's netplay switches. Returns whether `arg` was one.
bool parse_arg(const char* arg);
// Test switches, run instead of the game (main.cpp), with no disc and no network:
//   --netplay-fuzz=<packets>[:<seed>]  feeds random, mutated and truncated packets to the
//       packet parser, as both sides and at each step of a session, and checks every bound
//       after each one. Exit code 0 when all held.
//   --netplay-portmap-test=<port>[:<seconds>]  maps the UDP port on the router, keeps it that
//       long (renewed, as in a session) and removes it again
//       (portmap.h; with GCN_PORTMAP_SSDP / GCN_PORTMAP_GATEWAY a fake router on 127.0.0.1,
//       as tools/fake_router.py runs it). Exit code 0 when mapped and removed.
//   --netplay-portmap-fuzz=<count>[:<seed>]  feeds random and damaged HTTP responses, SSDP
//       answers and router descriptions to the port mapping's parsers (portmap::fuzz)
//   --netplay-squat-test           what a stranger can do to a waiting host (hellos, wrong
//       codes, forged addresses), then the real joiner; and the
//       cryptography's published test vectors
//   --netplay-code-test            checks that join codes read back and that typos are refused
//   --netplay-disc-digest=<image>  prints the digest of the disc's content that the handshake
//       compares, so two players can check their images match before a session.
// Returns the exit code, or -1 when none was asked for.
int run_test();
// Whether a session was asked for on the command line, or is under way.
bool wanted();
// At the start: takes back a router mapping that a crash left (portmap.h). Asks the router nothing
// when none is left, and nothing at all in a build that plays on this PC only.
void clean_router();
bool active();
// 0 for the host, 1 for the joiner: the game channel this instance's player has.
int player();
// The local controller port (0 to 3) whose pad this instance sends for its player.
int local_port();
// The game channel that a local controller port plays: the port itself without a session. In a
// session, this instance's player for the port it sends, and -1 for the others, which reach no
// game. Whatever is the local player's own (the scheme their pad goes through, their rumble,
// the names of their buttons) asks here: the joiner's port 1 plays the game's second channel.
int channel_of_port(int port);
// The local port to ask about the player of a game channel: the port itself without a session,
// and in one the only port that plays here, for either player.
int port_of_channel(int chan);
// The input delay in SI ticks (1/120 s each).
int delay();

// A value both sides must agree on, compared in the handshake and again with every state
// hash: a host setting the guest sees through a game's hooks without being an AffectsGuest
// setting, say. `name` says what it is in the message when the two differ. Before connect.
void add_check(const char* name, std::string (*value)());
// The game project: what a session takes from the host's own memory card. Called on the host alone,
// before anybody can join, with the card's path, to read and never to write; the file may not exist.
// It sets AffectsGuest settings of the project's own (RunOnly, so that settings.txt keeps none), which
// go to the joiner with the others and into both input logs. So only what those settings can hold
// leaves this PC. From a static initializer.
void set_host_setup(void (*fn)(const std::string& card));

// Step 1. `iso` is the disc image, `card` the host's own memory card
// (for set_host_setup alone). On success `scratch_card` names the empty card this side made and
// plays on, which the frontend hands to the EXI (g_memcard_path) before boot, and the RTC is set
// to the session's start. Returns false, with the reason on stderr, on a refusal or when
// the other side does not answer in `timeout_s` seconds.
bool connect(const char* iso, const char* card, std::string& scratch_card, int timeout_s = 120);
// The session's start time, after connect: what the RTC reads at guest time zero.
long long epoch();
// Step 2. False, with the reason on stderr, when the boot states differ.
bool check_boot();

// The SI poll timer's tick (hw/si.cpp), guest thread: exchange and latch.
void si_tick();
// While a session is active: the latched state of channel `chan`. False otherwise.
bool pad(int chan, PadState& out);
// The guest's frame boundary (gx/fifo.cpp, gx/xf.cpp): the state hashes. Also
// GCN_EXIT_AT_FRAME=<n>, netplay or not: a clean exit at the end of submitted frame n.
void frame_end(uint32_t frame);
// The frontend is closing: tells the other side, which then stops too, and takes the
// router's mapping away.
void shutdown();

// The pause. The frontend's own (the menu, while it holds the game) goes to the other side
// in every packet. The guest pauses while either side's is on; each side can end only its
// own. While a pause is on, no one is timed out.
void set_local_pause(bool on);
// Whether the other player has paused: the frontend then holds the guest too.
bool remote_paused();
// Whether the guest is held for the other player now (their pause, or a wait of more than
// 200 ms): the frontend then shows its last frame again, with the banner, as no new one comes.
bool holding();
// Text for the frontend to show over the game, empty when there is nothing to say: who
// paused, a wait for the other player, a silent network, and (for the first seconds of a
// session, and always with the menu open) the player, the round trip and the input delay.
std::string banner(bool menu_open);

// The values of the guest's settings the host sent, as "key=value" lines. Empty on the
// host, which uses its own. settings.cpp applies them at start_guest.
const std::string& host_settings();

// ---- for a log or a bug report ----
// `s` without any IP address or join code: <address> and <code> stand for them. Everything that
// netplay prints goes through it, and a bug report (report.cpp).
std::string redact(const std::string& s);
// The record of the last session of the last 24 hours, as lines of text: the ping, the delay, the
// lost packets, the frame rate and how it ended. Empty when there was none.
std::string last_session();

// ---- for a frontend's own screens (netplay_screens.h) ----
// Whether this build may play over the network (GCN_NETPLAY_ONLINE).
bool offered();
// A session asked for in the menu starts with the program: the menu puts the request in the
// environment (GCN_NETPLAY_START) and starts the program again. "host" or "host:<port>",
// "join:<code>", or "alone": no session, whatever the command line says. take_request reads and
// removes it, after the command line. request() is what it was, to ask the same again.
void set_request(const std::string& r);
const std::string& request();
void take_request();
// Whether the frontend shows screens for this session: one from the menu, or any with
// GCN_NETPLAY_SCREENS=1. The end of the session then does not end the program (has_ended()).
bool screens();
// Whether `text` can be a join code (or an address with its key), with the reason if not; and the
// code in a longer text, such as an invite (its first word when there is none).
bool check_code(const std::string& text, std::string& why);
std::string find_code(const std::string& text);
// What the host's invite says about getting the game: its version, the page to get that version
// from, and what the friend needs beside it. From a game's static initializer; the strings live for
// the run. And the invite itself, the text the host sends with the code in it.
void set_invite(const char* version, const char* where, const char* needs);
std::string invite_text(const std::string& code);
// The version that the invite and the record of a session name, and that each side tells the other
// when the two differ. "vX.Y.Z", or that and a space and more, lets the refusal say who is older.
const char* version_label();
// What a player with the older version does, as a sentence: "Start the launcher and install the
// update." From a game's static initializer; it lives for the run.
void set_update_help(const char* text);
// The invite in `text` names a version that cannot play with this one: what to do about it. Empty when
// it can, and when there is no such line.
std::string invite_warning(const std::string& text);
// A game's own lines on the Online page: before a session (what is different online, say) and in one
// (how to play the next match). From a static initializer; null for none.
void set_page_notes(const char* before, const char* during);
const char* page_note(bool in_session);
// Where Windows keeps the firewall's permission for a program.
const char* firewall_page();
// A text for the top of the Online page and of the session's screens, for example that online play
// is a test. From a game's static initializer; it lives for the run. Null or empty: none.
void set_notice(const char* text);
const char* notice();

// How far connect() is. Any thread.
enum class Step { Idle, Preparing, Router, Waiting, Joining, Measuring, Loading, Playing, Failed };
// Whether a player on the internet can reach this host, as far as the router tells.
struct Reach {
    bool done = false;        // the router was asked (or was not to be)
    bool mapped = false;      // it forwards the port
    std::string method;       // how: UPnP or NAT-PMP
    std::string lan_ip;       // this PC on its own network
    bool public_ok = false;   // the public address is known, and is a public one
    bool direct = false;      // this PC has a public address of its own: no router to ask
    bool behind_nat = false;  // the router's own address is private: another NAT is in front of it
};
struct Status {
    bool host = false;
    Step step = Step::Idle;
    int port = 0, delay = 0;
    double ping_ms = 0;
    std::string code, lan_code;    // the host's codes; empty until there is one
    Reach reach;
    std::string note;              // something the player should know now
    std::string turned_away;       // host, waiting: why the last player that tried did not get in
    std::string error;             // Failed: why
};
Status status();
// connect() returns false soon. The router's answer, when it is asked now, still takes its time.
void cancel();
// Host: the public address, when the router did not say it: makes the code. False with the reason.
bool set_public_address(const std::string& ip, std::string& why);
// The exit code after a failed connect() or check_boot().
int fail_code();
// With screens(): the session ended, and how. The guest must not go on.
struct End {
    bool bad = false;          // not one of the players' wish
    std::string text, advice;
    bool before_play = false;  // it had not started
    std::string how;           // the same for the record (last_session)
};
bool has_ended();
End ended();

}  // namespace netplay
