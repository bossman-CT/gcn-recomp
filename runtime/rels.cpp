// Relocatable modules: the SDK's .rel files, linked by OSLink wherever the game allocates.
//
// The recompiler compiles each module at a canonical address (recomp/rel.py lays them out
// above RAM) and the game links its own copy wherever it likes, which may differ from run
// to run. Two things tie the two together:
//
//   * Every instruction whose immediate the linker would patch with an address in a module
//     (the HA/HI/LO halves of a lis/addi or lis/lwz pair) is generated as an expression on
//     g_rel_base, the section's current base, so it computes what the linker would have
//     written. Branches between functions need nothing: the canonical link resolved them,
//     and each is a C call. Data the linker relocates is in guest memory as the game
//     linked it.
//   * A code address the game holds -- a callback, a vtable entry, a jump table's target --
//     is where the game linked the module. rels_canon maps it to the canonical address,
//     which the function table and the module's jump tables are keyed by.
//
// The generated code calls rels_linked after every successful OSLink/OSLinkFixed and
// rels_unlinked before every OSUnlink. An unlinked module's code stays mapped until
// something is linked over it, as its bytes stay in memory on the console.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "platform.h"
#include "recomp.h"
#include "runtime.h"

uint32_t g_rel_base[REL_MAX_MODULES * REL_MAX_SECTIONS];

namespace {

// The executable sections currently linked: [base, base + size) maps to canon.
struct Live { uint32_t base, size, canon, module, info; };
constexpr int MAX_LIVE = 512;
Live g_live[MAX_LIVE];
std::atomic<int> g_live_count{0};

// Which of the recompiled modules is the one at `info`. Modules may share an id, so the
// id selects the candidates and the section sizes choose among them. OSLink rewrites the
// section table's offsets (and the table's own pointer) but not its sizes, so this gives
// the same answer before a link, after it and before an unlink.
bool sizes_match(const RecompRel& m, uint32_t info) {
    const uint32_t nsec = LD32(info + 0x0C);
    uint32_t table = LD32(info + 0x10);
    if (table < 0x80000000u) table += info;
    if (nsec > REL_MAX_SECTIONS) return false;
    uint32_t sizes[REL_MAX_SECTIONS] = {};
    for (uint32_t i = 0; i < m.count; i++) {
        if (m.sections[i].index >= nsec) return false;
        sizes[m.sections[i].index] = m.sections[i].size;
    }
    for (uint32_t i = 0; i < nsec; i++)
        if (LD32(table + i * 8 + 4) != sizes[i]) return false;
    return true;
}

int module_index(uint32_t info) {
    const uint32_t id = LD32(info);
    for (uint32_t k = 0; k < g_recomp_rel_count; k++)
        if (g_recomp_rels[k].id == id && sizes_match(g_recomp_rels[k], info)) return (int)k;
    return -1;
}

// Whether each module is linked now, and when it was last linked.
bool g_linked[REL_MAX_MODULES];
uint32_t g_link_stamp[REL_MAX_MODULES];
uint32_t g_link_counter;

void forget(uint32_t info) {
    int n = g_live_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++)
        if (g_live[i].info == info) g_live[i].size = 0;
}

// A new section over [base, base + size) replaces whatever was mapped there, including the
// code of a module unlinked earlier (rels_unlinked).
void forget_overlapping(uint32_t base, uint32_t size) {
    int n = g_live_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++)
        if (g_live[i].size && base < g_live[i].base + g_live[i].size && g_live[i].base < base + size) g_live[i].size = 0;
}

// The module's file as it is before the link: header, section table, sections, import
// table and relocations, whichever ends last. Relocation lists end at R_DOLPHIN_END.
uint32_t unlinked_size(uint32_t info) {
    const uint32_t nsec = LD32(info + 0x0C), table = LD32(info + 0x10);
    const uint32_t imp_off = LD32(info + 0x28), imp_size = LD32(info + 0x2C);
    uint32_t end = std::max(table + nsec * 8, imp_off + imp_size);
    for (uint32_t i = 0; i < nsec; i++) {
        const uint32_t off = LD32(info + table + i * 8) & ~1u, size = LD32(info + table + i * 8 + 4);
        if (off) end = std::max(end, off + size);
    }
    for (uint32_t k = 0; k < imp_size / 8; k++) {
        uint32_t p = LD32(info + imp_off + k * 8 + 4);
        for (uint32_t guard = 0; guard < 0x1000000; guard++, p += 8)
            if (LD8(info + p + 2) == 203) { p += 8; break; }  // R_DOLPHIN_END
        end = std::max(end, p);
    }
    return end;
}

// The module's name, from the string table the game gave OSSetStringTable (the OS keeps it
// at 0x800030D0): its last path component without the extension, as the build names the
// module's files.
std::string module_name(uint32_t info) {
    const uint32_t strings = LD32(0x800030D0), off = LD32(info + 0x14), len = LD32(info + 0x18);
    char buf[64];
    snprintf(buf, sizeof buf, "module%u", LD32(info));
    if (!strings || !len || len > 256) return buf;
    std::string path;
    for (uint32_t i = 0; i < len; i++) {
        char ch = (char)LD8(strings + off + i);
        if (!ch) break;
        path += ch;
    }
    size_t slash = path.find_last_of("\\/");
    if (slash != std::string::npos) path = path.substr(slash + 1);
    size_t dot = path.find_last_of('.');
    if (dot != std::string::npos) path = path.substr(0, dot);
    return path.empty() ? std::string(buf) : path;
}

}  // namespace

