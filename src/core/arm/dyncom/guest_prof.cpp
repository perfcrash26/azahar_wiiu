// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <unordered_map>
#include <vector>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "core/arm/dyncom/guest_prof.h"
#include "core/arm/skyeye_common/armstate.h"
#include "core/memory.h"

namespace GuestProf {

bool g_on = false;

namespace {
struct Frame {
    u32 func, ret;
};
struct ThreadState {
    std::vector<Frame> stack;
    u32 base_func = 0; // the function at the bottom (thread entry or the first pc seen)
};
struct FuncCount {
    u64 excl = 0, incl = 0, list_stores = 0, stores = 0;
};
std::unordered_map<u32, ThreadState> threads;
std::unordered_map<u64, FuncCount> funcs; // (tid << 32) | func
u32 tid_now = 0;
ThreadState* ts_now = nullptr;
u32 last_num = 0, prev_pc = 0, prev_lr = 0;
u64 total_instrs = 0, total_stores = 0, list_stores = 0;
struct Range {
    u32 lo, hi;
};
Range lists[64];
u32 list_next = 0, lists_seen = 0;

u32 FuncNow() {
    if (!ts_now)
        return 0;
    return ts_now->stack.empty() ? ts_now->base_func : ts_now->stack.back().func;
}

FuncCount& Count(u32 func) {
    return funcs[(u64{tid_now} << 32) | func];
}

// The word at lr - 4 (ARM) or the halfwords before lr (Thumb) is a call
bool AfterCall(ARMul_State* cpu, u32 lr) {
    if (lr & 1) { // Thumb: BL / BLX prefix+suffix pair, or BLX register
        const u32 at = (lr & ~1u) - 4;
        const u32 hi = cpu->memory.Read16(at), lo = cpu->memory.Read16(at + 2);
        if ((hi & 0xF800) == 0xF000 && ((lo & 0xF800) == 0xF800 || (lo & 0xF800) == 0xE800))
            return true;
        const u32 last = cpu->memory.Read16((lr & ~1u) - 2);
        return (last & 0xFF87) == 0x4780; // BLX Rm
    }
    const u32 inst = cpu->memory.Read32(lr - 4);
    return ((inst >> 28) != 0xF && (inst & 0x0F000000) == 0x0B000000) || // BL
           (inst & 0xFE000000) == 0xFA000000 ||                           // BLX imm
           (inst & 0x0FFFFFF0) == 0x012FFF30;                             // BLX reg
}
} // namespace

void Slice(u32 tid) {
    tid_now = tid;
    ts_now = &threads[tid];
    last_num = 0;
    prev_pc = 0;
}

void Block(ARMul_State* cpu, u32 num_instrs) {
    if (!ts_now)
        Slice(0);
    const u32 n = num_instrs >= last_num ? num_instrs - last_num : num_instrs;
    last_num = num_instrs;
    const u32 pc = cpu->Reg[15] | (cpu->TFlag ? 1u : 0u);
    if (!ts_now->base_func)
        ts_now->base_func = pc;
    // the instructions since the last dispatch ran in the function on top of the stack
    if (n) {
        total_instrs += n;
        Count(FuncNow()).excl += n;
        u32 seen[8];
        u32 nseen = 0;
        Count(ts_now->base_func).incl += n;
        for (const Frame& f : ts_now->stack) {
            bool dup = false;
            for (u32 i = 0; i < nseen; i++)
                dup |= seen[i] == f.func;
            if (dup)
                continue;
            if (nseen < 8)
                seen[nseen++] = f.func;
            if (f.func != ts_now->base_func)
                Count(f.func).incl += n;
        }
    }
    // the transition into this block: a return (pc = a return address on the stack) or a call
    // (LR changed to just after a call instruction, and pc is not that return address)
    auto& st = ts_now->stack;
    const u32 lr = cpu->Reg[14];
    bool popped = false;
    for (std::size_t d = st.size(), k = 0; d > 0 && k < 8; d--, k++) {
        if ((st[d - 1].ret & ~1u) == (pc & ~1u)) {
            st.resize(d - 1);
            popped = true;
            break;
        }
    }
    if (!popped && lr != prev_lr && (lr & ~1u) != (pc & ~1u) && AfterCall(cpu, lr)) {
        if (st.size() >= 64)
            st.erase(st.begin());
        st.push_back({pc, lr});
    }
    prev_lr = lr;
    prev_pc = pc;
}

void Store(u32 vaddr, u32 size) {
    total_stores++;
    FuncCount& c = Count(FuncNow());
    c.stores++;
    const u32 n = std::min<u32>(lists_seen, 64);
    for (u32 i = 0; i < n; i++) {
        if (vaddr + size > lists[i].lo && vaddr < lists[i].hi) {
            list_stores++;
            c.list_stores++;
            return;
        }
    }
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
    funcs.clear();
    total_instrs = total_stores = list_stores = 0;
}

void Report() {
    if (!total_instrs) {
        LOG_INFO(Frontend, "GPROF no instructions counted (on={}, threads={})", g_on, threads.size());
        return;
    }
    std::unordered_map<u32, u64> by_thread;
    for (const auto& [k, c] : funcs)
        by_thread[static_cast<u32>(k >> 32)] += c.excl;
    std::string l;
    for (const auto& [t, n] : by_thread)
        l += fmt::format(" t{}:{:.1f}%", t, 100.0 * n / total_instrs);
    LOG_INFO(Frontend, "GPROF {} guest instructions, {} stores ({} into {} command-list buffers, {:.2f}%); by thread:{}",
             total_instrs, total_stores, list_stores, std::min<u32>(lists_seen, 64),
             total_stores ? 100.0 * list_stores / total_stores : 0.0, l);
    std::vector<std::pair<u64, u64>> v;
    const auto top = [&](const char* what, auto key, std::size_t most) {
        v.clear();
        for (const auto& [k, c] : funcs)
            if (key(c))
                v.emplace_back(key(c), k);
        std::sort(v.rbegin(), v.rend());
        std::string line;
        for (std::size_t i = 0; i < v.size() && i < most; i++) {
            const FuncCount& c = funcs[v[i].second];
            line += fmt::format(" t{}:{:x}:{:.2f}/{:.2f}/{}", static_cast<u32>(v[i].second >> 32),
                                static_cast<u32>(v[i].second), 100.0 * c.excl / total_instrs,
                                100.0 * c.incl / total_instrs, c.list_stores);
            if (i % 8 == 7 || i + 1 == std::min(v.size(), most)) {
                LOG_INFO(Frontend, "GPROF {} (t:func:excl%/incl%/list stores):{}", what, line);
                line.clear();
            }
        }
    };
    top("exclusive", [](const FuncCount& c) { return c.excl; }, 48);
    top("inclusive", [](const FuncCount& c) { return c.incl; }, 48);
    top("list writers", [](const FuncCount& c) { return c.list_stores; }, 24);
}

} // namespace GuestProf
