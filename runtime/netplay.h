// Netplay: two players, each running the game on their own instance, in delay-based lockstep.
//
// Only controller inputs cross the network. Both instances boot from the same state and are
// fed the same inputs at the same instants of guest time, so both compute the same game (the
// virtual clock in runtime.h makes the guest's timeline a function of its own execution).
//
//   host:   --netplay-host=<port> [--netplay-delay=<ticks>] [--netplay-pad=<n>] [--netplay-bind=<a>]
//   joiner: --netplay-join=<address>:<port> [--netplay-pad=<n>] [--netplay-bind=<a>]
//
// The socket binds to 127.0.0.1 unless --netplay-bind names another local address
// (0.0.0.0 for every one): only a socket open to the network makes the OS firewall ask.
//
// The host's player is player 1 (the game's first channel), the joiner's player 2. Each
// instance sends only the pad of its own local port <n> (1 to 4, default 1): with several
// controllers on one PC, each instance is told which one is its player's.
//
// The steps, in order:
//
//   1. connect(), before the boot loader: the joiner says hello with the protocol version,
//      a digest of its executable, a digest of its disc image and its checks (add_check);
//      the host compares them and refuses with a message naming the first that differs,
//      or answers with the session: its start time (for the RTC), the input delay, the
//      values of its settings the guest reads (settings.h, AffectsGuest) and its memory
//      card. Both play on a scratch copy of the host's card (saves/netplay/), so what the
//      game saves during a session is thrown away and the real card is never touched.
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
// Packets are UDP, one per tick and again while waiting, each carrying every input the
// other side has not acknowledged, so a lost packet is covered by the next. Two variables
// test a bad network: GCN_NETPLAY_DROP=<percent> drops that share of outgoing packets, and
// GCN_NETPLAY_LAG=<ms>[:<jitter ms>] holds each one back that long. See docs/diagnostics.md.
#pragma once
#include "hw/pad.h"
#include <cstdint>
#include <string>

namespace netplay {

// The command line's netplay switches. Returns whether `arg` was one.
bool parse_arg(const char* arg);
// Whether a session was asked for on the command line, or is under way.
bool wanted();
bool active();
// 0 for the host, 1 for the joiner: the game channel this instance's player has.
int player();
// The input delay in SI ticks (1/120 s each).
int delay();

// A value both sides must agree on, compared in the handshake and again with every state
// hash: a host setting the guest sees through a game's hooks without being an AffectsGuest
// setting, say. `name` says what it is in the message when the two differ. Before connect.
void add_check(const char* name, std::string (*value)());

// Step 1. `iso` is the disc image, `card` the memory card the host would use (its real
// card; read, never written). On success `scratch_card` names the scratch card both play
// on, which the frontend hands to the EXI (g_memcard_path) before boot, and the RTC is set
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
// The frontend is closing: tells the other side, which then stops too.
void shutdown();

// The values of the guest's settings the host sent, as "key=value" lines. Empty on the
// host, which uses its own. settings.cpp applies them at start_guest.
const std::string& host_settings();

}  // namespace netplay
