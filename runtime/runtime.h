// Internal runtime interfaces (C++).
#pragma once
#include "recomp.h"
#include <cstdint>
#include <ctime>
#include <cstdio>
#include <cstdarg>
#include <string>
#include <vector>
#include <functional>

// ---- logging ----
enum LogCat { LOG_CPU, LOG_OS, LOG_HW, LOG_DVD, LOG_GX, LOG_VI, LOG_SI, LOG_EXI, LOG_DSP, LOG_AI, LOG_THREAD, LOG_COUNT };
extern bool g_log_enabled[LOG_COUNT];
bool log_enable_list(const char* list);  // "exi,dsp" or "all"
void log_msg(LogCat cat, const char* fmt, ...) GCN_PRINTF_FMT(2, 3);
[[noreturn]] void fatal(const char* fmt, ...) GCN_PRINTF_FMT(1, 2);
#define LOG(cat, ...) do { if (g_log_enabled[cat]) log_msg(cat, __VA_ARGS__); } while (0)

// ---- memory ----
constexpr uint32_t RAM_SIZE = 0x01800000;
constexpr uint32_t ARAM_SIZE = 0x01000000;
constexpr uint32_t LC_BASE = 0x20000000;   // locked cache (guest 0xE0000000)
// The locked cache is 16KB, but what backs the window is wider. Code that keeps a buffer
// there can read its neighbours a row past the end -- on hardware that lands in ordinary
// cache lines, and Dolphin maps 256KB here -- so commit as much, not a 16KB edge to fault on.
constexpr uint32_t LC_SIZE = 0x40000;
void mem_init();
// The lines the VI scans out, from its timing registers (hw/vi.cpp); 0 before the game sets them.
uint32_t vi_display_height();
// Whether a recompiled function starts at `addr`.
bool recomp_is_function(uint32_t addr);
extern uint8_t* g_aram;

// Where the memory card lives. Null means the working directory, which is right for a
// desktop run started from the repository. An app has no useful working directory -- on
// Android it is "/", which is not writable -- so a frontend that knows one sets this
// before the guest boots.
extern const char* g_save_dir;
// Overrides the memory card's file when set (see exi.cpp).
extern const char* g_memcard_path;
inline uint8_t* mem_ptr(uint32_t a) { return HOST_W(a); }
inline uint32_t mem_r32(uint32_t a) { uint32_t v; memcpy(&v, HOST(a), 4); return GCN_BSWAP32(v); }
inline uint16_t mem_r16(uint32_t a) { uint16_t v; memcpy(&v, HOST(a), 2); return GCN_BSWAP16(v); }
inline uint8_t mem_r8(uint32_t a) { return *HOST(a); }
inline void mem_w32(uint32_t a, uint32_t v) { v = GCN_BSWAP32(v); memcpy(HOST_W(a), &v, 4); }
inline void mem_w16(uint32_t a, uint16_t v) { v = GCN_BSWAP16(v); memcpy(HOST_W(a), &v, 2); }
inline void mem_w8(uint32_t a, uint8_t v) { *HOST_W(a) = v; }
// Physical address (as used by DMA engines) -> host pointer into main RAM.
inline uint8_t* phys_ptr(uint32_t pa) { return g_mem + (pa & 0x01FFFFFF); }

// How much of a DMA at physical address `pa` fits inside main memory.
//
// The engines take their address and their length from registers the guest writes, and
// nothing downstream checked either: phys_ptr() masks to 32 MB against 24 MB of RAM, so
// a transfer aimed past the end writes over whatever is there rather than faulting. What
// that looks like is a crash minutes later somewhere unrelated -- OSAllocFromHeap
// walking a free list whose `next` field now holds a word of someone else's data.
//
// Returns how many bytes may be transferred, and says so the first few times that is
// fewer than asked for, naming the engine. Clamping cannot rescue a transfer that was
// already aimed at the wrong place; what it does is keep the mistake inside the
// transfer, and make it visible where it happens instead of where it is noticed.
uint32_t dma_fit(const char* engine, uint32_t pa, uint32_t len);

