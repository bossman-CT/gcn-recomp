// A sampling profiler of the host code, for devices where perf will not run: a Quest's
// SELinux policy refuses perf_event_open to the shell, so simpleperf cannot record there.
//
// GCN_PROFILE=<file> arms a profiling timer (ITIMER_PROF, 1 kHz of CPU time across the
// process). Its signal lands on whichever thread was running, and the handler records
// that thread's program counter. host_profile_dump() writes one line per distinct
// location, most frequent first:
//
//   <count> <thread id> <module>+0x<offset>
//
// The offsets are into the module as loaded, which is what llvm-addr2line takes:
//   llvm-addr2line -f -C -e <the unstripped binary> 0x<offset> ...
// tools/profile_report.py does that and sums by function.
//
// On Windows (x86-64) a sampler thread does the same with call stacks: every millisecond
// it stops each other thread of the process (SuspendThread), reads its context and walks
// its stack with the unwind tables (RtlVirtualUnwind), then lets it go on. A sample is
// weighted by the CPU cycles the thread used since its last sample (QueryThreadCycleTime),
// so a waiting thread adds nothing and the weights add up to each thread's CPU time. The
// file then has one line per distinct stack, heaviest first, innermost frame first:
//
//   <cycles> <thread id> <module>+0x<rva>;<module>+0x<rva>;...
//
// after `# thread <id> <name> <cycles>` lines and `# tsc <Hz>`, which turn cycles into
// seconds. The offsets are relative to the module's base (add the image base for
// llvm-addr2line); tools/profile_stacks.py symbolises them and sums by function, self and
// inclusive, per thread. GCN_PROFILE_SECONDS=<n> writes the file that long after sampling
// starts, so a profile of one stretch needs no clean exit.
//
// Elsewhere both calls do nothing.
#include "runtime.h"
#include <cstdio>
#include <cstdlib>

#if defined(__linux__) && (defined(__aarch64__) || defined(__x86_64__))
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <dlfcn.h>
#include <map>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
constexpr size_t kMaxSamples = 1u << 22;  // over an hour at 1 kHz
struct Sample { uintptr_t pc; uint32_t tid; };
Sample* g_samples;
std::atomic<size_t> g_count{0};

void on_prof(int, siginfo_t*, void* ctx) {
    const size_t i = g_count.fetch_add(1, std::memory_order_relaxed);
    if (i >= kMaxSamples) return;
    const ucontext_t* uc = (const ucontext_t*)ctx;
#if defined(__aarch64__)
    g_samples[i].pc = (uintptr_t)uc->uc_mcontext.pc;
#else
    g_samples[i].pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#endif
    g_samples[i].tid = (uint32_t)syscall(SYS_gettid);
}
}  // namespace

void host_profile_start() {
    if (!getenv("GCN_PROFILE") || g_samples) return;
    g_samples = (Sample*)calloc(kMaxSamples, sizeof(Sample));
    struct sigaction sa{};
    sa.sa_sigaction = on_prof;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, nullptr);
    // GCN_PROFILE_DELAY=<seconds> starts sampling that long after boot, so a profile can
    // be of one stretch of a replayed route rather than everything before it too.
    // ITIMER_PROF counts CPU time, so the delay is taken as wall time by a thread instead.
    const int delay = getenv("GCN_PROFILE_DELAY") ? atoi(getenv("GCN_PROFILE_DELAY")) : 0;
    auto arm = [] {
        itimerval tv{};
        tv.it_interval.tv_usec = 1000;
        tv.it_value.tv_usec = 1000;
        setitimer(ITIMER_PROF, &tv, nullptr);
    };
    if (delay > 0) {
        std::thread([delay, arm] {
            std::this_thread::sleep_for(std::chrono::seconds(delay));
            arm();
        }).detach();
    } else {
        arm();
    }
    fprintf(stderr, "profiling to %s%s\n", getenv("GCN_PROFILE"), delay > 0 ? " after a delay" : "");
}

