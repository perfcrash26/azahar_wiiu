// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <map>
#include <string>
#include <vector>
#include <coreinit/cache.h>
#include <coreinit/memorymap.h>
#include <fmt/format.h>
#include "citra_wiiu/fastmem_tools.h"
#include "common/logging/log.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/core.h"
#include "core/memory.h"

namespace FastmemTools {

// C4 spike (battery key fmprobe=<frame>): can fastmem work here? Logs FMPROBE lines: the app's
// map range, the largest virtual window we can reserve, whether FCRAM's host buffer is physically
// contiguous and 128 KB-aligned (OSMapMemory's granularity), whether an alias reads back, and how
// the game's page table splits into 128 KB blocks that a window could alias (FCRAM-backed and
// linear) vs not. Everything is freed again; nothing else changes.
void FastmemProbe(Core::System& system) {
    u32 map_va = 0, map_size = 0;
    OSGetMapVirtAddrRange(&map_va, &map_size);
    u32 win = 0, win_size = 0;
    for (u32 mb : {1024u, 768u, 640u, 512u, 384u, 256u, 128u}) {
        win = OSAllocVirtAddr(0, mb << 20, 0);
        if (win) {
            win_size = mb << 20;
            break;
        }
    }
    LOG_INFO(Frontend, "FMPROBE map range {:08x}+{:08x}; largest window {} MB at {:08x}", map_va,
             map_size, win_size >> 20, win);
    auto& mem = system.Memory();
    const u32 fc = static_cast<u32>(reinterpret_cast<std::uintptr_t>(mem.GetFCRAMPointer(0)));
    const u32 fc_size = Memory::FCRAM_N3DS_SIZE;
    const u32 pfc = OSEffectiveToPhysical(fc);
    u32 breaks = 0;
    for (u32 off = 0; off < fc_size; off += 0x20000)
        if (OSEffectiveToPhysical(fc + off) != pfc + off)
            breaks++;
    LOG_INFO(
        Frontend,
        "FMPROBE FCRAM host {:08x} phys {:08x} size {} MB: {} of {} 128 KB steps not contiguous; "
        "phys offset in 128 KB {:05x}",
        fc, pfc, fc_size >> 20, breaks, fc_size / 0x20000, pfc & 0x1FFFF);
    // a 128 KB-aligned test buffer: does an aligned allocation come out physically aligned?
    void* t = std::aligned_alloc(0x20000, 0x400000);
    if (t) {
        const u32 tv = static_cast<u32>(reinterpret_cast<std::uintptr_t>(t)),
                  tp = OSEffectiveToPhysical(tv);
        u32 tb = 0;
        for (u32 off = 0; off < 0x400000; off += 0x20000)
            if (OSEffectiveToPhysical(tv + off) != tp + off)
                tb++;
        bool alias = false;
        if (win && !(tp & 0x1FFFF) && OSMapMemory(win, tp, 0x400000, OS_MAP_MEMORY_READ_WRITE)) {
            alias = true;
            for (u32 off = 0; off < 0x400000 && alias; off += 0x10000) {
                volatile u32* h = reinterpret_cast<volatile u32*>(tv + off);
                volatile u32* w = reinterpret_cast<volatile u32*>(win + off);
                *h = 0x5A17E000u ^ off;
                DCFlushRange(const_cast<u32*>(h), 4);
                alias = *w == (0x5A17E000u ^ off);
            }
            OSUnmapMemory(win, 0x400000);
        }
        LOG_INFO(Frontend,
                 "FMPROBE aligned 4 MB buffer virt {:08x} phys {:08x}: {} breaks, alias {}", tv, tp,
                 tb, alias ? "OK" : "no");
        std::free(t);
    }
    if (win)
        OSFreeVirtAddr(win, win_size);
    // The game's page table in 128 KB blocks (32 pages): all pages FCRAM-backed and consecutive in
    // FCRAM (aliasable when FCRAM is aligned), mapped otherwise (other buffers, scattered pages,
    // rasterizer-cached: slow path), or unmapped
    const auto pt = mem.GetCurrentPageTable();
    if (!pt)
        return;
    const auto& ptr = pt->GetPointerArray();
    const auto& attr = pt->attributes;
    u32 lin = 0, part = 0, empty = 0, raster = 0, other_buf = 0;
    std::string ranges;
    u32 run_start = 0, run_len = 0;
    for (u32 blk = 0; blk < 0x8000; blk++) { // 4 GB / 128 KB
        const u32 first = blk * 32;
        u32 mapped = 0, consec = 0, rc = 0, ob = 0;
        const u8* base = ptr[first];
        for (u32 i = 0; i < 32; i++) {
            const u8* p = ptr[first + i];
            if (attr[first + i] == Memory::PageType::RasterizerCachedMemory)
                rc++;
            if (!p)
                continue;
            mapped++;
            const u32 pv = static_cast<u32>(reinterpret_cast<std::uintptr_t>(p));
            if (pv < fc || pv >= fc + fc_size)
                ob++;
            if (base && p == base + 4096 * i)
                consec++;
        }
        const bool aliasable =
            mapped == 32 && consec == 32 && !ob &&
            ((static_cast<u32>(reinterpret_cast<std::uintptr_t>(base)) - fc) & 0x1FFFF) == 0;
        if (aliasable)
            lin++;
        else if (mapped || rc)
            part++;
        else
            empty++;
        raster += rc ? 1 : 0;
        other_buf += ob ? 1 : 0;
        const bool used = mapped || rc;
        if (used && run_len && run_start + run_len == blk) {
            run_len++;
        } else if (used) {
            if (run_len && ranges.size() < 600)
                ranges +=
                    fmt::format(" {:08x}-{:08x}", run_start << 17, (run_start + run_len) << 17);
            run_start = blk;
            run_len = 1;
        }
    }
    if (run_len)
        ranges += fmt::format(" {:08x}-{:08x}", run_start << 17, (run_start + run_len) << 17);
    LOG_INFO(Frontend,
             "FMPROBE page table, 128 KB blocks: aliasable {} ({} MB), mapped not aliasable {} "
             "(with rasterizer-cached pages {}, other buffers {}), unmapped {}",
             lin, lin / 8, part, raster, other_buf, empty);
    LOG_INFO(Frontend, "FMPROBE guest ranges in use:{}", ranges);
}

// C4 step 1 (battery key fmcount=1, Cemu): each frame, the JIT's data accesses (counted per 128 KB
// block by the JIT) split by what the block is right now: aliasable by a fastmem window (32 plain
// consecutive FCRAM pages, 128 KB-aligned relative to FCRAM's start: an aligned allocation is
// assumed), with rasterizer-cached pages, other host buffers (VRAM, DSP), partly mapped or
// scattered, unmapped. Plus aliasable <-> not flips between frames. FMCOUNT lines every 60 frames.

void FastmemCountFrame(Core::System& system) {
    static std::vector<u8> prev_alias(ArmJitPPC::FmBlocks, 0);
    static u64 sum[6]{};
    static u64 flips = 0, frames = 0;
    static std::map<u32, std::pair<u64, int>> hot; // non-aliasable block -> (words, class)
    static std::map<u32, std::string> why; // non-aliasable block -> mapped/consecutive/offset
    auto& mem = system.Memory();
    const auto pt = mem.GetCurrentPageTable();
    if (!pt)
        return;
    const auto& ptr = pt->GetPointerArray();
    const auto& attr = pt->attributes;
    const u32 fc = static_cast<u32>(reinterpret_cast<std::uintptr_t>(mem.GetFCRAMPointer(0)));
    const u32 fc_size = Memory::FCRAM_N3DS_SIZE;
    for (u32 blk = 0; blk < ArmJitPPC::FmBlocks; blk++) {
        const u32 first = blk * 32;
        u32 mapped = 0, consec = 0, rc = 0, ob = 0;
        const u8* base = ptr[first];
        for (u32 i = 0; i < 32; i++) {
            const u8* p = ptr[first + i];
            if (attr[first + i] == Memory::PageType::RasterizerCachedMemory)
                rc++;
            if (!p)
                continue;
            mapped++;
            const u32 pv = static_cast<u32>(reinterpret_cast<std::uintptr_t>(p));
            if (pv < fc || pv >= fc + fc_size)
                ob++;
            if (base && p == base + 4096 * i)
                consec++;
        }
        const bool alias =
            mapped == 32 && consec == 32 && !ob &&
            ((static_cast<u32>(reinterpret_cast<std::uintptr_t>(base)) - fc) & 0x1FFFF) == 0;
        // Holed: some pages unmapped, the mapped ones where an aligned block would put them (the
        // window would map the whole block; the holes alias FCRAM the process owns, fmlayout)
        bool holed = false;
        if (!alias && mapped && !rc && !ob) {
            u32 implied = 0;
            holed = true;
            for (u32 i = 0; i < 32 && holed; i++) {
                const u8* p = ptr[first + i];
                if (!p)
                    continue;
                const u32 at = static_cast<u32>(reinterpret_cast<std::uintptr_t>(p)) - 4096 * i;
                if (!implied)
                    implied = at;
                holed = at == implied;
            }
            holed = holed && ((implied - fc) & 0x1FFFF) == 0;
        }
        const int cls = alias ? 0 : holed ? 5 : rc ? 1 : ob ? 2 : (mapped ? 3 : 4);
        if (frames && prev_alias[blk] != alias)
            flips++;
        prev_alias[blk] = alias;
        const u32 n = ArmJitPPC::g_fm_counts[blk];
        if (!n)
            continue;
        ArmJitPPC::g_fm_counts[blk] = 0;
        sum[cls] += n;
        if (cls) {
            auto& h = hot[blk];
            h.first += n;
            h.second = cls;
            // first mapped page: its FCRAM offset minus its index (alignment the block would need)
            u32 first_mapped = 32, off = 0;
            for (u32 i = 0; i < 32; i++)
                if (ptr[first + i]) {
                    first_mapped = i;
                    off = static_cast<u32>(reinterpret_cast<std::uintptr_t>(ptr[first + i])) - fc -
                          4096 * i;
                    break;
                }
            why[blk] = fmt::format("m{}c{}f{}o{:05x}", mapped, consec, first_mapped, off & 0x1FFFF);
        }
    }
    if (++frames % 60)
        return;
    const u64 total = sum[0] + sum[1] + sum[2] + sum[3] + sum[4] + sum[5];
    std::vector<std::pair<u64, u32>> top;
    for (const auto& [blk, h] : hot)
        top.emplace_back(h.first, blk);
    std::sort(top.rbegin(), top.rend());
    static const char* names[6] = {"alias", "rcache", "otherbuf", "partial", "unmapped", "holed"};
    std::string line;
    for (std::size_t i = 0; i < top.size() && i < 8; i++)
        line += fmt::format(" {:08x}:{}:{}:{:.2f}%", top[i].second << 17,
                            names[hot[top[i].second].second], why[top[i].second],
                            100.0 * top[i].first / std::max<u64>(total, 1));
    LOG_INFO(Frontend,
             "FMCOUNT 60 frames: words {} aliasable {:.2f}% holed {:.2f}% rcache {:.2f}% otherbuf "
             "{:.2f}% "
             "partial {:.2f}% unmapped {:.2f}%; block flips {:.1f}/frame; top not aliasable:{}",
             total, 100.0 * sum[0] / std::max<u64>(total, 1),
             100.0 * sum[5] / std::max<u64>(total, 1), 100.0 * sum[1] / std::max<u64>(total, 1),
             100.0 * sum[2] / std::max<u64>(total, 1), 100.0 * sum[3] / std::max<u64>(total, 1),
             100.0 * sum[4] / std::max<u64>(total, 1), flips / 60.0, line);
    for (auto& v : sum)
        v = 0;
    flips = 0;
    hot.clear();
    why.clear();
}

} // namespace FastmemTools
