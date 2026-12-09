// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstdlib>
#include <mutex>
#include <string>
#include <utility>
#include "common/logging/log.h"
#include "core/memory.h"
#include "core/wiiu_fastmem.h"

#include "common/wiiu_perf.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"

#ifdef __WIIU__
#include <coreinit/cache.h>
#include <coreinit/core.h>
#include <coreinit/exception.h>
#include <coreinit/memorymap.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>

// Self-test probe: a load at a known site with a known stub (returns 0x1234)
asm(".text\n"
    ".global fm_probe\n"
    "fm_probe:\n"
    ".global fm_probe_site\n"
    "fm_probe_site:\n"
    "    lwz 3, 0(3)\n"
    "    blr\n"
    ".global fm_probe_stub\n"
    "fm_probe_stub:\n"
    "    li 3, 0x1234\n"
    "    blr\n");
extern "C" u32 fm_probe(u32 addr);
extern "C" u32 fm_probe_site[];
extern "C" u32 fm_probe_stub[];
#endif

namespace Fastmem {

u32 g_base = 0;
bool g_debug = false;

namespace {

constexpr u32 WindowSize = 0x40000000; // guest VA 0-0x3FFFFFFF
constexpr u32 Block = 0x20000;         // OSMapMemory granularity
constexpr u32 Blocks = WindowSize / Block;
constexpr u32 PagesPerBlock = Block / Memory::CITRA_PAGE_SIZE;

u32 fcram_virt = 0, fcram_phys = 0, fcram_bytes = 0;
const Memory::PageTable* current = nullptr;
u32 mapped_phys[Blocks]; // physical address mapped at each block, 0 = unmapped
u32 mapped_count = 0, map_calls = 0, unmap_calls = 0;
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
        mapped_count--;
        mapped_phys[blk] = 0;
    }
    if (phys) {
        if (OSMapMemory(va, phys, Block, OS_MAP_MEMORY_READ_WRITE)) {
            map_calls++;
            mapped_count++;
            mapped_phys[blk] = phys;
        }
    }
#endif
}

#ifdef __WIIU__
OSExceptionCallbackFn prev_dsi = nullptr; // chained for faults that are not ours

// fmdebug: an exception we don't handle records type/srr0/dar/lr/dsisr, the faulting instruction
// +-2 words and r5-r8 in the watchdog values, and parks the thread in a sleep loop (instead of the
// OS halting the whole app), so the watchdog can still report it
[[noreturn]] void Park() {
    for (;;)
        OSSleepTicks(OSMillisecondsToTicks(1000));
}
void Record(u32 type, OSContext* ctx) {
    using WiiUPerf::g_wd_vals;
    using WiiUPerf::g_wd_vals2;
    g_wd_vals[1] = 0xEE000000u | (type << 16) | (ArmJitPPC::g_fm_unknown & 0xFFFF);
    g_wd_vals[4] = ctx->srr0;
    g_wd_vals[5] = ctx->dar;
    g_wd_vals[6] = ctx->lr;
    g_wd_vals[7] = ctx->dsisr;
    const u32* const at = reinterpret_cast<const u32*>(static_cast<std::uintptr_t>(ctx->srr0));
    if (ctx->srr0 >= 0x01000000 && ctx->srr0 < 0x10000000 && !(ctx->srr0 & 3)) {
        g_wd_vals2[0] = at[-2];
        g_wd_vals2[1] = at[-1];
        g_wd_vals2[2] = at[0];
        g_wd_vals2[3] = at[1];
    }
    g_wd_vals2[4] = ctx->gpr[5];
    g_wd_vals2[5] = ctx->gpr[6];
    g_wd_vals2[6] = ctx->gpr[7];
    g_wd_vals2[7] = ctx->gpr[8];
    ctx->srr0 = static_cast<u32>(reinterpret_cast<std::uintptr_t>(&Park));
}
BOOL CatchIsi(OSContext* ctx) {
    Record(3, ctx);
    return TRUE;
}
BOOL CatchAlignment(OSContext* ctx) {
    Record(5, ctx);
    return TRUE;
}
BOOL CatchProgram(OSContext* ctx) {
    Record(6, ctx);
    return TRUE;
}

