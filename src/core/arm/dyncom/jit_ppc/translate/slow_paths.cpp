// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/translate/slow_paths.h"
#include "core/arm/skyeye_common/armstate.h"
#include "core/memory.h"

namespace ArmJitPPC {

bool g_ledger_detail = false;
// Slow paths: the same accessors dyncom uses
// C1 ledger: time base ticks and calls of the slow paths
// kind: 0 Unmapped, 1 Memory, 2 RasterizerCachedMemory, 3 watchpoint, 4 misaligned, 5 other
// (the page type of the access; a top-pages table finds where they go)
std::unordered_map<u32, u32> g_slow_pages; // page -> calls (C1, reset with the ledger)
namespace {
struct SlowTimer {
    const u32 t0 = Tick();
    u32 kind = 5;
    u32 region = 3, write = 0;
    bool detail = false;
    SlowTimer(ARMul_State* cpu, u32 addr, u32 width, u32 is_write) {
        if (!g_ledger_detail)
            return;
        detail = true;
        write = is_write;
        region = (addr >= 0x1FF00000 && addr < 0x1FF80000) ? 0
                 : (addr >= 0x1F000000 && addr < 0x1F600000) ? 1
                 : (addr >= 0x14000000 && addr < 0x1C000000) ? 2 : 3;
        const auto pt = cpu->memory.GetCurrentPageTable();
        if (width > 1 && (addr & (width - 1)))
            kind = 4;
        else if (pt)
            kind = std::min<u32>(static_cast<u32>(pt->attributes[addr >> Memory::CITRA_PAGE_BITS]), 3);
        if (region == 2 && pt && pt->GetPointerArray()[addr >> Memory::CITRA_PAGE_BITS] != nullptr)
            region = 4;
        if (g_slow_pages.size() < 4096 || g_slow_pages.count(addr >> 12))
            g_slow_pages[addr >> 12]++;
    }
    ~SlowTimer() {
        const u32 dt = Tick() - t0;
        g_stats.slow_calls++;
        g_stats.slow_ticks += dt;
        g_stats.slow_kind_calls[kind]++;
        g_stats.slow_kind_ticks[kind] += dt;
        if (detail) {
            g_stats.slow_region_calls[region][write]++;
            g_stats.slow_region_ticks[region][write] += dt;
        }
    }
};
} // namespace

u32 Read32(ARMul_State* cpu, u32 addr) {
    SlowTimer t(cpu, addr, 4, 0);
    return cpu->ReadMemory32(addr);
}
u32 Read16(ARMul_State* cpu, u32 addr) {
    SlowTimer t(cpu, addr, 2, 0);
    return cpu->ReadMemory16(addr);
}
u32 Read8(ARMul_State* cpu, u32 addr) {
    SlowTimer t(cpu, addr, 1, 0);
    return cpu->ReadMemory8(addr);
}
void Write32(ARMul_State* cpu, u32 addr, u32 value) {
    SlowTimer t(cpu, addr, 4, 1);
    cpu->WriteMemory32(addr, value);
}
void Write16(ARMul_State* cpu, u32 addr, u32 value) {
    SlowTimer t(cpu, addr, 2, 1);
    cpu->WriteMemory16(addr, static_cast<u16>(value));
}
void Write8(ARMul_State* cpu, u32 addr, u32 value) {
    SlowTimer t(cpu, addr, 1, 1);
    cpu->WriteMemory8(addr, static_cast<u8>(value));
}

} // namespace ArmJitPPC
