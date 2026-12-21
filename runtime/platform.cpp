// Host OS services: POSIX and Windows implementations of platform.h.
#include "platform.h"
#include <cstdlib>
#include <cctype>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

// ===========================================================================
#ifdef _WIN32
// ===========================================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dbghelp.h>
#include <io.h>
#include <fcntl.h>
#include <process.h>
#include <dwmapi.h>
#include <chrono>

void* plat_reserve(size_t size, void* at) {
    return VirtualAlloc(at, size, MEM_RESERVE, PAGE_NOACCESS);
}

void* plat_reserve_watched(size_t size, void* at) {
    return VirtualAlloc(at, size, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_NOACCESS);
}

bool plat_written_pages(void* base, size_t size, bool reset, std::vector<uint32_t>* pages) {
    std::vector<void*> at(size / 4096 + 1);
    ULONG_PTR n = at.size();
    DWORD granularity = 0;
    if (GetWriteWatch(reset ? WRITE_WATCH_FLAG_RESET : 0, base, size, at.data(), &n, &granularity) != 0) return false;
    pages->clear();
    for (ULONG_PTR i = 0; i < n; i++) pages->push_back((uint32_t)(((uint8_t*)at[i] - (uint8_t*)base) / 4096));
    return granularity == 4096;
}

bool plat_reset_written(void* base, size_t size) { return ResetWriteWatch(base, size) == 0; }

bool plat_commit(void* base, size_t size) {
    return VirtualAlloc(base, size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

bool plat_commit_readonly(void* base, size_t size) {
    return VirtualAlloc(base, size, MEM_COMMIT, PAGE_READONLY) != nullptr;
}

// A vectored handler runs first, before any frame's handler or the unhandled filter, so a
// recovered fault never reaches the crash handler, nor a debugger's first look.
static bool (*g_recover)(void*, int);

static LONG WINAPI recover_handler(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2 || !g_recover)
        return EXCEPTION_CONTINUE_SEARCH;
    // ExceptionInformation[0]: 0 a read, 1 a write, 8 an execute (DEP).
    const ULONG_PTR kind = er->ExceptionInformation[0];
    if (kind != 0 && kind != 1) return EXCEPTION_CONTINUE_SEARCH;
    return g_recover((void*)er->ExceptionInformation[1], (int)kind) ? EXCEPTION_CONTINUE_EXECUTION
                                                                   : EXCEPTION_CONTINUE_SEARCH;
}

void plat_set_fault_recovery(bool (*recover)(void* addr, int write)) {
    static bool installed;
    g_recover = recover;
    if (!installed) {
        installed = true;
        AddVectoredExceptionHandler(1, recover_handler);
    }
}

bool plat_protect(void* base, size_t size, bool writable) {
    DWORD old;
    return VirtualProtect(base, size, writable ? PAGE_READWRITE : PAGE_READONLY, &old) != 0;
}

// ---- diagnostics ----
static bool g_sym_ready;

void plat_backtrace_print() {
    HANDLE proc = GetCurrentProcess();
    if (!g_sym_ready) {
        SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME | SYMOPT_LOAD_LINES);
        SymInitialize(proc, nullptr, TRUE);
        g_sym_ready = true;
    }
    void* frames[64];
    USHORT n = CaptureStackBackTrace(1, 64, frames, nullptr);
    // SymFromAddr wants a SYMBOL_INFO with room for the name after it.
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + MAX_SYM_NAME];
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
    for (USHORT i = 0; i < n; i++) {
        DWORD64 addr = (DWORD64)(uintptr_t)frames[i];
        memset(sym, 0, sizeof(SYMBOL_INFO));
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = MAX_SYM_NAME;
        DWORD64 disp = 0;
        const char* name = SymFromAddr(proc, addr, &disp, sym) ? sym->Name : "?";

        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD lineDisp = 0;
        if (SymGetLineFromAddr64(proc, addr, &lineDisp, &line))
            fprintf(stderr, "  %2u %p %s (%s:%lu)\n", i, frames[i], name, line.FileName, line.LineNumber);
        else
            fprintf(stderr, "  %2u %p %s\n", i, frames[i], name);
    }
    fflush(stderr);
}

void plat_watchdog(int seconds, int exit_code) {
    std::thread([seconds, exit_code] {
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        _exit(exit_code);
    }).detach();
}

void plat_exit_now(int code) { _exit(code); }