// A JIT access into an unmapped window block faults: resume at that site's slow stub (the checked
// path redoes the access). Exception context: no locks, no allocation, no logging.
BOOL Dsi(OSContext* ctx) {
    const u32 stub = ArmJitPPC::SiteFind(ctx->srr0);
    if (!stub) {
        ArmJitPPC::g_fm_unknown++;
        if (g_debug) {
            Record(2, ctx);
            return TRUE;
        }
        return prev_dsi ? prev_dsi(ctx) : FALSE;
    }
    ArmJitPPC::g_fm_faults++;
    if (g_debug) {
        WiiUPerf::g_wd_vals[0] = ArmJitPPC::g_fm_faults;
        WiiUPerf::g_wd_vals[2] = ctx->srr0;
        WiiUPerf::g_wd_vals[3] = ctx->dar;
        WiiUPerf::g_wd_vals[7] = ArmJitPPC::g_site_count;
    }
    ctx->srr0 = stub;
    return TRUE;
}
#endif

} // namespace

#ifdef __WIIU__
namespace {
// fmprobe: misaligned byte-reversed accesses on Espresso (R1: can the JIT drop the per-access
// alignment check?). A trap is counted and skipped instead of halting the app.
volatile u32 probe_traps = 0;
BOOL ProbeAlignment(OSContext* ctx) {
    probe_traps = probe_traps + 1;
    ctx->srr0 += 4;
    return TRUE;
}
u32 Lwbrx(const u8* p) {
    u32 v = 0xDEADBEEF;
    asm volatile("lwbrx %0,0,%1" : "+r"(v) : "r"(p) : "memory");
    return v;
}
u32 Lhbrx(const u8* p) {
    u32 v = 0xDEADBEEF;
    asm volatile("lhbrx %0,0,%1" : "+r"(v) : "r"(p) : "memory");
    return v;
}
void Stwbrx(u8* p, u32 v) {
    asm volatile("stwbrx %0,0,%1" : : "r"(v), "r"(p) : "memory");
}
void Sthbrx(u8* p, u32 v) {
    asm volatile("sthbrx %0,0,%1" : : "r"(v), "r"(p) : "memory");
}
} // namespace

void AlignProbe() {
    auto* buf = static_cast<u8*>(std::aligned_alloc(4096, 3 * 4096));
    if (!buf)
        return;
    for (u32 i = 0; i < 3 * 4096; i++)
        buf[i] = static_cast<u8>(i * 7 + 1);
    const auto prev =
        OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_ALIGNMENT, ProbeAlignment);
    // offsets: in a line (1, 2, 3), across a 32-byte line (30), across a 4 KB page (4094)
    static constexpr u32 offs[] = {1, 2, 3, 30, 4094};
    std::string line;
    for (u32 off : offs) {
        const u32 t0 = probe_traps;
        const u8* p = buf + 4096 + off;
        const u32 want32 = p[0] | (p[1] << 8) | (p[2] << 16) | (u32{p[3]} << 24);
        const u32 want16 = p[0] | (p[1] << 8);
        const u32 got32 = Lwbrx(p), got16 = Lhbrx(p);
        u8* q = buf + 4096 + off;
        Stwbrx(q, 0x44332211u);
        const bool st32 = q[0] == 0x11 && q[1] == 0x22 && q[2] == 0x33 && q[3] == 0x44;
        Sthbrx(q, 0x6655u);
        const bool st16 = q[0] == 0x55 && q[1] == 0x66;
        line += fmt::format(" off{}: lwbrx {} lhbrx {} stwbrx {} sthbrx {} traps {};", off,
                            got32 == want32 ? "ok" : "BAD", got16 == want16 ? "ok" : "BAD",
                            st32 ? "ok" : "BAD", st16 ? "ok" : "BAD", probe_traps - t0);
    }
    // Cost: 1M loads aligned / misaligned in a line / across a line (time base ticks per load)
    const auto time = [&](u32 off) {
        const u8* p = buf + 4096 + off;
        u32 sum = 0;
        const u64 t0 = OSGetSystemTime();
        for (u32 i = 0; i < 1000000; i++)
            sum += Lwbrx(p + (i & 0x3C0)); // 16 lines, same alignment
        const u64 dt = OSGetSystemTime() - t0;
        return std::pair<double, u32>(double(dt) / 1e6, sum);
    };
    const auto a = time(0), m = time(1), x = time(30);
    OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_ALIGNMENT, prev);
    LOG_INFO(HW_Memory, "FMPROBE misaligned byte-reversed accesses:{} traps total {}", line, probe_traps);
    LOG_INFO(HW_Memory, "FMPROBE lwbrx cost (ticks per load incl. loop): aligned {:.2f}, misaligned in line {:.2f}, "
             "across a line {:.2f} (sums {:x})", a.first, m.first, x.first, a.second ^ m.second ^ x.second);
    std::free(buf);
}
#else
void AlignProbe() {}
#endif

