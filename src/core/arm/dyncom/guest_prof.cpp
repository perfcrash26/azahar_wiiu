// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <vector>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "core/arm/dyncom/guest_prof.h"
#include "core/arm/dyncom/guest_prof_core.h"
#include "core/arm/skyeye_common/armstate.h"
#include "core/memory.h"

namespace GuestProf {

bool g_on = false;

namespace {
Tracker tracker;
struct Range {
    u32 lo, hi;
};
Range lists[64];
u32 list_next = 0, lists_seen = 0;

// Guest code words for the call check, read straight from the page table: only the application's own range
// (code and CROs), mapped pages with a host pointer. No Memory::Read: LR often holds data (the Mobiclip decoder
// uses it as a general register), and a read of an unmapped page logs, a bit-31 address reads GPU MMIO, and a
// marked page (pagemarks, DSP traps) runs its hook; all of that changed emulation in the first FE profile run.
bool Fetch(ARMul_State* cpu, u32 a, u32 size, u32& out) {
    if (a < 0x00100000 || a >= 0x10000000)
        return false;
    const auto pt = cpu->memory.GetCurrentPageTable();
    if (!pt)
        return false;
    const u8* p = pt->pointers[a >> Memory::CITRA_PAGE_BITS];
    if (!p || ((a & Memory::CITRA_PAGE_MASK) + size) > Memory::CITRA_PAGE_SIZE)
        return false;
    if (size == 2) {
        u16 v;
        std::memcpy(&v, p + (a & Memory::CITRA_PAGE_MASK), 2);
        out = v;
    } else {
        std::memcpy(&out, p + (a & Memory::CITRA_PAGE_MASK), 4);
    }
    return true;
}

// The word at lr - 4 (ARM) or the halfwords before lr (Thumb) is a call
bool AfterCall(ARMul_State* cpu, u32 lr) {
    if (lr & 1) { // Thumb: BL / BLX prefix+suffix pair, or BLX register
        const u32 at = (lr & ~1u) - 4;
        u32 hi = 0, lo = 0, last = 0;
        if (Fetch(cpu, at, 2, hi) && Fetch(cpu, at + 2, 2, lo) && (hi & 0xF800) == 0xF000 &&
            ((lo & 0xF800) == 0xF800 || (lo & 0xF800) == 0xE800))
            return true;
        return Fetch(cpu, (lr & ~1u) - 2, 2, last) && (last & 0xFF87) == 0x4780; // BLX Rm
    }
    u32 inst = 0;
    if ((lr & 3) || !Fetch(cpu, lr - 4, 4, inst))
        return false;
    return ((inst >> 28) != 0xF && (inst & 0x0F000000) == 0x0B000000) || // BL
           (inst & 0xFE000000) == 0xFA000000 ||                           // BLX imm
           (inst & 0x0FFFFFF0) == 0x012FFF30;                             // BLX reg
}
} // namespace

void Slice(u32 tid) {
    tracker.Slice(tid);
}

void Block(ARMul_State* cpu, u32 num_instrs) {
    const u32 pc = cpu->Reg[15] | (cpu->TFlag ? 1u : 0u);
    tracker.Block(pc, cpu->Reg[14], num_instrs, [cpu](u32 lr) { return AfterCall(cpu, lr); });
}

void Store(u32 vaddr, u32 size) {
    const u32 n = std::min<u32>(lists_seen, 64);
    bool in_list = false;
    for (u32 i = 0; i < n && !in_list; i++)
        in_list = vaddr + size > lists[i].lo && vaddr < lists[i].hi;
    tracker.Store(in_list);
}

void List(u32 vaddr, u32 size) {
    // the same buffers come back every frame: keep distinct ranges
    for (u32 i = 0; i < std::min<u32>(lists_seen, 64); i++)
        if (lists[i].lo == vaddr) {
            lists[i].hi = std::max(lists[i].hi, vaddr + size);
            return;
        }
    lists[list_next] = {vaddr, vaddr + size};
    list_next = (list_next + 1) % 64;
    lists_seen++;
}

void Reset() {
    tracker.Reset();
}

void Report() {
    const u64 total_instrs = tracker.total_instrs;
    if (!total_instrs) {
        LOG_INFO(Frontend, "GPROF no instructions counted (on={}, threads={})", g_on, tracker.threads.size());
        return;
    }
    const auto& funcs = tracker.funcs;
    std::unordered_map<u32, u64> by_thread;
    for (const auto& [k, c] : funcs)
        by_thread[static_cast<u32>(k >> 32)] += c.excl;
    std::string l;
    for (const auto& [t, n] : by_thread)
        l += fmt::format(" t{}:{:.1f}%", t, 100.0 * n / total_instrs);
    LOG_INFO(Frontend, "GPROF {} guest instructions, {} stores ({} into {} command-list buffers, {:.2f}%); by thread:{}",
             total_instrs, tracker.total_stores, tracker.list_stores, std::min<u32>(lists_seen, 64),
             tracker.total_stores ? 100.0 * tracker.list_stores / tracker.total_stores : 0.0, l);
    std::vector<std::pair<u64, u64>> v;
    const auto top = [&](const char* what, auto key, std::size_t most) {
        v.clear();
        for (const auto& [k, c] : funcs)
            if (key(c))
                v.emplace_back(key(c), k);
        std::sort(v.rbegin(), v.rend());
        std::string line;
        for (std::size_t i = 0; i < v.size() && i < most; i++) {
            const FuncCount& c = funcs.at(v[i].second);
            line += fmt::format(" t{}:{:x}:{:.2f}/{:.2f}/{}/{}", static_cast<u32>(v[i].second >> 32),
                                static_cast<u32>(v[i].second), 100.0 * c.excl / total_instrs,
                                100.0 * c.incl / total_instrs, c.list_stores, c.calls);
            if (i % 8 == 7 || i + 1 == std::min(v.size(), most)) {
                LOG_INFO(Frontend, "GPROF {} (t:func:excl%/incl%/list stores/calls):{}", what, line);
                line.clear();
            }
        }
    };
    top("exclusive", [](const FuncCount& c) { return c.excl; }, 48);
    top("inclusive", [](const FuncCount& c) { return c.incl; }, 48);
    top("list writers", [](const FuncCount& c) { return c.list_stores; }, 24);
    // the hottest blocks (start pc of the block that ran since the previous dispatch): loops show here
    std::vector<std::pair<u64, u64>> b(tracker.blocks.begin(), tracker.blocks.end());
    std::sort(b.begin(), b.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
    std::string line;
    for (std::size_t i = 0; i < b.size() && i < 64; i++) {
        line += fmt::format(" t{}:{:x}:{:.2f}", static_cast<u32>(b[i].first >> 32),
                            static_cast<u32>(b[i].first), 100.0 * b[i].second / total_instrs);
        if (i % 8 == 7 || i + 1 == std::min<std::size_t>(b.size(), 64)) {
            LOG_INFO(Frontend, "GPROF blocks (t:pc:%):{}", line);
            line.clear();
        }
    }
}

} // namespace GuestProf
