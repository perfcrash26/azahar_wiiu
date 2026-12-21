// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Instructions run by dyncom's own handlers inside a region: VFP / CP15 / exclusive access / multiplies / media ..., through JitRunOne, or JitRunFast for LDREX / STREX and MRC / MCR p15 (jitexcl)

#include "core/arm/dyncom/jit_ppc/dyncom_bridge.h"
#include "core/arm/dyncom/jit_ppc/translate/compiler.h"

namespace ArmJitPPC {

bool Compiler::ViaDyncom(u32 inst) {
    const u32 cond = inst >> 28;
    const u32 rd = Bits(inst, 12, 15), rn = Bits(inst, 16, 19);
    if (cond == 0xf)
        return inst == 0xf57ff01f; // CLREX
    const u32 cp = Bits(inst, 8, 11);
    const bool vfp = cp == 10 || cp == 11;
    if (Bits(inst, 24, 27) == 0xe) { // VFP CDP/VMOV/VMRS/VMSR, MRC p15, MCR p15 barriers
        if (vfp || (cp == 15 && Bit(inst, 4) && Bit(inst, 20)))
            return true;
        return cp == 15 && Bit(inst, 4) && Bits(inst, 16, 19) == 7 && Bits(inst, 0, 3) == 10;
    }
    if (Bits(inst, 25, 27) == 6) // VLDR/VSTR/VLDM/VSTM/VPUSH/VPOP (and VMOV pairs)
        return vfp;
    if ((inst & 0x0f8000f0) == 0x01800090) // LDREX*/STREX* (LDREX's Rm field is 1111)
        return rd != 15 && rn != 15 && (Bit(inst, 20) || Bits(inst, 0, 3) != 15);
    if ((inst & 0x0f0000f0) == 0x00000090) // MUL/MLA/UMULL/SMULL/...
        return rd != 15 && rn != 15;
    if ((inst & 0x0f900090) == 0x01000080) // SMLAxy/SMULxy/...
        return rd != 15 && rn != 15;
    if ((inst & 0x0f9000f0) == 0x01000050) // QADD/QSUB/...
        return rd != 15;
    if ((inst & 0x0fbf0fff) == 0x010f0000) // MRS
        return rd != 15;
    if (Bits(inst, 25, 27) == 0 && Bit(inst, 4) && !Bit(inst, 7)) { // register-shift DP
        const u32 opcode = Bits(inst, 21, 24);
        if (opcode >= 8 && opcode <= 11 && !Bit(inst, 20))
            return false;
        return rd != 15;
    }
    if (Bits(inst, 25, 27) == 0 && Bit(inst, 7) && Bit(inst, 4) && !Bit(inst, 20) &&
        Bits(inst, 5, 6) >= 2) // LDRD/STRD
        return rd < 14 && !(rn == 15 && (!Bit(inst, 24) || Bit(inst, 21)));
    if (Bits(inst, 25, 27) == 3 && Bit(inst, 4)) // media
        return rd != 15 && Bits(inst, 20, 24) != 0x1f; // (not UDF)
    return false;
}

u32 Compiler::OneClassOf(u32 inst) {
    const u32 cp = Bits(inst, 8, 11);
    const bool vfp = cp == 10 || cp == 11;
    if ((inst >> 28) == 0xf)
        return OneClrex;
    if (Bits(inst, 24, 27) == 0xe)
        return !vfp ? OneCp15 : Bit(inst, 4) ? OneVfpMove : OneVfpData;
    if (Bits(inst, 25, 27) == 6)
        return OneVfpLdSt;
    if ((inst & 0x0f8000f0) == 0x01800090)
        return OneExclusive;
    if ((inst & 0x0f0000f0) == 0x00000090)
        return OneMultiply;
    if ((inst & 0x0f900090) == 0x01000080)
        return OneDspMul;
    if ((inst & 0x0f9000f0) == 0x01000050)
        return OneSat;
    if ((inst & 0x0fbf0fff) == 0x010f0000)
        return OneMrs;
    if (Bits(inst, 25, 27) == 0 && Bit(inst, 4) && !Bit(inst, 7))
        return OneRegShift;
    if (Bits(inst, 25, 27) == 0 && Bit(inst, 7) && Bit(inst, 4))
        return OneDual;
    if (Bits(inst, 25, 27) == 3 && Bit(inst, 4))
        return OneMedia;
    return OneOther;
}

bool Compiler::FastOne(u32 inst) {
    if ((inst >> 28) != 0xe)
        return false;
    if (Bits(inst, 24, 27) == 0xe)
        return Bits(inst, 8, 11) == 15 && Bits(inst, 12, 15) != 15;
    return (inst & 0x0f8000f0) == 0x01800090 && Bits(inst, 21, 22) != 1;
}

void Compiler::RunViaDyncom(u32 pc, u32 offset, u32 inst) {
    Flush();
    SetPC(pc);
    e.MR(R3, CPU);
    const bool fast = g_fast_excl && FastOne(inst);
    e.LoadImm(R4, fast ? inst : offset);
    e.LI(R5, static_cast<s16>(OneClassOf(inst)));
    e.CallAbs(fast ? reinterpret_cast<const void*>(&JitRunFast)
                   : reinterpret_cast<const void*>(&JitRunOne));
    LoadFixed(); // C5: dyncom ran on the CPU state in memory
}

void Compiler::SvcTick() {
    // BUDGET was lowered by the region's n at its start: what this run (of linked regions) has
    // run through this SVC is BUDGET0 - BUDGET - n + index + 1
    Flush();
    e.MR(R3, CPU);
    e.SUBF(R4, BUDGET, BUDGET0);
    svc_fixups.emplace_back(e.Ptr(), cur_index + 1);
    e.ADDI(R4, R4, 0); // patched in Compile
    e.CallAbs(reinterpret_cast<const void*>(&JitSvcTick));
    LoadFixed(); // C5: r0 / r1 written in memory
}

} // namespace ArmJitPPC
