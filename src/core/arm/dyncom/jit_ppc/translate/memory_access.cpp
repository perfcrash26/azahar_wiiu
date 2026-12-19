// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// One guest memory access: fastmem window or page-table path, and the slow-path call

#include "core/arm/dyncom/jit_ppc/fastmem/fastmem.h"
#include "core/arm/dyncom/jit_ppc/fastmem/sites.h"
#include "core/arm/dyncom/jit_ppc/translate/slow_paths.h"
#include "core/arm/dyncom/jit_ppc/translate/compiler.h"

namespace ArmJitPPC {

void Compiler::FastRunCheck(u32 words, std::vector<u32*>& slow) {
    if (g_sched_lookup) {
        // jitsched: the page-table load first, the other checks while it is in flight, the
        // pointer tested in cr1 (cr0 holds the alignment / page-span tests)
        e.RLWINM(R6, MADDR, 22, 10, 29);
        e.LWZX(R6, PAGES, R6);
        e.ANDI_(R0, MADDR, 3);
        e.ADDI(R7, MADDR, static_cast<s32>(4 * (words - 1)));
        slow.push_back(e.BC(EQ, false));
        e.XOR(R0, R7, MADDR);
        e.CMPWI(1, R6, 0);
        e.CMPLWI(0, R0, 0x1000);
        slow.push_back(e.BC(EQ, true, 1));
        slow.push_back(e.BC(LT, false));
        e.RLWINM(R7, MADDR, 0, 20, 31);
        e.ADD(R6, R6, R7);
        return;
    }
    e.ANDI_(R0, MADDR, 3);
    slow.push_back(e.BC(EQ, false));
    e.ADDI(R7, MADDR, static_cast<s32>(4 * (words - 1)));
    e.XOR(R0, R7, MADDR);
    e.CMPLWI(0, R0, 0x1000);
    slow.push_back(e.BC(LT, false));
    e.RLWINM(R6, MADDR, 22, 10, 29);
    e.LWZX(R6, PAGES, R6);
    e.CMPWI(0, R6, 0);
    slow.push_back(e.BC(EQ, true));
    e.RLWINM(R7, MADDR, 0, 20, 31);
    e.ADD(R6, R6, R7);
}

void Compiler::LookupChecks(u32 width, u32*& slow1, u32*& slow2) {
    slow2 = nullptr;
    e.RLWINM(R6, R5, 22, 10, 29);
    e.LWZX(R6, PAGES, R6);
    if (g_sched_lookup) {
        // jitsched: alignment + offset while the page-table load is in flight, pointer in cr1
        if (width > 1)
            e.ANDI_(R0, R5, width - 1);
        e.RLWINM(R7, R5, 0, 20, 31);
        e.CMPWI(1, R6, 0);
        if (width > 1)
            slow2 = e.BC(EQ, false);
        slow1 = e.BC(EQ, true, 1);
        return;
    }
    e.CMPWI(0, R6, 0);
    slow1 = e.BC(EQ, true);
    if (width > 1) {
        e.ANDI_(R0, R5, width - 1);
        slow2 = e.BC(EQ, false);
    }
    e.RLWINM(R7, R5, 0, 20, 31);
}

bool Compiler::FastmemOn(u32 pc) const {
    return Fastmem::g_base != 0 && !NoFastHas(pc) && (recording || SiteRoom(e.Ptr()));
}

u32 Compiler::FastmemCheck(u32 width, u32*& slow1, u32*& slow2) {
    slow2 = nullptr;
    if (g_fm_mask) {
        e.RLWINM(R0, R5, 0, 2, 31);
        slow1 = nullptr;
    } else {
        e.RLWINM(R0, R5, 2, width == 4 ? 28 : width == 2 ? 29 : 30, 31, true);
        slow1 = e.BC(EQ, false);
    }
    if (!fm_reg)
        e.LoadImm(R6, Fastmem::g_base);
    return g_fm_mask ? R0 : R5;
}

void Compiler::CheckedAccess(u32 width, bool write, u32 reg, u32*& to_slow1, u32*& to_slow2) {
    e.RLWINM(R6, R5, 22, 10, 29);
    e.LWZX(R6, PAGES, R6);
    e.CMPWI(0, R6, 0);
    to_slow1 = e.BC(EQ, true);
    to_slow2 = nullptr;
    if (width > 1) {
        e.ANDI_(R0, R5, width - 1);
        to_slow2 = e.BC(EQ, false);
    }
    e.RLWINM(R7, R5, 0, 20, 31);
    if (write) {
        if (width == 4)
            e.STWBRX(reg, R6, R7);
        else if (width == 2)
            e.STHBRX(reg, R6, R7);
        else
            e.STBX(reg, R6, R7);
    } else {
        if (width == 4)
            e.LWBRX(reg, R6, R7);
        else if (width == 2)
            e.LHBRX(reg, R6, R7);
        else
            e.LBZX(reg, R6, R7);
    }
}

u32* Compiler::SiteEntry(u32* site, u32 pc, u32 width, bool write, u32 reg) {
    if (!site)
        return nullptr;
    SiteAdd(site, e.Ptr(), pc);
    if (!g_fm_check)
        return nullptr;
    u32 *to_slow1, *to_slow2;
    CheckedAccess(width, write, reg, to_slow1, to_slow2);
    u32* past = e.B();
    e.Bind(to_slow1);
    if (to_slow2)
        e.Bind(to_slow2);
    return past;
}

void Compiler::EmitRead(u32 width, u32 pc, u32 dst) {
    u32 *slow1, *slow2;
    const bool fm = FastmemOn(pc);
    u32 rb = R7;
    if (fm) {
        rb = FastmemCheck(width, slow1, slow2);
    } else {
        LookupChecks(width, slow1, slow2);
    }
    u32* const site = fm && !recording ? e.Ptr() : nullptr;
    const u32 ra = fm && fm_reg ? FMBASE : R6;
    if (width == 4)
        e.LWBRX(dst, ra, rb);
    else if (width == 2)
        e.LHBRX(dst, ra, rb);
    else
        e.LBZX(dst, ra, rb);
    if (Deferrable()) {
        cold.push_back(Cold{{slow1, slow2}, e.Ptr(), pc, width, false, dst, site});
        return;
    }
    u32* done = e.B();
    if (slow1)
        e.Bind(slow1);
    if (slow2)
        e.Bind(slow2);
    u32* const checked_done = SiteEntry(site, pc, width, false, dst);
    SetPC(pc);
    e.MR(R3, CPU);
    e.MR(R4, R5);
    e.CallAbs(width == 4   ? reinterpret_cast<const void*>(&Read32)
              : width == 2 ? reinterpret_cast<const void*>(&Read16)
                           : reinterpret_cast<const void*>(&Read8));
    e.MR(dst, R3);
    e.Bind(done);
    if (checked_done)
        e.Bind(checked_done);
}

void Compiler::EmitWrite(u32 width, u32 pc, u32 src) {
    u32 *slow1, *slow2;
    const bool fm = FastmemOn(pc);
    u32 rb = R7;
    if (fm) {
        rb = FastmemCheck(width, slow1, slow2);
    } else {
        LookupChecks(width, slow1, slow2);
    }
    u32* const site = fm && !recording ? e.Ptr() : nullptr;
    const u32 ra = fm && fm_reg ? FMBASE : R6;
    if (width == 4)
        e.STWBRX(src, ra, rb);
    else if (width == 2)
        e.STHBRX(src, ra, rb);
    else
        e.STBX(src, ra, rb);
    if (Deferrable()) {
        cold.push_back(Cold{{slow1, slow2}, e.Ptr(), pc, width, true, src, site});
        return;
    }
    u32* done = e.B();
    if (slow1)
        e.Bind(slow1);
    if (slow2)
        e.Bind(slow2);
    u32* const checked_done = SiteEntry(site, pc, width, true, src);
    SetPC(pc);
    e.MR(R3, CPU);
    e.MR(R4, R5);
    e.MR(R5, src);
    e.CallAbs(width == 4   ? reinterpret_cast<const void*>(&Write32)
              : width == 2 ? reinterpret_cast<const void*>(&Write16)
                           : reinterpret_cast<const void*>(&Write8));
    e.Bind(done);
    if (checked_done)
        e.Bind(checked_done);
}

} // namespace ArmJitPPC
