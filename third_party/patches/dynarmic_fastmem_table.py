# A compact fastmem patch table for dynarmic (run by dynarmic-ps5.py, with its sedit / rep / x64 / sys).
#
# Why: dynarmic keeps, for every memory instruction it translates, where the fault path is
# (FastmemPatchInfo: resume, callback, marker, recompile) in a tsl::robin_map<u64, ...>: ~56 bytes an
# entry, the table up to half empty after each doubling. An Unreal game's ~450 MB of translated code
# has millions of them: Fortnite's heap grew with its code, ~12 MB of heap for each MB of code, 5.4 GB
# in all, until the console had none left (2026-11-29). Here: 12 bytes an entry (32-bit offsets from
# the first location, the code cache being far under 2 GB), in a vector sorted by location (entries
# come in order as code is emitted; a lookup happens only on a fastmem fault), and the marker kept only
# for entries that recompile (none for the games that turn recompiling off, arm_cpu.cpp).

FASTMEM_TABLE_H = r'''// Hydroid: a compact fastmem patch table (third_party/patches/dynarmic_fastmem_table.py)
#pragma once

#include <algorithm>
#include <climits>
#include <cstdint>
#include <optional>
#include <vector>

#include <tsl/robin_map.h>

namespace Dynarmic::Backend::X64 {

template<typename Info, typename Marker>
class DroidFastmemTable {
public:
    struct Pair {
        std::uint64_t first;
        Info second;
    };
    struct Iter {
        std::optional<Pair> p;
        const Pair* operator->() const { return &*p; }
        bool operator==(const Iter& o) const { return p.has_value() == o.p.has_value(); }
        bool operator!=(const Iter& o) const { return p.has_value() != o.p.has_value(); }
    };

    void emplace(std::uint64_t key, const Info& info) {
        if (!have_base) {
            base = key;
            have_base = true;
        }
        if (!dummy) dummy = info.marker;
        const std::int64_t k = (std::int64_t)(key - base), r = (std::int64_t)(info.resume_rip - base),
                           c = (std::int64_t)(info.callback - base);
        if (fits(k) && fits(r) && fits(c)) {
            const Entry e{ (std::int32_t)k, (std::int32_t)r, (std::int32_t)c };
            if (!v.empty() && v.back().loc > e.loc) sorted = false;
            v.push_back(e);
            if (info.recompile) markers.emplace(key, info.marker);
        } else {
            far.emplace(key, info);
        }
    }
    Iter find(std::uint64_t key) {
        const auto f = far.find(key);
        if (f != far.end()) return Iter{ Pair{ key, f->second } };
        if (!have_base) return end();
        const std::int64_t k = (std::int64_t)(key - base);
        if (!fits(k)) return end();
        if (!sorted) {
            std::sort(v.begin(), v.end(), [](const Entry& a, const Entry& b) { return a.loc < b.loc; });
            sorted = true;
        }
        const auto it = std::lower_bound(v.begin(), v.end(), (std::int32_t)k,
                                         [](const Entry& a, std::int32_t x) { return a.loc < x; });
        if (it == v.end() || it->loc != (std::int32_t)k) return end();
        const auto m = markers.find(key);
        const bool recompile = m != markers.end();
        return Iter{ Pair{ key, Info{ base + (std::uint64_t)(std::int64_t)it->resume, base + (std::uint64_t)(std::int64_t)it->cb,
                                      recompile ? m->second : *dummy, recompile } } };
    }
    Iter end() const { return Iter{}; }
    void clear() {
        v.clear();
        markers.clear();
        far.clear();
        sorted = true;
        have_base = false;
    }

private:
    struct Entry {
        std::int32_t loc, resume, cb;
    };
    static bool fits(std::int64_t x) { return x >= INT32_MIN && x <= INT32_MAX; }
    std::vector<Entry> v;
    bool sorted = true, have_base = false;
    std::uint64_t base = 0;
    std::optional<Marker> dummy;
    tsl::robin_map<std::uint64_t, Marker> markers;
    tsl::robin_map<std::uint64_t, Info> far;
};

}  // namespace Dynarmic::Backend::X64
'''

_fmt_path = os.path.join(x64, 'droid_fastmem_table.h')
if not os.path.exists(_fmt_path) or open(_fmt_path, encoding='utf-8').read() != FASTMEM_TABLE_H:
    open(_fmt_path, 'w', encoding='utf-8', newline='\n').write(FASTMEM_TABLE_H)


def fastmem_table(s):
    if 'DroidFastmemTable' in s:
        return s
    s = rep(s, '#include "dynarmic/backend/x64/emit_x64.h"\n',
            '#include "dynarmic/backend/x64/emit_x64.h"\n#include "dynarmic/backend/x64/droid_fastmem_table.h"  // Hydroid\n')
    return rep(s, '    tsl::robin_map<u64, FastmemPatchInfo> fastmem_patch_info;\n',
               '    DroidFastmemTable<FastmemPatchInfo, DoNotFastmemMarker> fastmem_patch_info;  // Hydroid: 12 bytes an entry\n')


sedit(x64 + 'a64_emit_x64.h', fastmem_table)
sedit(x64 + 'a32_emit_x64.h', fastmem_table)