// _execv joins the arguments with spaces and no quotes, so one with a space in it, such as the
// program's own path, would reach the new process in pieces. Quoted as its argv parser reads it.
static std::string quote_arg(const char* a) {
    if (*a && !strpbrk(a, " \t\"")) return a;
    std::string out = "\"";
    size_t slashes = 0;
    for (; *a; a++) {
        if (*a == '"') out.append(slashes + 1, '\\');
        slashes = *a == '\\' ? slashes + 1 : 0;
        out += *a;
    }
    out.append(slashes, '\\');
    return out + '"';
}

void plat_relaunch(char** argv) {
    fflush(nullptr);
    std::vector<std::string> quoted;
    for (char** a = argv; *a; a++) quoted.push_back(quote_arg(*a));
    std::vector<const char*> args;
    for (const std::string& q : quoted) args.push_back(q.c_str());
    args.push_back(nullptr);
    _execv(argv[0], args.data());
}

bool plat_spawn(const std::string& command, const std::string& dir, bool window) {
    auto widen = [](const std::string& s) {
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        std::wstring w(n > 0 ? n : 1, L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
        return w;
    };
    std::wstring cmd = widen(command), wdir = widen(dir);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    const DWORD base = CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT | (window ? CREATE_NEW_CONSOLE : CREATE_NO_WINDOW);
    // Out of this process's job where the job allows it (a launcher's job may end its
    // processes when this one exits); otherwise in it.
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, base | CREATE_BREAKAWAY_FROM_JOB, nullptr,
                             dir.empty() ? nullptr : wdir.c_str(), &si, &pi);
    if (!ok)
        ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, base, nullptr,
                            dir.empty() ? nullptr : wdir.c_str(), &si, &pi);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

int plat_process_id() { return (int)GetCurrentProcessId(); }

static void (*g_on_interrupt)();
static void (*g_on_fault)(const void*, int);

static BOOL WINAPI console_ctrl_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        // Why the game quits, for the log; a window that only disappears says nothing else.
        fprintf(stderr, "[quit] %s\n", type == CTRL_C_EVENT       ? "Ctrl+C in the console"
                                       : type == CTRL_BREAK_EVENT ? "Ctrl+Break in the console"
                                                                  : "the console window was closed");
        fflush(stderr);
        if (g_on_interrupt) g_on_interrupt();
        return TRUE;
    }
    return FALSE;
}

static LONG WINAPI unhandled_filter(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    const void* addr = nullptr;
    if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) &&
        ep->ExceptionRecord->NumberParameters >= 2)
        addr = (const void*)ep->ExceptionRecord->ExceptionInformation[1];
    if (g_on_fault) g_on_fault(addr, (int)code);
    return EXCEPTION_EXECUTE_HANDLER;
}

void plat_install_crash_handlers(void (*on_interrupt)(), void (*on_fault)(const void*, int)) {
    g_on_interrupt = on_interrupt;
    g_on_fault = on_fault;
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
    SetUnhandledExceptionFilter(unhandled_filter);
    // Don't pop the "program stopped working" dialog in a non-interactive run.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
}

// ---- threads ----
struct ThreadStart { void* (*fn)(void*); void* arg; };

static DWORD WINAPI thread_trampoline(void* p) {
    ThreadStart ts = *(ThreadStart*)p;
    delete (ThreadStart*)p;
    ts.fn(ts.arg);
    return 0;
}

bool plat_thread_start(void* (*fn)(void*), void* arg, size_t stack_size) {
    auto* ts = new ThreadStart{fn, arg};
    // STACK_SIZE_PARAM_IS_A_RESERVATION keeps the large stack reserved rather than
    // committed, so each guest thread costs address space and not RAM.
    HANDLE h = CreateThread(nullptr, stack_size, thread_trampoline, ts,
                            STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) { delete ts; return false; }
    CloseHandle(h);
    return true;
}

void plat_thread_exit() {
    ExitThread(0);
    for (;;) {}  // not reached; keeps [[noreturn]] honest under MSVC
}

// ---- time ----
long plat_utc_offset_seconds() {
    time_t t = time(nullptr);
    struct tm lt;
    if (localtime_s(&lt, &t) != 0) return 0;
    // Re-read the local wall clock as if it were UTC: the difference is the offset,
    // with whatever DST was in effect already folded in by localtime_s.
    time_t as_utc = _mkgmtime(&lt);
    if (as_utc == (time_t)-1) return 0;
    return (long)(as_utc - t);
}

// ---- files ----
bool plat_readable(const char* path) { return path && *path && _access(path, 4) == 0; }