void host_profile_dump() {
    const char* path = getenv("GCN_PROFILE");
    if (!path || !g_samples) return;
    itimerval off{};
    setitimer(ITIMER_PROF, &off, nullptr);
    const size_t n = std::min(g_count.load(), kMaxSamples);
    std::map<std::pair<uintptr_t, uint32_t>, uint32_t> hist;
    for (size_t i = 0; i < n; i++) hist[{g_samples[i].pc, g_samples[i].tid}]++;
    std::vector<std::pair<uint32_t, std::pair<uintptr_t, uint32_t>>> rows;
    for (const auto& [k, v] : hist) rows.push_back({v, k});
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    FILE* f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "# %zu samples\n", n);
    for (const auto& [count, k] : rows) {
        Dl_info info{};
        if (dladdr((void*)k.first, &info) && info.dli_fname) {
            const char* name = info.dli_fname;
            for (const char* s = name; *s; s++) if (*s == '/') name = s + 1;
            fprintf(f, "%u %u %s+0x%lx\n", count, k.second, name,
                    (unsigned long)(k.first - (uintptr_t)info.dli_fbase));
        } else {
            fprintf(f, "%u %u ?+0x%lx\n", count, k.second, (unsigned long)k.first);
        }
    }
    fclose(f);
    fprintf(stderr, "profile: %zu samples written to %s\n", n, path);
}

#elif defined(_WIN32) && defined(__x86_64__)
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <intrin.h>

namespace {
constexpr int kDepth = 64;
struct Tracked { DWORD tid; HANDLE h; ULONG64 last_cycles; ULONG64 total; std::string name; };
std::mutex g_mutex;
std::unordered_map<std::string, ULONG64> g_stacks;  // key: tid + frames, raw bytes
std::map<DWORD, Tracked> g_threads;
std::atomic<bool> g_running{false}, g_dumped{false};
double g_tsc_hz;
uint64_t g_samples_taken;

std::string thread_name(HANDLE h) {
    PWSTR w = nullptr;
    std::string out;
    if (SUCCEEDED(GetThreadDescription(h, &w)) && w) {
        char buf[128];
        if (WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof(buf), nullptr, nullptr)) out = buf;
        LocalFree(w);
    }
    for (char& c : out) if (c == ' ') c = '_';
    return out.empty() ? "-" : out;
}

void refresh_threads(DWORD self) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    const DWORD pid = GetCurrentProcessId();
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        auto it = g_threads.find(te.th32ThreadID);
        if (it != g_threads.end()) {
            it->second.name = thread_name(it->second.h);  // names come after the thread starts
            continue;
        }
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                              FALSE, te.th32ThreadID);
        if (!h) continue;
        Tracked t{te.th32ThreadID, h, 0, 0, thread_name(h)};
        QueryThreadCycleTime(h, &t.last_cycles);
        g_threads[te.th32ThreadID] = t;
    }
    CloseHandle(snap);
}

// Walks a stopped thread's stack. Nothing here may allocate or take a lock the stopped
// thread could hold, so it only reads the context and the unwind tables.
int walk(HANDLE h, DWORD64* pcs) {
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (!GetThreadContext(h, &ctx)) return 0;
    int n = 0;
    while (n < kDepth && ctx.Rip) {
        pcs[n++] = ctx.Rip;
        DWORD64 base = 0;
        PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx.Rip, &base, nullptr);
        if (!fe) {
            if (n > 1) break;  // a leaf function has no entry: its return address is at rsp
            ctx.Rip = *(DWORD64*)ctx.Rsp;
            ctx.Rsp += 8;
            continue;
        }
        PVOID handler_data = nullptr;
        DWORD64 frame = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, fe, &ctx, &handler_data, &frame, nullptr);
    }
    return n;
}

void write_profile();

void sampler(int seconds) {
    const DWORD self = GetCurrentThreadId();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    timeBeginPeriod(1);
    LARGE_INTEGER f, q0, q1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q0);
    const uint64_t r0 = __rdtsc();
    const ULONGLONG start = GetTickCount64();
    ULONGLONG last_refresh = 0;
    DWORD64 pcs[kDepth];
    std::string key;
    while (g_running.load()) {
        const ULONGLONG now = GetTickCount64();
        std::lock_guard<std::mutex> lk(g_mutex);
        if (now - last_refresh >= 250) { refresh_threads(self); last_refresh = now; }
        for (auto& [tid, t] : g_threads) {
            ULONG64 c = 0;
            if (!QueryThreadCycleTime(t.h, &c)) continue;
            const ULONG64 used = c - t.last_cycles;
            t.last_cycles = c;
            if (used == 0) continue;
            if (SuspendThread(t.h) == (DWORD)-1) continue;
            const int n = walk(t.h, pcs);
            ResumeThread(t.h);
            t.total += used;
            g_samples_taken++;
            key.assign((const char*)&tid, sizeof(tid));
            key.append((const char*)pcs, n * sizeof(DWORD64));
            g_stacks[key] += used;
        }
        if (seconds > 0 && now - start >= (ULONGLONG)seconds * 1000) break;
        // Released before the sleep, so the dump can take it.
        g_mutex.unlock();
        Sleep(1);
        g_mutex.lock();
    }
    QueryPerformanceCounter(&q1);
    g_tsc_hz = double(__rdtsc() - r0) * f.QuadPart / double(q1.QuadPart - q0.QuadPart);
    timeEndPeriod(1);
    if (g_running.exchange(false)) write_profile();
}

