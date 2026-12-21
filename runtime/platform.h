// Host OS services that differ between POSIX and Windows. Implemented in platform.cpp.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// ---- virtual memory ----
// Reserve `size` bytes of address space without committing it. Returns nullptr on failure.
// With `at`, there and nowhere else.
void* plat_reserve(size_t size, void* at = nullptr);
// The same, and the system notes which pages are written (plat_written_pages), where it can:
// on Windows (MEM_WRITE_WATCH). Elsewhere it is plat_reserve, and plat_written_pages says so.
void* plat_reserve_watched(size_t size, void* at = nullptr);
// The pages of [base, base+size), within a plat_reserve_watched reservation, written since
// the reservation or the last reset, as page indices from base (4 KB pages) into `pages`.
// `reset` starts the record again. False if the platform can't tell: then any page may have
// been written.
bool plat_written_pages(void* base, size_t size, bool reset, std::vector<uint32_t>* pages);
bool plat_reset_written(void* base, size_t size);
// Make [base, base+size) readable and writable within an existing reservation.
bool plat_commit(void* base, size_t size);
// Make [base, base+size) readable only, within an existing reservation: zeros, never written.
bool plat_commit_readonly(void* base, size_t size);
// Asked first about every memory fault, on the faulting thread, before the crash handler:
// it returns true if it made the access good (mapped the page, say), and the faulting
// instruction runs again. `write` is 1 for a write, 0 for a read, -1 where the platform
// cannot tell. Installed with or without plat_install_crash_handlers.
void plat_set_fault_recovery(bool (*recover)(void* addr, int write));
// Make committed memory read-only (writable false) or writable again.
bool plat_protect(void* base, size_t size, bool writable);

// ---- diagnostics ----
// Print a symbolized backtrace of the calling thread to stderr.
void plat_backtrace_print();
// Install handlers for interactive interrupt and for memory faults. `on_fault` is
// passed the faulting address (0 if unknown); both callbacks must not return.
void plat_install_crash_handlers(void (*on_interrupt)(), void (*on_fault)(const void* addr, int sig));
// Hard-exit after `seconds` no matter what, so a crash handler can never hang.
void plat_watchdog(int seconds, int exit_code);
// Record a fatal message where the platform keeps crash reports, which on Android is the
// one place the app's own logging cannot overwrite it. See the definition.
// On the desktop, also appended with the time to crash.txt in plat_log_init's folder.
void plat_record_fatal(const char* msg);
// Where the run's diagnostics are kept: the folder for crash.txt (plat_record_fatal) and, on
// Windows when stderr reaches nothing that outlives the process (a launcher, a double-click),
// for last-run.log, which stderr is then sent to. Call first thing in main.
void plat_log_init(const char* dir);
// The last message plat_record_fatal wrote to crash.txt, its time first, or empty. The
// message may run over several lines, and may name files: report::scrub() it before it
// leaves the machine.
std::string plat_last_fatal();
// The host, as a bug report names it: the operating system with its version, and the CPU.
std::string plat_os_name();
std::string plat_cpu_name();
// Exit immediately without running destructors or flushing other threads' buffers.
[[noreturn]] void plat_exit_now(int code);
// Replace this process with a fresh run of the same program and arguments (argv as main
// had it). Returns only if that failed.
void plat_relaunch(char** argv);
// Start `command` as a separate program in `dir` (empty: this one's), and don't wait for it.
// On Windows `command` is a CreateProcess command line; elsewhere /bin/sh -c runs it. With
// `window`, a Windows console program gets a console window of its own, else none. False if
// it did not start. Not on Android.
bool plat_spawn(const std::string& command, const std::string& dir, bool window);
int plat_process_id();

// ---- threads ----
// Start a thread with a `stack_size`-byte stack (reserved, not committed).
bool plat_thread_start(void* (*fn)(void*), void* arg, size_t stack_size);
// Terminate the calling thread. Used when the process is shutting down, so skipping
// destructor/unwind cleanup is intentional.
[[noreturn]] void plat_thread_exit();
// What a host thread does, for a frontend that can tell the OS: a headset runtime's thread
// hints decide which cores and what priority the game's threads get beside its own.
enum class ThreadRole { GuestMain, GuestWorker, RenderMain, RenderWorker };
// Called by a thread about itself: names it (top -H, the profiles) and records its OS
// thread id under `role` for the listener below.
void plat_thread_role(ThreadRole role, const char* name);
// One listener, called with every thread recorded so far and then with each as it is
// recorded, on that thread. Null removes it.
void plat_set_thread_role_listener(void (*fn)(ThreadRole role, long tid));
// The threads recorded so far, by name and OS thread id.
struct PlatThread { const char* name; long tid; };
std::vector<PlatThread> plat_threads();
// What the OS's scheduler says of a thread so far: nanoseconds it has run, nanoseconds it
// has waited runnable for a core, and the core it last ran on. False where the platform
// does not say (Linux and Android do, in /proc).
bool plat_thread_sched(long tid, uint64_t* run_ns, uint64_t* wait_ns, int* cpu);

// ---- time ----
// Seconds to add to UTC to get local wall-clock time, including any DST in effect.
long plat_utc_offset_seconds();

// ---- presentation ----
// The desktop compositor's refresh: its last vertical blank and the period between them,
// in std::chrono::steady_clock nanoseconds (time_since_epoch). False where the platform
// doesn't say (only Windows' DWM does here).
bool plat_compositor_timing(int64_t* last_vblank_ns, int64_t* period_ns);

// ---- files ----
bool plat_readable(const char* path);
// Create `path` and any missing parents. Ignores already-exists.
void plat_make_dirs(const std::string& path);
// Replace `to` with `from`, overwriting an existing file.
bool plat_replace_file(const char* from, const char* to);
// First entry in `dir` whose name ends with `suffix` (case-insensitive), or "".
std::string plat_find_file(const char* dir, const char* suffix);
// The folder the executable is in, in UTF-8, or "" if the platform does not say.
std::string plat_exe_dir();

// A read-only file supporting concurrent positional reads.
struct PlatFile;
PlatFile* plat_open_read(const char* path);
PlatFile* plat_open_read_utf8(const std::string& path);  // the same for a path in UTF-8, on Windows too
void plat_close(PlatFile* f);
bool plat_read_at(PlatFile* f, uint64_t offset, void* dst, uint32_t len);