bool plat_replace_file(const char* from, const char* to) {
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) != 0;
}

// Positional reads on a handle opened for overlapped I/O: each read carries its own
// offset, so concurrent DVD reads from guest threads and the audio callback are safe.
struct PlatFile { HANDLE h; };

PlatFile* plat_open_read(const char* path) {
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    return new PlatFile{h};
}

PlatFile* plat_open_read_utf8(const std::string& path) {
    const std::filesystem::path p(std::u8string(path.begin(), path.end()));
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    return new PlatFile{h};
}

void plat_close(PlatFile* f) {
    if (!f) return;
    CloseHandle(f->h);
    delete f;
}

bool plat_read_at(PlatFile* f, uint64_t offset, void* dst, uint32_t len) {
    if (!f) return false;
    // One event per thread rather than per read: the game streams assets off the disc
    // continuously, so this is a hot path. Each thread waits only on its own I/O.
    static thread_local HANDLE t_event = nullptr;
    if (!t_event) {
        t_event = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        if (!t_event) return false;
    }
    uint8_t* out = (uint8_t*)dst;
    uint32_t done = 0;
    while (done < len) {
        OVERLAPPED ov{};
        ov.hEvent = t_event;
        uint64_t off = offset + done;
        ov.Offset = (DWORD)(off & 0xFFFFFFFFu);
        ov.OffsetHigh = (DWORD)(off >> 32);
        DWORD got = 0;
        BOOL ok = ReadFile(f->h, out + done, len - done, &got, &ov);
        if (!ok && GetLastError() == ERROR_IO_PENDING)
            ok = GetOverlappedResult(f->h, &ov, &got, TRUE);
        if (!ok || got == 0) return false;
        done += got;
    }
    return true;
}

// ===========================================================================
#else  // POSIX
// ===========================================================================
#include <csignal>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#include <unistd.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/wait.h>
#ifndef __APPLE__
#include <sys/syscall.h>
#endif
#ifdef __ANDROID__
// bionic has no execinfo.h; unwind by hand and symbolize with dladdr.
#include <android/set_abort_message.h>
#include <dlfcn.h>
#include <unwind.h>
#else
#include <execinfo.h>
#endif

void* plat_reserve(size_t size, void* at) {
    int flags = MAP_PRIVATE | MAP_ANON | MAP_NORESERVE;
#ifdef MAP_FIXED_NOREPLACE
    if (at) flags |= MAP_FIXED_NOREPLACE;
#endif
    void* p = mmap(at, size, PROT_NONE, flags, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    if (at && p != at) {   // a kernel without MAP_FIXED_NOREPLACE takes the address as a hint
        munmap(p, size);
        return nullptr;
    }
    return p;
}

// No write watch here: callers then treat every page as written.
void* plat_reserve_watched(size_t size, void* at) { return plat_reserve(size, at); }
bool plat_written_pages(void*, size_t, bool, std::vector<uint32_t>* pages) {
    pages->clear();
    return false;
}
bool plat_reset_written(void*, size_t) { return false; }

bool plat_commit(void* base, size_t size) {
    return mprotect(base, size, PROT_READ | PROT_WRITE) == 0;
}

bool plat_commit_readonly(void* base, size_t size) {
    return mprotect(base, size, PROT_READ) == 0;
}

// Asked in sig_fault before the crash handler. A signal does not say whether the access
// was a read or a write, so the callback is told -1.
static bool (*g_recover)(void*, int);
void plat_set_fault_recovery(bool (*recover)(void* addr, int write)) { g_recover = recover; }

bool plat_protect(void* base, size_t size, bool writable) {
    return mprotect(base, size, writable ? PROT_READ | PROT_WRITE : PROT_READ) == 0;
}

#ifdef __ANDROID__
namespace {
struct BacktraceState { void** frames; int count; int max; };

_Unwind_Reason_Code bt_frame(struct _Unwind_Context* ctx, void* arg) {
    auto* st = static_cast<BacktraceState*>(arg);
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc) {
        if (st->count >= st->max) return _URC_END_OF_STACK;
        st->frames[st->count++] = reinterpret_cast<void*>(pc);
    }
    return _URC_NO_REASON;
}
}  // namespace

