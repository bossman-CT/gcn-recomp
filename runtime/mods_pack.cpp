// The maker that knows no formats, and what every maker needs. See mods_pack.h.
#include "mods_pack.h"
#include <algorithm>
#include <map>

namespace mods {

static Maker g_maker;  // set before main, so it must need no initializer of its own
static const char* g_folder;
void set_maker(Maker m, const char* folder) {
    g_maker = m;
    g_folder = folder;
}
const char* maker_folder() { return g_folder; }
Maker maker() { return g_maker ? g_maker : make_whole_files; }

void make_whole_files(Work& w) {
    std::map<size_t, size_t> last;  // the disc's file, and the change that has it
    for (size_t i = 0; i < w.changes.size(); i++) {
        const Change& c = w.changes[i];
        if (!c.inside.empty() || c.file == kNoFile) {
            w.refused.push_back({i, "the disc has no file with this path"});
            continue;
        }
        const auto [it, fresh] = last.try_emplace(c.file, i);
        if (fresh) continue;
        w.lost.push_back({it->second, i, w.disc[c.file].path});
        it->second = i;
    }
    for (const auto& [file, change] : last)
        w.made.push_back({file, {{Part::kMod, change, 0, w.changes[change].size, {}}}});
}

DiscPaths::DiscPaths(const std::vector<DiscFile>& disc) {
    for (size_t i = 0; i < disc.size(); i++) by_path_.push_back({lower(disc[i].path), i});
    std::sort(by_path_.begin(), by_path_.end());
}

long DiscPaths::find(const std::string& rel, std::string& inside) const {
    const std::string want = lower(rel);
    inside.clear();
    for (size_t end = want.size();;) {
        const std::string path = want.substr(0, end);
        const auto it = std::lower_bound(by_path_.begin(), by_path_.end(), path,
                                         [](const auto& a, const std::string& b) { return a.first < b; });
        if (it != by_path_.end() && it->first == path) {
            if (end < rel.size()) inside = rel.substr(end + 1);
            return (long)it->second;
        }
        end = end ? want.rfind('/', end - 1) : std::string::npos;
        if (end == std::string::npos) return -1;
    }
}

uint64_t made_size(const Work& w, const Made& m) {
    uint64_t size = 0;
    for (const Part& p : m.parts) {
        const uint64_t has = p.from == Part::kBytes  ? p.bytes.size()
                             : p.from == Part::kDisc ? (p.of < w.disc.size() ? w.disc[p.of].size : 0)
                                                     : (p.of < w.changes.size() ? w.changes[p.of].size : 0);
        if (!p.size || (uint64_t)p.at + p.size > has) return 0;
        size += p.size;
    }
    return size;
}

}  // namespace mods
