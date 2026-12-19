// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstdlib>
#include <mutex>
#include <string>
#include <utility>
#include "common/logging/log.h"
#include "core/memory.h"
#include "core/arm/dyncom/jit_ppc/fastmem/fastmem.h"

#include "common/wiiu_perf.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"

#include "core/arm/dyncom/jit_ppc/fastmem/window.h"

#ifdef __WIIU__
#include <coreinit/cache.h>
#include <coreinit/core.h>
#include <coreinit/exception.h>
#include <coreinit/memorymap.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#endif

namespace Fastmem {

u32 g_base = 0;
bool g_debug = false;
bool g_sticky = false;

namespace {

constexpr u32 Blocks = WindowSize / Block;
constexpr u32 PagesPerBlock = Block / Memory::CITRA_PAGE_SIZE;

u32 fcram_virt = 0, fcram_phys = 0, fcram_bytes = 0;
const Memory::PageTable* current = nullptr;
u32 mapped_phys[Blocks]; // physical address mapped at each block, 0 = unmapped
u32 mapped_count = 0, map_calls = 0, unmap_calls = 0;
bool sticky_blk[Blocks]; // fmsticky: unmapped at runtime, never remapped
u32 sticky_count = 0;
std::mutex mutex;

/// Physical address the window should map at `blk` for `table`, 0 if the block must stay unmapped
u32 Desired(const Memory::PageTable& table, u32 blk) {
    const u32 first = blk * PagesPerBlock;
    const auto& ptr = const_cast<Memory::PageTable&>(table).GetPointerArray();
    s64 implied = -1;
    for (u32 i = 0; i < PagesPerBlock; i++) {
        switch (table.attributes[first + i]) {
        case Memory::PageType::Unmapped:
        case Memory::PageType::Memory:
            break;
        default: // rasterizer-cached (also vtxguard), watchpoints
            return 0;
        }
        const u8* p = ptr[first + i];
        if (!p)
            continue; // a hole (or a trapped page: DSP RAM, never FCRAM)
        const u32 pv = static_cast<u32>(reinterpret_cast<std::uintptr_t>(p));
        if (pv < fcram_virt || pv >= fcram_virt + fcram_bytes)
            return 0; // VRAM, DSP RAM, other buffers
        const s64 at =
            static_cast<s64>(pv - fcram_virt) - static_cast<s64>(i) * Memory::CITRA_PAGE_SIZE;
        if (implied < 0)
            implied = at;
        else if (at != implied)
            return 0;
    }
    if (implied < 0 || (implied & (Block - 1)) != 0 || implied + Block > fcram_bytes)
        return 0;
    return fcram_phys + static_cast<u32>(implied);
}

void Apply(u32 blk, u32 phys) {
#ifdef __WIIU__
    if (mapped_phys[blk] == phys)
        return;
    const u32 va = g_base + blk * Block;
    if (mapped_phys[blk]) {
        OSUnmapMemory(va, Block);
        unmap_calls++;
        WiiUPerf::g_fm_unmaps = WiiUPerf::g_fm_unmaps + 1;
        mapped_count--;
        mapped_phys[blk] = 0;
    }
    if (phys) {
        if (OSMapMemory(va, phys, Block, OS_MAP_MEMORY_READ_WRITE)) {
            map_calls++;
            WiiUPerf::g_fm_maps = WiiUPerf::g_fm_maps + 1;
            mapped_count++;
            mapped_phys[blk] = phys;
        }
    }
#endif
}

} // namespace

bool Init(u8* fcram, u32 fcram_size) {
#ifdef __WIIU__
    fcram_virt = static_cast<u32>(reinterpret_cast<std::uintptr_t>(fcram));
    fcram_bytes = fcram_size;
    if (fcram_virt & (Block - 1)) {
        LOG_ERROR(HW_Memory, "fastmem: FCRAM at {:08x} is not 128 KB-aligned, off", fcram_virt);
        return false;
    }
    fcram_phys = OSEffectiveToPhysical(fcram_virt);
    if (!fcram_phys || (fcram_phys & (Block - 1))) {
        LOG_ERROR(HW_Memory, "fastmem: FCRAM physical {:08x} not 128 KB-aligned, off", fcram_phys);
        return false;
    }
    for (u32 off = 0; off < fcram_size; off += Block) {
        if (OSEffectiveToPhysical(fcram_virt + off) != fcram_phys + off) {
            LOG_ERROR(HW_Memory, "fastmem: FCRAM not physically contiguous at +{:08x}, off", off);
            return false;
        }
    }
    const u32 base = OSAllocVirtAddr(0, WindowSize, 0); // (Cemu traps on an alignment argument)
    if (!base) {
        LOG_ERROR(HW_Memory, "fastmem: no 1 GB virtual window, off");
        return false;
    }
    // Self-check: one block aliased, written through FCRAM, read through the window
    volatile u32* direct = reinterpret_cast<volatile u32*>(fcram);
    const u32 saved = direct[0];
    bool ok = OSMapMemory(base, fcram_phys, Block, OS_MAP_MEMORY_READ_WRITE);
    if (ok) {
        direct[0] = 0x5A17F00Du;
        DCFlushRange(const_cast<u32*>(direct), 4);
        ok = *reinterpret_cast<volatile u32*>(base) == 0x5A17F00Du;
        OSUnmapMemory(base, Block);
    }
    direct[0] = saved;
    if (!ok) {
        OSFreeVirtAddr(base, WindowSize);
        LOG_ERROR(HW_Memory, "fastmem: alias self-check failed (Cemu?), off");
        return false;
    }
    g_base = base;
    LOG_INFO(HW_Memory, "fastmem: window {:08x}+1 GB over FCRAM {:08x} (phys {:08x}, {} MB)", base,
             fcram_virt, fcram_phys, fcram_size >> 20);
    return true;
#else
    return false;
#endif
}

void Rebuild(const Memory::PageTable* table, bool force) {
    if (!g_base)
        return;
    std::scoped_lock lock{mutex};
    // SetCurrentPageTable runs on every guest thread switch, mostly with the same table: the
    // blocks are already in step through Touch
    if (table == current && !force)
        return;
#ifdef __WIIU__ // the counter exists in Wii U builds only (PPC reference build)
    WiiUPerf::g_fm_rebuilds = WiiUPerf::g_fm_rebuilds + 1;
#endif
    current = table;
    for (u32 blk = 0; blk < Blocks; blk++)
        Apply(blk, table && !(g_sticky && sticky_blk[blk]) ? Desired(*table, blk) : 0);
    static u32 rebuilds = 0;
    if (++rebuilds <= 8 || force)
        LOG_INFO(HW_Memory, "fastmem: rebuilt ({}), {} blocks mapped ({} MB), {} sticky", rebuilds,
                 mapped_count, mapped_count * Block >> 20, sticky_count);
}

void Touch(const Memory::PageTable* table, u32 vpage) {
    if (!g_base || table != current || vpage >= Blocks * PagesPerBlock)
        return;
    std::scoped_lock lock{mutex};
    const u32 blk = vpage / PagesPerBlock;
    const u32 want = Desired(*table, blk);
    if (g_sticky) {
        if (sticky_blk[blk])
            return; // stays unmapped (slow path)
        if (!want && mapped_phys[blk]) {
            sticky_blk[blk] = true;
            sticky_count++;
        }
    }
    Apply(blk, want);
}

void Stats(u32& mapped, u32& maps, u32& unmaps) {
    mapped = mapped_count;
    maps = map_calls;
    unmaps = unmap_calls;
}

} // namespace Fastmem