void plat_backtrace_print() {
    void* frames[64];
    BacktraceState st{frames, 0, 64};
    _Unwind_Backtrace(bt_frame, &st);
    for (int i = 0; i < st.count; i++) {
        Dl_info info{};
        if (dladdr(frames[i], &info) && info.dli_sname)
            fprintf(stderr, "  %2d %p %s\n", i, frames[i], info.dli_sname);
        else
            fprintf(stderr, "  %2d %p\n", i, frames[i]);
    }
    fflush(stderr);
}
#else
void plat_backtrace_print() {
    void* bt[64];
    int n = backtrace(bt, 64);
    backtrace_symbols_fd(bt, n, 2);
}
#endif

void plat_watchdog(int seconds, int exit_code) {
    static int s_code;
    s_code = exit_code;
    signal(SIGALRM, [](int) { _exit(s_code); });
    alarm((unsigned)seconds);
}

void plat_exit_now(int code) { _exit(code); }
void plat_relaunch(char** argv) { fflush(nullptr); execv("/proc/self/exe", argv); execvp(argv[0], argv); }

bool plat_spawn(const std::string& command, const std::string& dir, bool) {
#ifdef __ANDROID__
    (void)command;
    (void)dir;
    return false;
#else
    fflush(nullptr);
    const pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        // A grandchild in a session of its own, so it outlives this process and leaves no zombie.
        setsid();
        if (fork() != 0) _exit(0);
        if (!dir.empty() && chdir(dir.c_str()) != 0) _exit(127);
        execl("/bin/sh", "sh", "-c", command.c_str(), (char*)nullptr);
        _exit(127);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
#endif
}

int plat_process_id() { return (int)getpid(); }

static void (*g_on_interrupt)();
static void (*g_on_fault)(const void*, int);

static void sig_interrupt(int sig) {
    // Why the game quits, for the log. write(), as a signal handler may not use stdio.
    const char* msg = sig == SIGTERM ? "[quit] SIGTERM\n" : "[quit] SIGINT\n";
    if (write(2, msg, strlen(msg)) < 0) {}
    if (g_on_interrupt) g_on_interrupt();
}
static void sig_fault(int sig, siginfo_t* si, void*) {
    if (si && g_recover && g_recover(si->si_addr, -1)) return;  // the instruction runs again
    if (g_on_fault) g_on_fault(si ? si->si_addr : nullptr, sig);
    else { signal(sig, SIG_DFL); raise(sig); }
}

void plat_install_crash_handlers(void (*on_interrupt)(), void (*on_fault)(const void*, int)) {
    g_on_interrupt = on_interrupt;
    g_on_fault = on_fault;
    signal(SIGINT, sig_interrupt);
    signal(SIGTERM, sig_interrupt);
    struct sigaction sa = {};
    sa.sa_sigaction = sig_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
}

bool plat_thread_start(void* (*fn)(void*), void* arg, size_t stack_size) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack_size);
    pthread_t th;
    int rc = pthread_create(&th, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    if (rc != 0) fprintf(stderr, "pthread_create: %s (a %zu MB stack)\n", strerror(rc), stack_size >> 20);
    return rc == 0;
}

void plat_thread_exit() {
    pthread_exit(nullptr);
    for (;;) {}  // not reached
}

long plat_utc_offset_seconds() {
    time_t t = time(nullptr);
    struct tm lt;
    localtime_r(&t, &lt);
    return (long)lt.tm_gmtoff;
}

bool plat_readable(const char* path) { return path && *path && access(path, R_OK) == 0; }

bool plat_replace_file(const char* from, const char* to) { return rename(from, to) == 0; }

struct PlatFile { int fd; };

PlatFile* plat_open_read(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return nullptr;
    return new PlatFile{fd};
}

PlatFile* plat_open_read_utf8(const std::string& path) { return plat_open_read(path.c_str()); }

void plat_close(PlatFile* f) {
    if (!f) return;
    close(f->fd);
    delete f;
}

bool plat_read_at(PlatFile* f, uint64_t offset, void* dst, uint32_t len) {
    if (!f) return false;
    uint8_t* out = (uint8_t*)dst;
    uint32_t done = 0;
    while (done < len) {
        ssize_t r = pread(f->fd, out + done, len - done, (off_t)(offset + done));
        if (r <= 0) {
            if (r < 0) fprintf(stderr, "read of %u bytes at %llu failed: %s\n", len, (unsigned long long)offset, strerror(errno));
            return false;
        }
        done += (uint32_t)r;
    }
    return true;
}

#endif