bool SelfTest(const char* where) {
#ifdef __WIIU__
    if (!g_base)
        return false;
    ArmJitPPC::SiteAdd(fm_probe_site, fm_probe_stub, 0);
    const u32 probe = fm_probe(g_base + 0x3FFE0000);
    if (probe == 0x1234 && !ArmJitPPC::g_fm_fault_ticks) {
        // C1: the cost of one fault (DSI exception, handler, return to the stub), timed
        const u32 f0 = ArmJitPPC::g_fm_faults;
        const u32 t0 = ArmJitPPC::Tick();
        for (int i = 0; i < 200; i++)
            fm_probe(g_base + 0x3FFE0000);
        const u32 dt = ArmJitPPC::Tick() - t0, n = ArmJitPPC::g_fm_faults - f0;
        ArmJitPPC::g_fm_fault_ticks = n ? dt / n : 0;
        LOG_INFO(HW_Memory, "fastmem: one fault costs {} time base ticks ({:.2f} us; {} faults timed)",
                 ArmJitPPC::g_fm_fault_ticks, ArmJitPPC::g_fm_fault_ticks / 62.15625, n);
    }
    LOG_INFO(HW_Memory, "fastmem: self-test ({}, core {}): {:08x} ({}), faults {} unknown {}",
             where, OSGetCoreId(), probe, probe == 0x1234 ? "handler works" : "FAILED",
             ArmJitPPC::g_fm_faults, ArmJitPPC::g_fm_unknown);
    return probe == 0x1234;
#else
    return false;
#endif
}

bool Start(u8* fcram, u32 fcram_size, bool debug) {
#ifdef __WIIU__
    if (!Init(fcram, fcram_size))
        return false;
    g_debug = debug;
    prev_dsi =
        OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_DSI, Dsi);
    if (debug) {
        WiiUPerf::g_wd_on = true;
        OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_ISI,
                                 CatchIsi);
        OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_ALIGNMENT,
                                 CatchAlignment);
        OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_PROGRAM,
                                 CatchProgram);
    }
    if (!SelfTest("init")) {
        OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_DSI,
                                 prev_dsi);
        OSFreeVirtAddr(g_base, WindowSize);
        g_base = 0;
        LOG_ERROR(HW_Memory, "fastmem: off (self-test failed)");
        return false;
    }
    return true;
#else
    return false;
#endif
}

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
    current = table;
    for (u32 blk = 0; blk < Blocks; blk++)
        Apply(blk, table ? Desired(*table, blk) : 0);
    static u32 rebuilds = 0;
    if (++rebuilds <= 8 || force)
        LOG_INFO(HW_Memory, "fastmem: rebuilt ({}), {} blocks mapped ({} MB)", rebuilds,
                 mapped_count, mapped_count * Block >> 20);
}

void Touch(const Memory::PageTable* table, u32 vpage) {
    if (!g_base || table != current || vpage >= Blocks * PagesPerBlock)
        return;
    std::scoped_lock lock{mutex};
    const u32 blk = vpage / PagesPerBlock;
    Apply(blk, Desired(*table, blk));
}

void Stats(u32& mapped, u32& maps, u32& unmaps) {
    mapped = mapped_count;
    maps = map_calls;
    unmaps = unmap_calls;
}

} // namespace Fastmem