struct Module { DWORD64 base, end; std::string name; };

void write_profile() {
    if (g_dumped.exchange(true)) return;
    const char* path = getenv("GCN_PROFILE");
    std::vector<Module> mods;
    HMODULE hm[1024];
    DWORD need = 0;
    if (EnumProcessModules(GetCurrentProcess(), hm, sizeof(hm), &need)) {
        for (DWORD i = 0; i < std::min<DWORD>(need / sizeof(HMODULE), 1024); i++) {
            MODULEINFO mi{};
            char name[MAX_PATH];
            if (!GetModuleInformation(GetCurrentProcess(), hm[i], &mi, sizeof(mi))) continue;
            if (!GetModuleBaseNameA(GetCurrentProcess(), hm[i], name, sizeof(name))) continue;
            mods.push_back({(DWORD64)mi.lpBaseOfDll, (DWORD64)mi.lpBaseOfDll + mi.SizeOfImage, name});
        }
    }
    auto where = [&](DWORD64 a) {
        char buf[300];
        for (const Module& m : mods)
            if (a >= m.base && a < m.end) {
                snprintf(buf, sizeof(buf), "%s+0x%llx", m.name.c_str(), (unsigned long long)(a - m.base));
                return std::string(buf);
            }
        snprintf(buf, sizeof(buf), "?+0x%llx", (unsigned long long)a);
        return std::string(buf);
    };
    std::lock_guard<std::mutex> lk(g_mutex);
    FILE* f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "# %llu samples\n# tsc %.0f\n", (unsigned long long)g_samples_taken, g_tsc_hz);
    for (const auto& [tid, t] : g_threads)
        if (t.total) fprintf(f, "# thread %lu %s %llu\n", tid, t.name.c_str(), (unsigned long long)t.total);
    std::vector<std::pair<ULONG64, const std::string*>> rows;
    for (const auto& [k, v] : g_stacks) rows.push_back({v, &k});
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& [cycles, k] : rows) {
        DWORD tid;
        memcpy(&tid, k->data(), sizeof(tid));
        const size_t n = (k->size() - sizeof(tid)) / sizeof(DWORD64);
        const DWORD64* pcs = (const DWORD64*)(k->data() + sizeof(tid));
        fprintf(f, "%llu %lu ", (unsigned long long)cycles, tid);
        for (size_t i = 0; i < n; i++) fprintf(f, "%s%s", i ? ";" : "", where(pcs[i]).c_str());
        fputc('\n', f);
    }
    fclose(f);
    fprintf(stderr, "profile: %llu samples written to %s\n", (unsigned long long)g_samples_taken, path);
}
}  // namespace

void host_profile_start() {
    const char* path = getenv("GCN_PROFILE");
    if (!path || g_running.exchange(true)) return;
    const int delay = getenv("GCN_PROFILE_DELAY") ? atoi(getenv("GCN_PROFILE_DELAY")) : 0;
    const int seconds = getenv("GCN_PROFILE_SECONDS") ? atoi(getenv("GCN_PROFILE_SECONDS")) : 0;
    std::thread([delay, seconds] {
        if (delay > 0) Sleep(delay * 1000);
        sampler(seconds);
    }).detach();
    fprintf(stderr, "profiling to %s%s\n", path, delay > 0 ? " after a delay" : "");
}

void host_profile_dump() {
    if (!g_running.exchange(false)) return;
    Sleep(5);  // the sampler sees the flag at its next pass
    write_profile();
}

#else
void host_profile_start() {}
void host_profile_dump() {}
#endif