// ===========================================================================
// Presentation
// ===========================================================================
#ifdef _WIN32
// dwmapi is loaded when first wanted, so a host without it still starts.
namespace {
struct Dwm {
    HRESULT(WINAPI* timing)(HWND, DWM_TIMING_INFO*) = nullptr;
    Dwm() {
        if (HMODULE m = LoadLibraryW(L"dwmapi.dll")) {
            timing = (HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*))(void*)GetProcAddress(m, "DwmGetCompositionTimingInfo");
        }
    }
};
const Dwm& dwm() {
    static const Dwm d;
    return d;
}
}  // namespace

bool plat_compositor_timing(int64_t* last_vblank_ns, int64_t* period_ns) {
    if (!dwm().timing) return false;
    DWM_TIMING_INFO ti = {};
    ti.cbSize = sizeof(ti);
    if (FAILED(dwm().timing(nullptr, &ti)) || !ti.qpcRefreshPeriod) return false;
    LARGE_INTEGER f, now;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&now);
    const int64_t steady =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const auto ns = [&](int64_t qpc) { return (int64_t)((double)qpc * 1e9 / (double)f.QuadPart); };
    *last_vblank_ns = steady - ns((int64_t)now.QuadPart - (int64_t)ti.qpcVBlank);
    *period_ns = ns((int64_t)ti.qpcRefreshPeriod);
    return true;
}

#else
bool plat_compositor_timing(int64_t*, int64_t*) { return false; }
#endif

// ===========================================================================
// Shared
// ===========================================================================
static long current_tid() {
#if defined(_WIN32)
    return (long)GetCurrentThreadId();
#elif defined(__APPLE__)
    uint64_t id = 0;
    pthread_threadid_np(nullptr, &id);
    return (long)id;
#else
    return (long)syscall(SYS_gettid);
#endif
}

static void set_thread_name(const char* name) {
#if defined(_WIN32)
    wchar_t w[64];
    if (MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 64)) SetThreadDescription(GetCurrentThread(), w);
#elif defined(__APPLE__)
    pthread_setname_np(name);
#else
    char n[16];  // Linux keeps 15 characters
    snprintf(n, sizeof(n), "%s", name);
    pthread_setname_np(pthread_self(), n);
#endif
}

static std::mutex g_roles_mutex;
static std::vector<std::pair<ThreadRole, long>> g_roles;
static std::vector<PlatThread> g_named;
static void (*g_role_listener)(ThreadRole, long);

void plat_thread_role(ThreadRole role, const char* name) {
    set_thread_name(name);
    const long tid = current_tid();
#if defined(__linux__)
    // The render workers (the vertex transform) yield to the rest when cores are short. A
    // headset gives an app three cores, and in its heaviest scenes the five busy threads
    // wanted more than that: the guest, which sets the pace, spent 90-190 ms of each
    // second runnable and waiting while the transform held its core. The transform has
    // the slack -- a frame's is done while the guest is already on the next -- so it takes
    // the lower priority. GCN_WORKER_NICE sets how much lower (5, a third of the share
    // when contended; 0 leaves it).
    if (role == ThreadRole::RenderWorker) {
        const char* e = getenv("GCN_WORKER_NICE");
        const int nice = e ? atoi(e) : 5;
        if (nice) setpriority(PRIO_PROCESS, (id_t)tid, nice);
    }
#endif
    void (*fn)(ThreadRole, long);
    {
        std::lock_guard<std::mutex> lk(g_roles_mutex);
        g_roles.emplace_back(role, tid);
        g_named.push_back({name, tid});
        fn = g_role_listener;
    }
    if (fn) fn(role, tid);
}

std::vector<PlatThread> plat_threads() {
    std::lock_guard<std::mutex> lk(g_roles_mutex);
    return g_named;
}

bool plat_thread_sched(long tid, uint64_t* run_ns, uint64_t* wait_ns, int* cpu) {
#if defined(__linux__)
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%ld/schedstat", tid);
    FILE* f = fopen(path, "r");
    if (!f) return false;
    unsigned long long run = 0, wait = 0;
    const bool ok = fscanf(f, "%llu %llu", &run, &wait) == 2;
    fclose(f);
    if (!ok) return false;
    *run_ns = run;
    *wait_ns = wait;
    // The core is the 39th field of stat, counted after the parenthesised name, which
    // may itself hold spaces.
    *cpu = -1;
    snprintf(path, sizeof(path), "/proc/self/task/%ld/stat", tid);
    if ((f = fopen(path, "r"))) {
        char buf[1024];
        const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = 0;
        if (const char* q = strrchr(buf, ')')) {
            int field = 2;
            for (q++; *q && field < 39; q++)
                if (*q == ' ') field++;
            if (field == 39) *cpu = atoi(q);
        }
    }
    return true;
#else
    (void)tid; (void)run_ns; (void)wait_ns; (void)cpu;
    return false;
#endif
}

