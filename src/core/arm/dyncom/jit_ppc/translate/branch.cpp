// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Branches and region exits

#include "core/arm/dyncom/jit_ppc/translate/compiler.h"

namespace ArmJitPPC {

void Compiler::ExitTo(u32 target) {
    WriteBack();
    if (!caching)
        LoadFixed(); // C5: uncached code changed them in memory; the next region expects them
    u32* stub = e.Ptr();
    e.Emit(0x48000000 | 12); // b exit (3 words on)
    e.Emit(0x60000000);      // nop
    e.Emit(0x60000000);
    SetPC(target);
    to_epilogue.push_back(e.B());
    links.emplace_back(stub, thumb ? target | 1 : target); // a Thumb region stays in Thumb state
}

void Compiler::ExitIndirect() {
    WriteBack();
    if (!caching)
        LoadFixed();
    if (dispatcher) {
        Emitter::Bind(e.B(), dispatcher);
        return;
    }
    to_epilogue.push_back(e.B());
}

Result Compiler::CachedBranch(u32 inst, u32 pc, u32 cond) {
    const u32 flags = CondFlags(cond);
    pinned = flags;
    for (u32 g = 0; g < GuestCount; g++)
        if (flags & (1u << g))
            HostReg(g, true);
    const CacheState before = SaveCache();
    u32* skip = CondSkipCached(cond);
    pinned = 0;
    if (g_superblock) {
        budget_fixups.emplace_back(e.Ptr(), cur_index + 1);
        e.ADDI(BUDGET, BUDGET, 0); // + the instructions after this one, patched later
    }
    if ((inst & 0x0e000000) == 0x0a000000) {
        const s32 offset = static_cast<s32>(inst << 8) >> 6;
        if (Bit(inst, 24)) {
            e.LoadImm(R4, pc + 4);
            Store(R4, 14);
        }
        ExitTo(pc + 8 + static_cast<u32>(offset));
    } else {
        Load(Bits(inst, 0, 3), R4);
        if (Bit(inst, 5)) { // BLX: the target is read before LR is written
            e.LoadImm(R5, pc + 4);
            Store(R5, 14);
        }
        e.ANDI_(R5, R4, 1);
        e.STW(R5, CPU, o.t);
        e.RLWINM(R4, R4, 0, 0, 30);
        e.STW(R4, CPU, o.reg[15]);
        ExitIndirect();
    }
    e.Bind(skip);
    RestoreCache(before);
    if (g_superblock)
        return Result::Next; // not taken: the region goes on
    ExitTo(pc + 4);
    return Result::Ended;
}

Result Compiler::Branch(u32 inst, u32 pc, u32 cond) {
    const s32 offset = static_cast<s32>(inst << 8) >> 6;
    const u32 target = pc + 8 + static_cast<u32>(offset);
    u32* skip = CondSkip(cond);
    if (Bit(inst, 24)) {
        e.LoadImm(R4, pc + 4);
        Store(R4, 14);
    }
    ExitTo(target);
    if (skip) {
        e.Bind(skip);
        ExitTo(pc + 4);
    }
    return Result::Ended;
}

Result Compiler::BranchExchange(u32 inst, u32 pc, u32 cond) {
    u32* skip = CondSkip(cond);
    Load(Bits(inst, 0, 3), R4);
    if (Bit(inst, 5)) { // BLX: the target is read before LR is written
        e.LoadImm(R5, pc + 4);
        Store(R5, 14);
    }
    e.ANDI_(R5, R4, 1);
    e.STW(R5, CPU, o.t);
    e.RLWINM(R4, R4, 0, 0, 30);
    e.STW(R4, CPU, o.reg[15]);
    ExitIndirect();
    if (skip) {
        e.Bind(skip);
        ExitTo(pc + 4);
    }
    return Result::Ended;
}

} // namespace ArmJitPPC
