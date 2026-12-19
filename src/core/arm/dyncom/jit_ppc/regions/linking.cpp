// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Region linking: the shared dispatcher for indirect exits, and direct exits patched into jumps
// to their compiled targets

#include <cstdint>
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/diag/hooks.h"
#include "core/arm/dyncom/jit_ppc/emitter/code_memory.h"
#include "core/arm/dyncom/jit_ppc/options.h"
#include "core/arm/dyncom/jit_ppc/translate/abi.h"

namespace ArmJitPPC {

// Shared tail of indirect exits (PC already stored): if PC is an ARM-mode region and the
// budget covers it, jump into its body; else return what ran, as every region's epilogue does
void Jit::EmitDispatcher() {
    dispatcher = nullptr;
    Trace("[azahar jit] slice %p..%p dispatcher %s", static_cast<void*>(code_start),
          static_cast<void*>(code_end), (g_diag & DiagNoDispatch) ? "off" : "on");
    if (!code_start || (g_diag & DiagNoDispatch))
        return;
#if defined(CITRA_JIT_PPC32)
    static_assert(sizeof(Slot) == 32);
    static const Offsets o = MakeOffsets(cpu);
    CodeMemory::BeginWrite();
    Emitter e(code_next);
    u32* const start = e.Ptr();
    e.LWZ(R5, CPU, o.t);
    e.CMPWI(0, R5, 0);
    u32* to_exit1 = e.BC(EQ, false);
    e.LWZ(R4, CPU, o.reg[15]);
    e.RLWINM(R6, R4, 3, 27 - SlotBits, 26); // ((pc >> 2) & (SlotCount - 1)) * 32
    e.LoadImm(R7, static_cast<u32>(reinterpret_cast<std::uintptr_t>(slots.data())));
    e.ADD(R6, R6, R7);
    e.LWZ(R8, R6, static_cast<s32>(offsetof(Slot, pc)));
    e.CMPLW(0, R8, R4);
    u32* to_exit2 = e.BC(EQ, false);
    e.LBZ(R8, R6, static_cast<s32>(offsetof(Slot, state)));
    e.CMPWI(0, R8, 1);
    u32* to_exit3 = e.BC(EQ, false);
    e.LBZ(R9, R6, static_cast<s32>(offsetof(Slot, n)));
    e.CMPLW(0, BUDGET, R9);
    u32* to_exit4 = e.BC(LT, true);
    e.LWZ(R10, R6, static_cast<s32>(offsetof(Slot, body)));
    e.MTCTR(R10);
    e.BCTR();
    for (u32* b : {to_exit1, to_exit2, to_exit3, to_exit4})
        e.Bind(b);
    // C5: back to C++, as Compiler::Epilogue
    u32 slot = 0;
    for (u32 g = 0; g < 20; g++) {
        if (!((g_fixed >> g) & 1))
            continue;
        const s32 off = g < 16 ? o.reg[g] : g == 16 ? o.n : g == 17 ? o.z : g == 18 ? o.c : o.v;
        e.STW(R14 + slot++, CPU, off);
    }
    e.SUBF(R3, BUDGET, BUDGET0);
    e.LWZ(R0, R1, FrameSize + 4);
    for (u32 r = R14; r <= R31; r++)
        e.LWZ(r, R1, 8 + 4 * static_cast<s32>(r - R14));
    e.MTLR(R0);
    e.ADDI(R1, R1, FrameSize);
    e.BLR();
    CodeMemory::EndWrite(start, e.Size());
    dispatcher = start;
    dispatcher_end = e.Ptr();
    code_next = e.Ptr();
#endif
}

void Jit::Link(u32* stub, const Slot& target) {
    // The unlinked stub starts with "b <PC store + return>" (stub + 3); short budget goes there
    if ((stub[0] >> 26) != 18)
        return; // already linked
    const s32 disp = static_cast<s32>(stub[0] << 6) >> 6 & ~3;
    u32* const exit = stub + disp / 4;
    if (exit - (stub + 1) >= 8192 || exit - (stub + 1) < -8192)
        return; // out of bc range: stays unlinked (correct, slower)
    CodeMemory::BeginWrite();
    Emitter p(stub);
    p.CMPLWI(0, BUDGET, target.n);
    Emitter::Bind(p.BC(LT, true), exit);
    Emitter::Bind(p.B(), target.body);
    CodeMemory::EndWrite(stub, 12);
    g_stats.links++;
}

/// Links this region's exits to compiled targets, and waiting exits to this region
void Jit::LinkExits(Slot& slot, std::vector<std::pair<u32*, u32>>& links) {
    if (g_diag & DiagNoLink) {
        links.clear();
        pending.clear();
    }
    for (const auto& [stub, target] : links) {
        const Slot& t = slots[(target >> 2) & (SlotCount - 1)];
        if (t.pc == target && t.state == 1)
            Link(stub, t);
        else
            pending.emplace(target, stub);
    }
    const auto [first, last] = pending.equal_range(slot.pc);
    for (auto it = first; it != last; ++it)
        Link(it->second, slot);
    pending.erase(first, last);
}

} // namespace ArmJitPPC