void plat_set_thread_role_listener(void (*fn)(ThreadRole, long)) {
    std::vector<std::pair<ThreadRole, long>> known;
    {
        std::lock_guard<std::mutex> lk(g_roles_mutex);
        g_role_listener = fn;
        known = g_roles;
    }
    if (fn)
        for (const auto& r : known) fn(r.first, r.second);
}

void plat_make_dirs(const std::string& path) {
    if (path.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
}

std::string plat_exe_dir() {
    std::filesystem::path exe;
#if defined(_WIN32)
    std::vector<wchar_t> buf(32768);
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
    if (!n || n >= buf.size()) return {};
    exe = std::filesystem::path(std::wstring(buf.data(), n));
#elif defined(__APPLE__)
    char buf[4096];
    uint32_t size = sizeof buf;
    if (_NSGetExecutablePath(buf, &size) != 0) return {};
    exe = buf;
#else
    std::error_code ec;
    exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) return {};
#endif
    const auto dir = exe.parent_path().u8string();
    return std::string(dir.begin(), dir.end());
}

std::string plat_find_file(const char* dir, const char* suffix) {
    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec), end;
    if (ec) return {};
    const size_t slen = strlen(suffix);
    for (; it != end; it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file(ec)) continue;
        std::string name = it->path().filename().string();
        if (name.size() <= slen) continue;
        std::string tail = name.substr(name.size() - slen);
        bool match = true;
        for (size_t i = 0; i < slen; i++)
            match &= (char)tolower((unsigned char)tail[i]) == (char)tolower((unsigned char)suffix[i]);
        if (match) return it->path().string();
    }
    return {};
}

// Hand a fatal message to the platform's own crash record.
//
// stderr is not enough on Android. The app's stdout and stderr are piped into logcat,
// and logcat is a 256 KiB ring: with `log_frames 1` in vr.txt the theater path alone
// writes a line per display frame and laps the buffer in well under a minute, so by the
// time a crash is noticed the message explaining it has been overwritten. That is not
// hypothetical -- it is how the crash of 2026-10-06 lost its diagnostic entirely.
//
// The abort message goes somewhere else: the tombstone, and the `crash` log buffer,
// neither of which the app's own logging can flush. It survives.
//
// On the desktop, stderr is not enough either, for a different reason: a game started from a
// launcher or by double-clicking has nobody reading it (see plat_log_init), and a log that
// is kept can be capped. So the line also goes to <log dir>/crash.txt, appended with the
// local time, which nothing trims and the next run does not replace.
static std::string g_log_dir;  // set by plat_log_init; empty: no crash.txt

void plat_record_fatal(const char* msg) {
#ifdef __ANDROID__
    android_set_abort_message(msg);
#else
    if (g_log_dir.empty()) return;
    if (FILE* f = fopen((g_log_dir + "/crash.txt").c_str(), "ab")) {
        const time_t t = time(nullptr);
        struct tm lt{};
#ifdef _WIN32
        localtime_s(&lt, &t);
#else
        localtime_r(&t, &lt);
#endif
        char stamp[32];
        strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &lt);
        fprintf(f, "%s  %s\n", stamp, msg);
        fclose(f);
    }
#endif
}

// ---- the run's log, when nobody is reading stderr ----
//
// Started from a launcher (Steam, a desktop shortcut) or a double-click, the process either
// has no stderr at all or gets a console window of its own that closes when it exits. Both
// lose the message a crash leaves -- which is the one message that matters. Such a run sends
// stderr to <dir>/last-run.log instead, replaced each run, the one before kept as
// last-run.prev.log so that relaunching after a crash does not destroy its report.
//
// A stderr that is a file, a pipe or a console someone else is also attached to (the shell
// that started us) is somebody's choice and is left alone.
#ifdef _WIN32
static bool stderr_unattended() {
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) return true;
    switch (GetFileType(h)) {
    case FILE_TYPE_DISK:
    case FILE_TYPE_PIPE: return false;
    case FILE_TYPE_CHAR: {
        DWORD mode;
        if (!GetConsoleMode(h, &mode)) return false;  // NUL or a device: chosen, not lost
        // Only this process on the console: Windows made it for us, and it goes with us.
        DWORD pids[2];
        return GetConsoleProcessList(pids, 2) <= 1;
    }
    default: return true;  // FILE_TYPE_UNKNOWN: nothing there
    }
}

