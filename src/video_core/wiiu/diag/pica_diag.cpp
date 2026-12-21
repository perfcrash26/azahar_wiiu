// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <chrono>
#include <unordered_map>
#include "common/hash.h"
#include "common/logging/log.h"
#include "video_core/pica/pica_core.h"
#include "video_core/wiiu/diag/pica_diag.h"

namespace Pica {

u64 not_accelerated = 0, not_accelerated_vertices = 0;
u64 cpu_draw_reason[6] = {}, cpu_draw_topology[4] = {};

namespace {

// Gate 2 (listrep=1): per processed command list (with the sub-lists it jumps to), whether its words
// equal the last list processed from the same address, and the GPU-thread time it took (its draws
// included): the core-2 time a replay of repeated lists could skip
bool g_listrep = false;
u64 listrep_hash = 0;
struct ListRepStats {
    u64 lists = 0, rep_lists = 0, ns = 0, rep_ns = 0, words = 0, rep_words = 0;
} listrep;
std::unordered_map<u32, u64> listrep_last; // list address -> combined hash of its last processing

u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

} // namespace

void SetListRep(bool on) {
    g_listrep = on;
}

namespace PicaDiag {

ListScope::ListScope(PAddr addr_, u32 words_)
    : addr(addr_), words(words_), t0_ns(g_listrep ? NowNs() : 0), on(g_listrep) {}

ListScope::~ListScope() {
    if (!on)
        return;
    const u64 ns = NowNs() - t0_ns;
    auto& last = listrep_last[addr];
    const bool rep = last == listrep_hash;
    last = listrep_hash;
    listrep.lists++, listrep.ns += ns, listrep.words += words;
    if (rep)
        listrep.rep_lists++, listrep.rep_ns += ns, listrep.rep_words += words;
    if (listrep.lists % 600 == 0)
        LOG_INFO(HW_GPU,
                 "LISTREP {} lists: {:.1f}% repeated (words {:.1f}%); GPU-thread time in lists {:.0f} ms, "
                 "in repeated lists {:.0f} ms ({:.1f}%)",
                 listrep.lists, 100.0 * listrep.rep_lists / listrep.lists,
                 listrep.words ? 100.0 * listrep.rep_words / listrep.words : 0.0, listrep.ns / 1e6,
                 listrep.rep_ns / 1e6, listrep.ns ? 100.0 * listrep.rep_ns / listrep.ns : 0.0);
}

void ListBegin(PicaCore& pica, Memory::MemorySystem& memory, PAddr addr, const u32* words,
               u32 count, bool jump) {
    if (g_listrep) [[unlikely]] { // (a jump: fold the sub-list in)
        const u64 h = Common::ComputeHash64(words, count * 4);
        listrep_hash = jump ? Common::HashCombine(listrep_hash, h) : h;
    }
}

} // namespace PicaDiag
} // namespace Pica
