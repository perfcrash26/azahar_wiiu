// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// jitdup=1: guest instructions compiled into more than one region (JITDUP line)

#include <algorithm>
#include <string>
#include <vector>
#include <fmt/format.h>
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/diag/hooks.h"

namespace ArmJitPPC {

bool g_jit_dup = false;

namespace {
std::vector<Jit*> g_jit_list;
} // namespace

void DupAttach(Jit* jit) {
    g_jit_list.push_back(jit);
}
void DupDetach(Jit* jit) {
    std::erase(g_jit_list, jit);
}

std::string Jit::DupReport() {
    // guest ARM code lives below 0x01000000 in these games: one bit per instruction word
    constexpr u32 Words = 0x01000000 / 4;
    static std::vector<u64> seen(Words / 64);
    std::fill(seen.begin(), seen.end(), 0);
    u64 regions = 0, total = 0, unique = 0, outside = 0;
    for (Jit* j : g_jit_list)
        for (const Slot& s : j->slots) {
            if (s.state != 1 || s.pc == 0xffffffff || (s.pc & 1)) // ARM regions only
                continue;
            regions++;
            total += s.n;
            for (u32 i = 0; i < s.n; i++) {
                const u32 w = (s.pc >> 2) + i;
                if (w >= Words) {
                    outside++;
                    continue;
                }
                u64& b = seen[w / 64];
                const u64 m = 1ull << (w % 64);
                if (!(b & m)) {
                    b |= m;
                    unique++;
                }
            }
        }
    return fmt::format("JITDUP regions {} guest instructions compiled {} unique {} (x{:.2f}), avg {:.1f} per region, "
                       "{} above 16 MB",
                       regions, total, unique, unique ? double(total) / double(unique) : 0.0,
                       regions ? double(total) / double(regions) : 0.0, outside);
}

} // namespace ArmJitPPC