// The log is kept small, since nobody reads the middle of a long run: when it passes three
// head-sizes the first head-size stays, the latest head-size is moved up behind it, and
// output carries on from there. A crash's report is the end of the file, so it is always in
// what is kept, whole. The stream is unbuffered, so the file is complete whenever the
// process ends, by _exit too, and the trim holds the stream's lock so nothing is written
// while it moves things.
static constexpr int64_t kLogHead = 1 << 20;

static void log_trim_loop(HANDLE h) {
    std::vector<char> tail((size_t)kLogHead);
    for (;;) {
        Sleep(2000);
        _lock_file(stderr);
        LARGE_INTEGER size{};
        if (GetFileSizeEx(h, &size) && size.QuadPart > 3 * kLogHead) {
            LARGE_INTEGER at{};
            at.QuadPart = size.QuadPart - kLogHead;
            DWORD got = 0;
            if (SetFilePointerEx(h, at, nullptr, FILE_BEGIN) &&
                ReadFile(h, tail.data(), (DWORD)tail.size(), &got, nullptr)) {
                static const char kMark[] = "\n... [log trimmed: the start of the run is above, the latest output below] ...\n";
                at.QuadPart = kLogHead;
                DWORD put = 0;
                SetFilePointerEx(h, at, nullptr, FILE_BEGIN);
                WriteFile(h, kMark, (DWORD)(sizeof(kMark) - 1), &put, nullptr);
                WriteFile(h, tail.data(), got, &put, nullptr);
                SetEndOfFile(h);
            } else {
                at.QuadPart = 0;
                SetFilePointerEx(h, at, nullptr, FILE_END);  // carry on at the end regardless
            }
        }
        _unlock_file(stderr);
    }
}

static void redirect_unattended_stderr(const std::string& dir) {
    if (!stderr_unattended()) return;
    const std::string log = dir + "/last-run.log", prev = dir + "/last-run.prev.log";
    MoveFileExA(log.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING);
    // Said on the way out, for anyone looking at the console window this run was given.
    fprintf(stderr, "output goes to %s\n", log.c_str());
    fflush(stderr);
    // Read access too: the trim reads the file's size and its tail back.
    if (!freopen(log.c_str(), "w+b", stderr)) return;
    setvbuf(stderr, nullptr, _IONBF, 0);
    HANDLE h = (HANDLE)_get_osfhandle(_fileno(stderr));
    if (h == INVALID_HANDLE_VALUE) return;
    SetStdHandle(STD_ERROR_HANDLE, h);  // for anything that writes to the handle directly
    std::thread(log_trim_loop, h).detach();
}

// A stderr redirected to a file opened with write-through -- PowerShell's
// Start-Process -RedirectStandardError opens its files so -- waits for the disk at every
// write, and the C runtime writes an unbuffered stream that is not a console in pieces: each
// literal run and each conversion of a printf is a write of its own. One line of a few
// hundred characters then took 40-250 ms on the thread that printed it, the guest's
// included, which shows in a paced run as a stop of the game. The same file is opened again
// without write-through, appending, and put on fd 2 and the standard handle in its place.
// Output stays unbuffered and in order: the old handle is no longer written to.
static void stderr_drop_write_through() {
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (h == nullptr || h == INVALID_HANDLE_VALUE || GetFileType(h) != FILE_TYPE_DISK) return;
    using QueryFn = LONG(WINAPI*)(HANDLE, void*, void*, ULONG, int);
    static const auto query = (QueryFn)(void*)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationFile");
    if (!query) return;
    ULONG_PTR status_block[2] = {};
    ULONG mode = 0;
    constexpr int kFileModeInformation = 16;
    constexpr ULONG kWriteThrough = 0x2;  // FILE_WRITE_THROUGH
    if (query(h, status_block, &mode, sizeof(mode), kFileModeInformation) != 0 || !(mode & kWriteThrough)) return;
    HANDLE again = ReOpenFile(h, FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0);
    if (again == INVALID_HANDLE_VALUE) return;
    const int fd = _open_osfhandle((intptr_t)again, _O_WRONLY | _O_BINARY | _O_APPEND);
    if (fd < 0) {
        CloseHandle(again);
        return;
    }
    fflush(stderr);
    if (_dup2(fd, _fileno(stderr)) == 0) SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(_fileno(stderr)));
    _close(fd);
}
#endif