// ---- timing ----
constexpr uint64_t TB_FREQ = 40500000;  // timebase / decrementer ticks per second
uint64_t now_ticks();                   // guest time, TB units (virtual clock by default)
void timing_init();
// The clock. By default guest time is virtual: it advances with the guest's own execution
// (loop back-edges, TICKS_PER_EDGE each) and the host sleeps to hold it to real time, so a
// replay sees exactly the recording's timeline. GCN_CLOCK=host restores wall-clock time.
bool clock_is_virtual();
void clock_set_scale(double virtual_seconds_per_real_second);  // 0 = unpaced, run flat out
double clock_scale();
void clock_fast_until_replay_end();  // unpaced while a replay lasts, then real time (--fast-forward)
// How fast the emulated CPU is, as a multiple of the console's (GCN_CPU_SCALE): on the
// virtual clock a frame's work is charged 1/N of the time. 1 by default; 2 at most.
void clock_set_cpu_scale(double n);
// The step scale (step.cpp): 1 normally; a game running at twice its native frame rate
// sets 0.5 and calls step_frame() once a game frame.
void step_set_scale(double s);
double step_scale();
void step_frame();
// While a finite value is set it replaces the step scale at every site (step.cpp, a body
// the game integrates in several passes a frame); NAN ends the override.
void step_override(double s);
double clock_cpu_scale();
void clock_update_limit();   // recompute g_vlimit from the next event / decrementer deadline
void clock_pace();           // sleep if virtual time is ahead of real time (virtual clock only)
// The catch-up jumps (clock_pace in cpu.cpp) on or off; GCN_CATCHUP=0 starts with them off.
// Netplay turns them off, since when they come depends on the host's speed.
void clock_set_catchup(bool on);
// Starts pacing again from the present, as after a pause: guest time stood still while the
// host's ran on, and the pacer would otherwise run the guest unpaced until level again.
void clock_reanchor();
// How far virtual time is behind the host's clock, in ns (negative when ahead); 0 off the
// virtual clock. The pacer's own measure: what a catch-up jump would make up.
int64_t clock_behind_ns();
// A catch-up jump that two netplay sides chose together from the same inputs: `ms` of
// virtual time skipped at the first clock_pace after the current back-edge count, which is
// the same point in the guest on both sides. It goes into the input log like any jump, so a
// replay makes it at the same count. Guest thread only.
void clock_shared_jump(uint32_t ms);
// Uncounted guest code (virtual clock only). Between begin and end, the guest's work costs
// no virtual time and takes no interrupt: time reads see the moment the region began, no
// event or interrupt is polled inside it, and at the end the back-edge count is put back to
// where it was, so what follows runs on exactly the clock it would have had without the
// region's code. For work a frontend adds that the console never did (drawing more than the
// game would, say), run from the frontend's own code, which must not shift the game's
// timing. Regions nest. The code inside must not wait on the hardware or switch guest
// threads. See docs/diagnostics.md.
void clock_uncounted_begin();
void clock_uncounted_end();
// A journal of the guest's writes to main RAM, for work whose effects on memory are to be
// undone but for some ranges: an uncounted pass of drawing, say, which must leave its display
// lists but nothing else the game could read. Between begin and end, the first write to each
// RAM page saves the page (RAM is read-only to the host meanwhile, and a write fault does
// it); end puts every saved page back as it was, but for the bytes of the kept ranges (guest
// addresses, [low, high)). Pages wholly inside a kept range are never journaled. Only the
// guest thread may write RAM while a journal is open. Journals don't nest.
struct MemRange {
    uint32_t low, high;
};
void mem_journal_begin(const MemRange* keep, int n);
void mem_journal_end();
// The same, telling `undone` about each run of bytes it puts back, as the guest wrote them
// (guest address, bytes, length; runs a few bytes apart are joined), so that they can be
// redone for a while later: swapped in, used and swapped out again, say.
typedef void (*MemUndoneFn)(uint32_t addr, const uint8_t* written, uint32_t len, void* user);
void mem_journal_end_undone(MemUndoneFn undone, void* user);
size_t mem_journal_pages();  // the pages the open or last journal saved
// Host memory past the end of main RAM, for the results of work a frontend adds that the
// console never did (an extra pass of drawing, say), which the game must not see. It lies at
// physical addresses the console doesn't have (from RAM's end plus its guard of zeros, up to
// 32 MB), so the game never points into it, the state hash leaves it out and the write journal
// doesn't cover it, while the guest's code and the GPU's paths (the write-gather pipe, display
// lists) read and write it as they do RAM. Returns the cached guest address of a block of at
// least `size` bytes, the same block on every call (grown if need be), or 0 if it can't be
// that large. mem_phys_end(pa) is where the memory at physical `pa` ends: RAM's size, or the
// block's end for an address in it (dma_fit uses it).
uint32_t mem_host_block(uint32_t size);
uint32_t mem_phys_end(uint32_t pa);
#ifdef GCN_THREAD_CONTEXT
// The calling thread's context (recomp.h, GCN_THREAD_CONTEXT): the guest memory base its
// recompiled code and mem_r32 and the like use, and the clock its back-edges count on. A
// worker that runs guest code on its own copy of memory sets its base and a clock of its own
// whose limit is never reached (it must never poll); reset puts the shared RAM and clock back.
void thread_context_set(uint8_t* mem, volatile uint64_t* vcount, volatile uint64_t* vlimit);
void thread_context_reset();

