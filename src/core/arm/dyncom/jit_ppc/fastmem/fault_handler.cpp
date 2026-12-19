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

#include "core/arm/dyncom/jit_ppc/fastmem/sites.h"
#include "core/arm/dyncom/jit_ppc/fastmem/window.h"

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

namespace {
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
    WiiUPerf::g_fm_faults = WiiUPerf::g_fm_faults + 1;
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

} // namespace Fastmem