// A crash.txt entry starts "YYYY-MM-DD HH:MM:SS  ".
static bool is_entry(const std::string& s, size_t at) {
    static const char kShape[] = "dddd-dd-dd dd:dd:dd  ";
    for (size_t i = 0; kShape[i]; i++) {
        if (at + i >= s.size()) return false;
        const char c = s[at + i];
        if (kShape[i] == 'd' ? !isdigit((unsigned char)c) : c != kShape[i]) return false;
    }
    return true;
}

std::string plat_last_fatal() {
    if (g_log_dir.empty()) return {};
    FILE* f = fopen((g_log_dir + "/crash.txt").c_str(), "rb");
    if (!f) return {};
    // The end of the file is enough: one message is far shorter than this.
    std::string tail(16384, '\0');
    if (fseek(f, 0, SEEK_END) == 0) {
        const long size = ftell(f);
        fseek(f, size > (long)tail.size() ? size - (long)tail.size() : 0, SEEK_SET);
    }
    tail.resize(fread(&tail[0], 1, tail.size(), f));
    fclose(f);
    for (size_t at = tail.size(); at-- > 0;)
        if ((at == 0 || tail[at - 1] == '\n') && is_entry(tail, at)) return tail.substr(at);
    return {};
}

static std::string trimmed(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n\"");
    const size_t b = s.find_last_not_of(" \t\r\n\"");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

#ifdef _WIN32
static std::string registry_text(const char* key, const char* name) {
    char text[256] = "";
    DWORD size = sizeof(text);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_SZ, nullptr, text, &size) != ERROR_SUCCESS) return {};
    return trimmed(text);
}

std::string plat_os_name() {
    // RtlGetVersion: GetVersionEx tells a program without a manifest an old version.
    const HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    auto version = (LONG(WINAPI*)(OSVERSIONINFOW*))(void*)GetProcAddress(nt, "RtlGetVersion");
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof(v);
    std::string s = "Windows";
    if (version && version(&v) == 0) {
        if (v.dwMajorVersion == 10) s += v.dwBuildNumber >= 22000 ? " 11" : " 10";
        else s += " " + std::to_string(v.dwMajorVersion) + "." + std::to_string(v.dwMinorVersion);
        const std::string release =
            registry_text("SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "DisplayVersion");
        s += " (" + (release.empty() ? "" : release + ", ") + "build " + std::to_string(v.dwBuildNumber) + ")";
    }
    if (auto wine = (const char* (*)())(void*)GetProcAddress(nt, "wine_get_version"))
        s += std::string(" under Wine ") + wine();
    return s;
}

std::string plat_cpu_name() {
    const std::string name =
        registry_text("HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString");
    return name.empty() ? "unknown CPU" : name;
}
#else
// The text after `key`'s separator on the first line of `path` that starts with it.
[[maybe_unused]] static std::string file_value(const char* path, const char* key, char separator) {
    std::string value;
    if (FILE* f = fopen(path, "rb")) {
        char line[512];
        while (value.empty() && fgets(line, sizeof(line), f)) {
            if (strncmp(line, key, strlen(key)) != 0) continue;
            if (const char* p = strchr(line, separator)) value = trimmed(p + 1);
        }
        fclose(f);
    }
    return value;
}

std::string plat_os_name() {
    struct utsname u{};
    const std::string kernel = uname(&u) == 0 ? std::string(u.sysname) + " " + u.release : "unknown OS";
#ifdef __ANDROID__
    return "Android (" + kernel + ")";
#else
    const std::string distro = file_value("/etc/os-release", "PRETTY_NAME=", '=');
    return distro.empty() ? kernel : distro + " (" + kernel + ")";
#endif
}

std::string plat_cpu_name() {
#ifdef __APPLE__
    char text[256] = "";
    size_t size = sizeof(text);
    if (sysctlbyname("machdep.cpu.brand_string", text, &size, nullptr, 0) == 0) return text;
#else
    const std::string name = file_value("/proc/cpuinfo", "model name", ':');
    if (!name.empty()) return name;
#endif
    return "unknown CPU";
}
#endif

void plat_log_init(const char* dir) {
#ifdef _WIN32
    stderr_drop_write_through();
#endif
    if (!dir || !*dir) return;
    plat_make_dirs(dir);
    g_log_dir = dir;
#ifdef _WIN32
    redirect_unattended_stderr(g_log_dir);
#endif
}