// Guest workers (runtime/guest_worker.cpp): a frontend's own host threads that run recompiled
// code beside each other, each on its own copy of guest memory, while the guest threads wait.
// For work whose effects the game must not see (an extra pass of drawing, say), split over
// several cores. A worker has its own RAM (as main RAM was when it began, plus its own
// writes), clock (never polls), write-gather pipe and the PI FIFO registers it writes. What
// its pipe sends to the guest's FIFO is kept, for the frontend to hand over later; what goes
// to memory (display lists) lands in its own memory. Any other hardware access is counted and
// does nothing. The guest threads must not run, nor main RAM change, while workers do. A thread\n// can be a worker for a while and then itself again (the guest thread, say, as one of them).
struct GuestWorker;
GuestWorker* guest_worker_create();  // nullptr if there is no memory for it
// On the guest thread, before workers begin: notes which pages of main RAM were written since
// the last time, for every worker to copy, and the PI FIFO registers they start from.
void guest_workers_prepare();
// On the worker's own host thread: its RAM made the same as main RAM, and the thread then runs
// on its memory, clock and pipe until guest_worker_leave.
void guest_worker_enter(GuestWorker* w);
// The runs of bytes in which the worker's RAM differs from main RAM (as mem_journal_end_undone
// reports them), for pages it wrote since it entered. While main RAM is still as it was at\n// guest_workers_prepare: on any thread, before or after it leaves.
void guest_worker_diff(GuestWorker* w, MemUndoneFn fn, void* user);
void guest_worker_leave(GuestWorker* w);
// After the worker left: `len` bytes at guest address `addr` (in the host block, say) copied
// from its memory into main memory.
void guest_worker_copy_out(GuestWorker* w, uint32_t addr, uint32_t len);
// What its pipe sent to the guest's FIFO since it entered, in order, for the frontend to send on.
const std::vector<uint8_t>& guest_worker_pipe(GuestWorker* w);
// RAM as the worker has it, after it has left.
void guest_worker_read(GuestWorker* w, uint32_t addr, void* out, uint32_t len);
// Hardware accesses it could not do since it entered (nonzero: its results are not to be
// used), and the first one's address.
uint64_t guest_worker_unsupported(GuestWorker* w, uint32_t* first);
// For the runtime: a worker's hardware access and pipe line (mmio.cpp, gx/fifo.cpp).
bool guest_worker_mmio_read(uint32_t a, int size, uint32_t* v);
bool guest_worker_mmio_write(uint32_t a, int size, uint32_t v);
void guest_worker_flush_line();
// And its own copy of the processor's shared registers (the gather pipe's, the locked cache's
// DMA), and what it may not do, by the register's number: counted as unsupported.
uint32_t* guest_worker_sprs();
void guest_worker_refuse(uint32_t what);
#endif
bool clock_uncounted();                // whether a region is open
uint64_t clock_uncounted_edges();      // the back-edges left uncounted so far, for diagnostics
// Pausing (the menu): while a pause is asked for, the guest waits at its next frame
// boundary (gx/fifo.cpp), between frames, where its state is consistent. Guest time is
// virtual, so a pause is invisible to the game and to a replay; when it ends the pacer is
// re-anchored at the present rather than catching up on the time spent paused.
void guest_pause(bool on);   // any thread
bool guest_paused();         // whether the guest is waiting at the gate now
void guest_pause_gate();     // the guest thread, at a frame boundary
void irq_request();          // make the running guest thread poll at its next back-edge
uint64_t host_ns();          // wall clock since start, for diagnostics
void rtc_set_base(time_t utc);  // what the RTC reads at guest time zero (hw/exi.cpp)