// Before a link: a module that was not recompiled is one the game assembled in memory.
// GCN_REL_DUMP=<dir> writes it there as <name>.rel, exactly as OSLink is about to see it,
// for the build to recompile (gcn_add_game's REL_RUNTIME); GCN_REL_DUMP_WANT=a,b ends the
// run once those are written.
void rels_linking(uint32_t info) {
    if (module_index(info) >= 0) return;
    const char* dir = getenv("GCN_REL_DUMP");
    if (!dir) return;
    const std::string name = module_name(info);
    const uint32_t size = unlinked_size(info);
    const std::string path = std::string(dir) + "/" + name + ".rel";
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) fatal("GCN_REL_DUMP: cannot write %s", path.c_str());
    for (uint32_t i = 0; i < size; i++) fputc(LD8(info + i), f);
    fclose(f);
    fprintf(stderr, "[rels] %s (module %u, %u bytes) written to %s\n", name.c_str(), LD32(info), size, path.c_str());
    static std::string done;
    done += "," + name + ",";
    if (const char* want = getenv("GCN_REL_DUMP_WANT")) {
        std::string w = want;
        size_t p = 0;
        bool all = true;
        while (p <= w.size()) {
            size_t q = w.find(',', p);
            if (q == std::string::npos) q = w.size();
            if (q > p && done.find("," + w.substr(p, q - p) + ",") == std::string::npos) all = false;
            p = q + 1;
        }
        if (all) { fflush(stderr); plat_exit_now(0); }
    }
}

void rels_linked(uint32_t info) {
    const uint32_t id = LD32(info);
    const int k = module_index(info);
    if (k < 0) {
        LOG(LOG_OS, "OSLink: module %u at %08X was not recompiled (no module with this id and these section sizes)\n", id, info);
        return;
    }
    if (k >= REL_MAX_MODULES) fatal("rels: too many modules");
    forget(info);
    g_linked[k] = true;
    g_link_stamp[k] = ++g_link_counter;
    if (g_log_enabled[LOG_OS]) {
        for (uint32_t j = 0; j < g_recomp_rel_count && j < REL_MAX_MODULES; j++)
            if ((int)j != k && g_linked[j] && g_recomp_rels[j].id == id)
                LOG(LOG_OS, "OSLink: %s and %s, both module id %u, are linked at once\n",
                    g_recomp_rels[k].name, g_recomp_rels[j].name, id);
    }
    // After a link the header's section table pointer and each section's offset are
    // absolute; the low bit of an offset marks an executable section.
    uint32_t table = LD32(info + 0x10);
    if (table < 0x80000000u) table += info;
    const RecompRel& m = g_recomp_rels[k];
    for (uint32_t i = 0; i < m.count; i++) {
        const RecompRelSection& s = m.sections[i];
        const uint32_t base = LD32(table + s.index * 8) & ~1u;
        g_rel_base[k * REL_MAX_SECTIONS + s.index] = base;
        if (!s.exec) continue;
        forget_overlapping(base, s.size);
        int n = g_live_count.load(std::memory_order_relaxed);
        int slot = -1;
        for (int j = 0; j < n; j++)
            if (!g_live[j].size) { slot = j; break; }
        if (slot < 0) {
            if (n == MAX_LIVE) fatal("rels: too many linked sections");
            slot = n;
        }
        g_live[slot] = {base, s.size, s.canon, (uint32_t)k, info};
        if (slot == n) g_live_count.store(n + 1, std::memory_order_release);
    }
    if (g_log_enabled[LOG_OS]) {
        char secs[REL_MAX_SECTIONS * 16] = "";
        size_t n = 0;
        for (uint32_t i = 0; i < m.count && n < sizeof secs - 16; i++)
            n += snprintf(secs + n, sizeof secs - n, " %u:%08X", m.sections[i].index,
                          g_rel_base[k * REL_MAX_SECTIONS + m.sections[i].index]);
        LOG(LOG_OS, "OSLink: %s (module %u) at %08X, sections%s\n", m.name, id, info, secs);
    }
}

// OSUnlink takes a module off the OS's list and leaves its code and data in memory, as they
// stay on the console until something else is put there. A game may still call into it --
// a callback an object of the module registered, run once more after the unlink -- so its
// code stays mapped, and its section bases stay, until a link overlaps the range
// (forget_overlapping) or the module itself is linked again.
void rels_unlinked(uint32_t info) {
    const int k = module_index(info);
    if (k < 0) return;
    if (k < REL_MAX_MODULES) g_linked[k] = false;
    LOG(LOG_OS, "OSUnlink: %s at %08X\n", g_recomp_rels[k].name, info);
}

uint32_t rels_section_address(uint32_t module_id, uint32_t section) {
    // Of several modules with the id, the one linked last.
    int best = -1;
    for (uint32_t k = 0; k < g_recomp_rel_count && k < REL_MAX_MODULES; k++)
        if (g_recomp_rels[k].id == module_id && g_link_stamp[k] && (best < 0 || g_link_stamp[k] > g_link_stamp[best]))
            best = (int)k;
    if (best < 0 || section >= REL_MAX_SECTIONS) return 0;
    return g_rel_base[best * REL_MAX_SECTIONS + section];
}

uint32_t rels_canon(uint32_t a) {
    int n = g_live_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++) {
        const Live& l = g_live[i];
        if (a - l.base < l.size) return l.canon + (a - l.base);
    }
    return a;
}
