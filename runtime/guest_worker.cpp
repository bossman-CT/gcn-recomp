// Guest workers (runtime.h, GCN_THREAD_CONTEXT): host threads that run recompiled code on
// their own copy of guest memory, with their own clock and write-gather pipe, while the guest
// threads wait. See docs/diagnostics.md, "Guest workers".
#include "runtime.h"
#include "platform.h"

#ifdef GCN_THREAD_CONTEXT
#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

uint32_t pi_fifo_base();
uint32_t pi_fifo_end();
uint32_t& pi_fifo_wptr();
const uint32_t* hw_sprs();  // cpu.cpp

namespace {

constexpr uint32_t kPage = 4096;
constexpr uint32_t kRamPages = RAM_SIZE / kPage;
// A worker's memory: its own reservation, laid out as main memory's, with all of physical
// memory below 32 MB committed (RAM, its guard of zeros and the host block), and the locked
// cache. Reads past RAM then find zeros, as they do in main memory.
constexpr size_t kReserve = 0x40000000;
constexpr uint32_t kPhysCommit = 0x02000000;

}  // namespace

struct GuestWorker {
    uint8_t* mem = nullptr;
    volatile uint64_t vcount = 0;
    volatile uint64_t vlimit = UINT64_MAX;  // never polls
    uint8_t gp_buf[64] = {};
    uint32_t gp_len = 0;
    uint32_t pi_base = 0, pi_end = 0, pi_wptr = 0;
    uint32_t direct_wptr = 0;  // the guest's FIFO write pointer: lines to it are kept
    std::vector<uint8_t> direct;
    uint32_t spr[1024] = {};   // the processor's shared registers, as the guest had them
    std::vector<uint8_t> dirty = std::vector<uint8_t>(kRamPages, 1);  // pages to copy at enter
    std::vector<uint32_t> written;
    uint64_t unsupported = 0;
    uint32_t first_unsupported = 0;
};

namespace {

std::mutex g_workers_m;
std::vector<GuestWorker*> g_workers;
uint32_t g_pi_base, g_pi_end, g_pi_wptr;  // the guest's PI FIFO registers at prepare
std::vector<uint32_t> g_main_written;

GuestWorker* self() { return (GuestWorker*)t_gcn.worker; }

void unsupported(GuestWorker* w, uint32_t a) {
    if (!w->unsupported++) w->first_unsupported = a;
}

// A line, or the partial line before the PI FIFO registers change, from the worker's pipe:
// kept if it goes to the guest's FIFO, else written to its memory at its write pointer, which
// moves on as gp_flush32 moves the guest's (wrapping at the end).
void put(GuestWorker* w, const uint8_t* bytes, uint32_t n, bool line) {
    if (w->pi_wptr == w->direct_wptr) {
        w->direct.insert(w->direct.end(), bytes, bytes + n);
        return;
    }
    uint32_t addr = w->pi_wptr & 0x03FFFFFF;
    const uint32_t pa = addr & 0x01FFFFFF;
    if (pa + n > kPhysCommit) {
        unsupported(w, w->pi_wptr);
        return;
    }
    memcpy(w->mem + pa, bytes, n);
    if (!line) {
        w->pi_wptr = (w->pi_wptr & 0x04000000) | ((addr + n) & 0x03FFFFFF);
        return;
    }
    addr += 32;
    if (addr > w->pi_end) {
        addr = w->pi_base;
        w->pi_wptr = (w->pi_wptr ^ 0x04000000) & 0x04000000;
        w->pi_wptr |= addr;
    } else {
        w->pi_wptr = (w->pi_wptr & 0x04000000) | addr;
    }
}

void flush_partial(GuestWorker* w) {
    if (!w->gp_len) return;
    put(w, w->gp_buf, w->gp_len, false);
    w->gp_len = 0;
}

void pipe_write(GuestWorker* w, uint32_t v, int size) {
    for (int i = size - 1; i >= 0; i--) {
        w->gp_buf[w->gp_len++] = (uint8_t)(v >> (8 * i));
        if (w->gp_len >= 32) guest_worker_flush_line();
    }
}

}  // namespace

GuestWorker* guest_worker_create() {
    auto* w = new GuestWorker;
    w->mem = (uint8_t*)plat_reserve_watched(kReserve);
    if (!w->mem || !plat_commit(w->mem, kPhysCommit) || !plat_commit(w->mem + LC_BASE, LC_SIZE)) {
        delete w;
        return nullptr;
    }
    std::lock_guard<std::mutex> lk(g_workers_m);
    g_workers.push_back(w);
    return w;
}

void guest_workers_prepare() {
    const bool known = plat_written_pages(g_mem, RAM_SIZE, true, &g_main_written);
    std::lock_guard<std::mutex> lk(g_workers_m);
    for (GuestWorker* w : g_workers) {
        if (!known) std::fill(w->dirty.begin(), w->dirty.end(), 1);
        else
            for (uint32_t p : g_main_written)
                if (p < kRamPages) w->dirty[p] = 1;
    }
    g_pi_base = pi_fifo_base();
    g_pi_end = pi_fifo_end();
    g_pi_wptr = pi_fifo_wptr();
}