// Guest consistency checks (builds with GCN_GUEST_CHECKS). A game project may install a
// function that inspects the guest's own data structures -- its heap, say -- and returns
// nullptr when they are intact or a description of the first thing wrong. The runtime
// calls it at every interrupt poll, after each of its own writes into guest memory (DVD,
// ARAM and locked-cache DMA) and at every presented frame, and on the first failure
// prints the description with the thread dump and stops, so that a corruption is caught
// within a few hundred microseconds of the write that caused it rather than at the crash
// it leads to. With an exact replay that is enough to find the writer: note the word the
// check names, replay with GCN_WATCH_ADDR set to it. The checks are a function of guest
// state only, so they do not perturb a replay. Without the build option the hook is never
// called.
//
// The same points watch one word without the build option: GCN_GUARD=<hex address>
// reports every change to it with where it was noticed, and after a DMA the transfer
// itself (debug_guard_dma), so a word cleared by the runtime's own write is named at once
// and one cleared by the guest is narrowed to the stretch since the last poll.
// The game resetting the console: OSResetSystem (hle.txt), with the SDK's kind -- 0 a
// restart, which reboots the game from the disc, 1 a hot reset, 2 a shutdown -- and the
// reset code the game passes on to itself. A game returns to its title this way (after a
// death, say), and the runtime emulates no reboot, so it ends the run instead: the input
// log is closed, and the frontend's handler starts the game again however it can (a new
// process is a clean console). Without a handler, or for a shutdown, the process exits.
using ResetHandler = void (*)(uint32_t kind, uint32_t code);
void set_reset_handler(ResetHandler fn);
[[noreturn]] void guest_reset(uint32_t kind, uint32_t code);

using GuestCheck = const char* (*)();
void debug_set_guest_check(GuestCheck fn);
void debug_guest_check(const char* where);
void debug_guard_dma(const char* what, uint32_t addr, uint32_t len);

// GCN_PROFILE=<file>: sample the host's program counters while the game runs, and write the
// histogram out at the end (host_profile.cpp). Linux, Android and Windows (with stacks).
void host_profile_start();
void host_profile_dump();

// Scheduled hardware events, run on the guest thread holding the baton.
using EventFn = std::function<void()>;
void event_schedule(uint64_t at_ticks, EventFn fn);
void event_schedule_in(uint64_t delta_ticks, EventFn fn);
void events_run_due();

// ---- interrupts (PI) ----
enum : uint32_t {
    INT_PI = 0x1, INT_RSW = 0x2, INT_DI = 0x4, INT_SI = 0x8, INT_EXI = 0x10, INT_AI = 0x20,
    INT_DSP = 0x40, INT_MEM = 0x80, INT_VI = 0x100, INT_PE_TOKEN = 0x200, INT_PE_FINISH = 0x400,
    INT_CP = 0x800, INT_DEBUG = 0x1000, INT_HSP = 0x2000,
};
void pi_set_interrupt(uint32_t cause, bool set);
void pi_update();
uint32_t pi_read32(uint32_t off);
void pi_write32(uint32_t off, uint32_t v);

// ---- threads ----
struct HostThread;
HostThread* host_current();
CPU* cpu_current();
void threads_start_boot(uint32_t entry);
void threads_request_quit();

// ---- HLE ----
void hle_os_report(CPU* c);
std::string guest_format(CPU* c, uint32_t fmt_addr, int first_gpr, int first_fpr);
std::string guest_str(uint32_t addr, size_t max = 4096);

// Appends the SDK heaps' totals, block counts and largest free block, walked out of guest
// memory (runtime/heap_trace.cpp); with GCN_HEAP set, also the live cells by caller.
void heap_report(std::string& out);
void heap_trace_frame(uint32_t frame);  // GCN_HEAP=<frames>: the report every so many frames

