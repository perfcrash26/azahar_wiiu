// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The register and stack conventions of generated region code, and where the guest CPU state
// lives in ARMul_State (offsets from the CPU register). Shared by the translator, the region
// dispatcher and the code that links regions.

#pragma once

#include <cstddef>
#include "common/common_types.h"
#include "core/arm/dyncom/jit_ppc/emitter/ppc_emitter.h"
#include "core/arm/skyeye_common/armstate.h"

namespace ArmJitPPC {

// Code memory per emulated core: half the area each (two cores on the old 3DS; 16 MB on the
// console, 8 MB in Cemu). A full slice flushes that core only. At a fixed 4 MB, nearly all flushes
// were full slices (85 in a 3-run battery).
constexpr std::size_t SliceCores = 2;
// Words one instruction may need at most (LDM/STM of 16 registers with slow paths)
constexpr std::size_t InstrReserveWords = 900;

// Registers in generated code: r31 = ARMul_State*, r30 = page pointer array, r29 = LDM/STM
// address, r28 = STM's old base, r27 = instruction budget left, r26 = budget at entry;
// r0 and r3-r12 are scratch (clobbered by helper calls)
constexpr u32 CPU = R31;
constexpr u32 PAGES = R30;
constexpr u32 MADDR = R29;
constexpr u32 OLDBASE = R28;
constexpr u32 BUDGET = R27;
constexpr u32 BUDGET0 = R26;
constexpr u32 FMBASE = R25; // jitfmreg: the fastmem base (the guest-register pool is then r14-r24)
constexpr s32 FrameSize = 352; // back chain, LR word, r14-r31 at 8..79, scratch 80..95 (jitvfast),
                               // 96..351 unused (kept: the frame size is part of the code layout)

/// Offsets of the guest state in ARMul_State (from the CPU register)
struct Offsets {
    s32 reg[16];
    s32 n, z, c, v, t;
    s32 extreg; // VFP registers (ExtReg[0])
    s32 fpscr;
    s32 cpsr; // jitmedia: the GE flags (bits 19:16) live here
};

inline Offsets MakeOffsets(const ARMul_State& cpu) {
    const auto at = [&cpu](const void* field) {
        return static_cast<s32>(static_cast<const char*>(field) -
                                reinterpret_cast<const char*>(&cpu));
    };
    Offsets o{};
    for (int i = 0; i < 16; i++)
        o.reg[i] = at(&cpu.Reg[i]);
    o.n = at(&cpu.NFlag);
    o.z = at(&cpu.ZFlag);
    o.c = at(&cpu.CFlag);
    o.v = at(&cpu.VFlag);
    o.t = at(&cpu.TFlag);
    o.extreg = at(&cpu.ExtReg[0]);
    o.fpscr = at(&cpu.VFP[VFP_FPSCR]);
    o.cpsr = at(&cpu.Cpsr);
    return o;
}

/// ARM instruction fields
constexpr u32 Bit(u32 v, int b) {
    return (v >> b) & 1;
}
constexpr u32 Bits(u32 v, int lo, int hi) {
    return (v >> lo) & ((1u << (hi - lo + 1)) - 1);
}

} // namespace ArmJitPPC