void guest_worker_enter(GuestWorker* w) {
    // The pages it wrote last time differ from main RAM too.
    if (plat_written_pages(w->mem, RAM_SIZE, false, &w->written)) {
        for (uint32_t p : w->written)
            if (p < kRamPages) w->dirty[p] = 1;
    } else {
        std::fill(w->dirty.begin(), w->dirty.end(), 1);
    }
    for (uint32_t p = 0; p < kRamPages;) {
        if (!w->dirty[p]) { p++; continue; }
        uint32_t e = p + 1;
        while (e < kRamPages && w->dirty[e]) e++;
        memcpy(w->mem + p * kPage, g_mem + p * kPage, (e - p) * kPage);
        memset(&w->dirty[p], 0, e - p);
        p = e;
    }
    plat_reset_written(w->mem, RAM_SIZE);
    memcpy(w->mem + LC_BASE, g_mem + LC_BASE, LC_SIZE);
    w->vcount = g_vcount;  // as the guest's clock stood; it counts on from there
    w->gp_len = 0;
    w->pi_base = g_pi_base;
    w->pi_end = g_pi_end;
    w->pi_wptr = g_pi_wptr;
    w->direct_wptr = g_pi_wptr;
    w->direct.clear();
    memcpy(w->spr, hw_sprs(), sizeof w->spr);
    w->unsupported = 0;
    w->first_unsupported = 0;
    thread_context_set(w->mem, &w->vcount, &w->vlimit);
    t_gcn.gp_buf = w->gp_buf;
    t_gcn.gp_len = &w->gp_len;
    t_gcn.worker = w;
}

void guest_worker_diff(GuestWorker* w, MemUndoneFn fn, void* user) {
    if (!plat_written_pages(w->mem, RAM_SIZE, false, &w->written)) {
        w->written.clear();
        for (uint32_t p = 0; p < kRamPages; p++) w->written.push_back(p);
    }
    for (uint32_t pg : w->written) {
        if (pg >= kRamPages) continue;
        const uint8_t* now = w->mem + pg * kPage;
        const uint8_t* was = g_mem + pg * kPage;
        if (!memcmp(now, was, kPage)) continue;
        // The runs that differ, as mem_journal_end_undone finds them.
        for (uint32_t a = 0; a < kPage;) {
            if (now[a] == was[a]) { a++; continue; }
            uint32_t b = a + 1, same = 0;
            for (; b < kPage && same < 8; b++) same = now[b] == was[b] ? same + 1 : 0;
            fn(0x80000000u | (pg * kPage + a), now + a, b - same - a, user);
            a = b;
        }
    }
}

void guest_worker_leave(GuestWorker* w) {
    if (w->gp_len) flush_partial(w);  // what is left in its pipe goes where it was going
    t_gcn.worker = nullptr;
    t_gcn.gp_buf = g_gp_buf;
    t_gcn.gp_len = &g_gp_len;
    thread_context_reset();
}

void guest_worker_copy_out(GuestWorker* w, uint32_t addr, uint32_t len) {
    const uint32_t pa = addr & 0x01FFFFFF;
    if (!len || pa + len > kPhysCommit) return;
    memcpy(g_mem + pa, w->mem + pa, len);
}

void guest_worker_read(GuestWorker* w, uint32_t addr, void* out, uint32_t len) {
    const uint32_t pa = addr & 0x01FFFFFF;
    if (!len || pa + len > kPhysCommit) return;
    memcpy(out, w->mem + pa, len);
}

const std::vector<uint8_t>& guest_worker_pipe(GuestWorker* w) { return w->direct; }

uint64_t guest_worker_unsupported(GuestWorker* w, uint32_t* first) {
    if (first) *first = w->first_unsupported;
    return w->unsupported;
}

uint32_t* guest_worker_sprs() { return self()->spr; }
void guest_worker_refuse(uint32_t what) { unsupported(self(), what); }

void guest_worker_flush_line() {
    GuestWorker* w = self();
    put(w, w->gp_buf, 32, true);
    if (w->gp_len > 32) memmove(w->gp_buf, w->gp_buf + 32, w->gp_len - 32);
    w->gp_len -= 32;
}

// The PI's FIFO registers, its own, and the pipe. Anything else (the CP's registers, any other
// device) would reach state the guest threads share: it is counted (guest_worker_unsupported),
// reads get zero and writes are dropped, and the caller is to throw the worker's work away.
bool guest_worker_mmio_read(uint32_t a, int size, uint32_t* v) {
    GuestWorker* w = self();
    if (!w) return false;
    const uint32_t off = a & 0xFFFF;
    if ((off >> 12) == 0x3) {
        uint32_t r;
        switch (off & 0xFFC) {
        case 0x0C: r = w->pi_base; break;
        case 0x10: r = w->pi_end; break;
        case 0x14: r = w->pi_wptr; break;
        default: unsupported(w, a); *v = 0; return true;
        }
        *v = size == 4 ? r : (off & 2) ? (r & 0xFFFF) : (r >> 16);
        return true;
    }
    unsupported(w, a);
    *v = 0;
    return true;
}

bool guest_worker_mmio_write(uint32_t a, int size, uint32_t v) {
    GuestWorker* w = self();
    if (!w) return false;
    const uint32_t off = a & 0xFFFF;
    if ((off >> 12) == 0x8) {
        pipe_write(w, v, size);
        return true;
    }
    if ((off >> 12) == 0x3 && size == 4) {
        switch (off & 0xFFC) {
        case 0x0C: flush_partial(w); w->pi_base = v & 0x03FFFFE0; return true;  // masks as pi_write32
        case 0x10: flush_partial(w); w->pi_end = v & 0x07FFFFE0; return true;
        case 0x14: flush_partial(w); w->pi_wptr = v & 0x07FFFFE0; return true;
        }
    }
    unsupported(w, a);
    return true;
}

#endif  // GCN_THREAD_CONTEXT