// ---- the guest-state hash (state_hash.cpp) ----
// A digest of everything the guest can read back: main RAM, ARAM and the locked cache,
// with the virtual time. Two runs fed the same inputs that compute the same hash at the
// same frame have the same state there, which is what lockstep play and a replay check
// rely on. GCN_STATE_HASH=<every>[:<file>] writes one at the end of every <every>th
// submitted frame (stderr without a file), with per-megabyte block hashes to say where two
// runs parted; see docs/diagnostics.md. It only reads guest memory, on the guest thread at
// the frame boundary, so the guest sees nothing of it.
struct StateHash { uint64_t all, ram, aram, lc; };
// The guest thread, between frames. The block hashes, when asked for, are per 1 MB.
StateHash state_hash_compute(std::vector<uint64_t>* ram_blocks = nullptr, std::vector<uint64_t>* aram_blocks = nullptr);
// Leaves a range out of every hash from now on, hashed as zeroes: memory a game keeps that
// legitimately differs between runs fed the same inputs. A guest address (RAM or the locked
// cache) or, with `aram`, an ARAM offset. GCN_STATE_HASH_SKIP adds ranges from outside.
void state_hash_exclude(uint32_t addr, uint32_t len, bool aram = false);
void state_hash_frame(uint32_t frame);  // the frame boundary's call (gx/fifo.cpp, gx/xf.cpp)

// Names a guest address. func_name wants a function's first instruction; func_containing
// takes any address inside one, which is what a return address off the stack is.
const char* func_name(uint32_t addr);
const char* func_containing(uint32_t addr, uint32_t* start);

// ---- hw modules ----
void vi_init(); uint16_t vi_read16(uint32_t off); void vi_write16(uint32_t off, uint16_t v);
// Retraces per console field (GCN_VI_RATE, 1 by default): a VI scanning N times as fast, so
// that a game paced on the retrace runs N times its frame rate. The game scales its own
// per-frame steps to match (step_set_scale); see docs/diagnostics.md.
void vi_set_rate(double n);
double vi_rate();
void di_init(const char* iso_path); uint32_t di_read32(uint32_t off); void di_write32(uint32_t off, uint32_t v);
void si_init(); uint32_t si_read32(uint32_t off); void si_write32(uint32_t off, uint32_t v);
void exi_init(); uint32_t exi_read32(uint32_t off); void exi_write32(uint32_t off, uint32_t v);
void ai_init(); uint32_t ai_read32(uint32_t off); void ai_write32(uint32_t off, uint32_t v);
void dsp_init(); uint16_t dsp_read16(uint32_t off); void dsp_write16(uint32_t off, uint16_t v);
void cp_init(); uint16_t cp_read16(uint32_t off); void cp_write16(uint32_t off, uint16_t v);
uint16_t pe_read16(uint32_t off); void pe_write16(uint32_t off, uint16_t v);
void gp_write8(uint8_t v); void gp_write16(uint16_t v); void gp_write32(uint32_t v);
// Diverted gather-pipe output, for drawing a frontend adds in an uncounted region (above).
// Between begin and end, the lines the pipe writes to the GP's FIFO go straight to the command
// processor instead of into the FIFO in RAM: the FIFO's memory, its write pointer and the
// pipe's partial line stay as the game left them, so the game's own commands after it land
// where, and are handed over when, they would have without it. The game's partial line is
// handed over first, as it came first. Output the guest redirects elsewhere meanwhile (a
// display list it builds) is written as always. begin returns false, and diverts nothing,
// when the command processor has not read the FIFO up to its write pointer (the GP stopped
// at a breakpoint, or not linked to the CPU's FIFO): the output then goes into the FIFO as
// before. They don't nest. gp_divert_counts gives how often begin diverted and refused.
bool gp_divert_begin();
void gp_divert_end();
void gp_divert_counts(uint64_t* diverted, uint64_t* refused);
uint32_t efb_peek(uint32_t addr); void efb_poke(uint32_t addr, uint32_t v);

// iso reading
bool iso_read(uint64_t offset, void* dst, uint32_t len);
