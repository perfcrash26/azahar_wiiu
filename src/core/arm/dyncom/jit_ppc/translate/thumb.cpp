// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// jitthumb (exp5): Thumb instructions in a Thumb region. Branches are compiled here, as dyncom's
// Thumb branch handlers run them (B_2_THUMB, B_COND_THUMB, BL_1_THUMB, BL_2_THUMB, BLX_1_THUMB,
// BX / BLX); everything else is dyncom's own Thumb -> ARM translation (TranslateThumbInstruction)
// through the ARM paths, which read PC as Thumb does (Compiler::PcRead / PcReadAligned).
// Forms that read or write PC in other ways (high-register ADD / CMP / MOV with PC, BX PC) are not
// compiled: the region stops before them and dyncom runs them.

#include "core/arm/dyncom/arm_dyncom_thumb.h"
#include "core/arm/dyncom/jit_ppc/translate/compiler.h"

namespace ArmJitPPC {

Result Compiler::ThumbCondBranch(u32 cond, u32 target, u32 next) {
    // as Instr's uncached path for a conditional ARM branch: both exits from memory state
    Flush();
    caching = false;
    u32* skip = CondSkip(cond);
    ExitTo(target);
    e.Bind(skip);
    ExitTo(next);
    caching = true;
    return Result::Ended;
}

Result Compiler::ThumbBranchExchange(u32 rm, bool link, u32 pc) {
    // dyncom BX / BLX (register) in Thumb state: T = Rm & 1, PC = Rm & ~1; BLX: LR = (pc + 2) | 1,
    // written after Rm is read
    Load(rm, R4);
    if (link) {
        e.LoadImm(R5, (pc + 2) | 1);
        Store(R5, 14);
    }
    e.ANDI_(R5, R4, 1);
    e.STW(R5, CPU, o.t);
    e.RLWINM(R4, R4, 0, 0, 30);
    e.STW(R4, CPU, o.reg[15]);
    ExitIndirect();
    return Result::Ended;
}

Result Compiler::ThumbLongBranch(u32 t, u32 pc, bool to_arm) {
    // BL suffix (BL_2_THUMB): PC = LR + imm, LR = (pc + 2) | 1. BLX suffix (BLX_1_THUMB): PC =
    // (LR + imm) & ~3, LR = (pc + 2) | 1, T = 0. Right after its prefix the target is a constant
    const u32 imm = (t & 0x7ff) << 1;
    const u32 lr = (pc + 2) | 1;
    if (bl_prefix_pc + 2 == pc && bl_prefix_pc != 0) {
        u32 target = bl_prefix_lr + imm;
        e.LoadImm(R5, lr);
        Store(R5, 14);
        if (!to_arm) {
            ExitTo(target);
            return Result::Ended;
        }
        target &= ~3u;
        e.LI(R5, 0);
        e.STW(R5, CPU, o.t);
        SetPC(target);
        ExitIndirect();
        return Result::Ended;
    }
    Load(14, R4);
    e.ADDI(R4, R4, static_cast<s16>(imm));
    if (to_arm)
        e.RLWINM(R4, R4, 0, 0, 29);
    e.STW(R4, CPU, o.reg[15]);
    e.LoadImm(R5, lr);
    Store(R5, 14);
    if (to_arm) {
        e.LI(R5, 0);
        e.STW(R5, CPU, o.t);
    }
    ExitIndirect();
    return Result::Ended;
}

Result Compiler::ThumbInstr(u32 word, u32 pc, u32& arm) {
    arm = 0;
    const u32 t = GetThumbInstruction(word, pc);
    const u32 prefix_pc = bl_prefix_pc;
    bl_prefix_pc = 0;
    switch (t >> 11) {
    case 26:
    case 27: { // Bcc; cond 14 undefined, 15 SWI
        const u32 cond = (t >> 8) & 15;
        if (cond >= 14)
            return Result::Unsupported;
        const u32 imm = ((t & 0x7f) << 1) | ((t & 0x80) ? 0xffffff00u : 0);
        return ThumbCondBranch(cond, pc + 4 + imm, pc + 2);
    }
    case 28: { // B
        const u32 imm = ((t & 0x3ff) << 1) | ((t & 0x400) ? 0xfffff800u : 0);
        ExitTo(pc + 4 + imm);
        return Result::Ended;
    }
    case 30: { // BL / BLX prefix: LR = pc + 4 + (imm << 12)
        const u32 imm = ((t & 0x7ff) << 12) | ((t & 0x400) ? 0xff800000u : 0);
        const u32 lr = pc + 4 + imm;
        e.LoadImm(R4, lr);
        Store(R4, 14);
        bl_prefix_pc = pc;
        bl_prefix_lr = lr;
        return Result::Next;
    }
    case 31: // BL suffix
        bl_prefix_pc = prefix_pc;
        return ThumbLongBranch(t, pc, false);
    case 29: // BLX suffix (bit 0 set: undefined)
        if (t & 1)
            return Result::Unsupported;
        bl_prefix_pc = prefix_pc;
        return ThumbLongBranch(t, pc, true);
    default:
        break;
    }
    u32 size = 2;
    // (a translated instruction comes back UNINITIALIZED: dyncom checks only UNDEFINED and BRANCH)
    const ThumbDecodeStatus status = TranslateThumbInstruction(pc, word, &arm, &size);
    if (status == ThumbDecodeStatus::UNDEFINED || status == ThumbDecodeStatus::BRANCH) {
        arm = 0;
        return Result::Unsupported;
    }
    if ((t & 0xfc00) == 0x4400) { // high-register ADD / CMP / MOV, BX / BLX
        const u32 rd = (t & 7) | ((t >> 4) & 8), rs = (t >> 3) & 15;
        if ((t & 0xff00) == 0x4700)
            return rs == 15 ? Result::Unsupported : ThumbBranchExchange(rs, t & 0x80, pc);
        if (rd == 15 || rs == 15) {
            arm = 0; // dyncom runs it between regions (it may write PC)
            return Result::Unsupported;
        }
    }
    if ((t & 0xf800) == 0xa000) { // ADD Rd, PC, #imm: dyncom's ADD reads PC word-aligned
        e.LoadImm(R4, PcReadAligned(pc) + ((t & 0xff) << 2));
        Store(R4, (t >> 8) & 7);
        return Result::Next;
    }
    return Instr(arm, pc);
}

} // namespace ArmJitPPC
