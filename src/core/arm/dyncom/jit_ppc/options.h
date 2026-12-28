// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Code-generation switches of the JIT (internal). Set once from the feature keys by ApplyKeys
// (jit_keys.cpp, where each key, its default and the measurements behind it are listed), read by
// the translator and the region code. Measurement switches are in diag/jit_diag.h.

#pragma once

#include <string>
#include "common/common_types.h"

namespace ArmJitPPC {

// VFP (jitv*): native VLDR/VSTR/VLDM/VSTM, cpdo calls, VMOV/VMRS, VADD/VSUB/VMUL/VDIV.F32,
// VCMP.F32, VMLA family .F32, VCVT
extern bool g_vfp_ldst, g_vfp_cdp, g_vfp_move, g_vfp_fast, g_vfp_cmp, g_vfp_mla, g_vfp_cvt;
/// jitvcold: VFP fallback calls out of line (the cold area after the region)
extern bool g_vfp_cold;
/// jitvaddr: single-word VLDR/VSTR address computed in one instruction
extern bool g_vfp_addr;
/// vmlahw: all-normal VMLA family natively with ARM's non-fused semantics (new baselines)
extern bool g_vmla_hw;
/// vfprelaxed: VFP arithmetic straight on the FPU (_ni: host FPSCR[NI] follows FZ; _mla: VMLA too)
extern bool g_vfp_relaxed, g_vfp_relaxed_ni, g_vfp_relaxed_mla;
/// jitldm: LDM/STM and VLDM/VSTM with one page check per instruction
extern bool g_fast_ldm;
/// jitexcl: LDREX / STREX and MRC / MCR p15 call a direct handler, not the interpreter
extern bool g_fast_excl;
/// jitcold: memory slow paths after the epilogue, fast paths fall through
extern bool g_cold;
/// jithoist: a region's first-use guest-register loads emitted together at its body entry
extern bool g_hoist;
/// jitpad / jitpadskip: nops after each guest instruction (code-size sensitivity), a branch over them
extern u32 g_pad;
extern bool g_pad_skip;
/// jitfmreg: 1 the fastmem base in r25 (pool of 11); 2 pool of 11 only
extern u32 g_fm_reg;
/// jitfmmask: fastmem accesses mask the address to the 1 GB window instead of testing it
extern bool g_fm_mask;
/// jitfmchk: a fastmem site's stub does a page-table access before the C++ slow path
extern bool g_fm_check;
/// fmhot: faults before a fastmem site goes to the checked path
extern u16 g_fm_hot;
/// jitfwd: data processing reads and writes the cached host registers directly
extern bool g_fwd;
/// c5: guest registers (bits 0-15) and flags N/Z/C/V (bits 16-19) in fixed host registers
extern u32 g_fixed;
/// jitcb: conditional B/BL/BX/BLX test the cached flags
extern bool g_cached_branch;
/// jitsched: memory checks scheduled around the page-table load
extern bool g_sched_lookup;
/// jitsb: a conditional branch does not end the region (superblocks)
extern bool g_superblock;
/// jitthumb (exp5, default on): Thumb code compiled too (regions keyed pc | 1); off: Thumb runs in dyncom
extern bool g_thumb;
/// jitthumbone: inside a Thumb region, instructions without native code run through dyncom's handler (JitRunOne)
extern bool g_thumb_one;
/// jitregshift (exp5): data processing with a register-specified shift (Rm, LSL Rs; Thumb LSL Rd, Rs) compiled
/// natively; off: handed back to dyncom (JitRunOne)
extern bool g_reg_shift;
/// jitvdbl (exp5, default on): VMUL/VNMUL.F64 and VCVT.F64.F32 / VCVT.F32.F64 natively (plain FPSCR, normal or zero operands)
extern bool g_vfp_double;
/// jitdual (exp5, default on): LDRD / STRD compiled (two word accesses, as dyncom); off: handed back to dyncom
extern bool g_dual;
/// jitvmovrr (exp5, default on): VMOV between two core registers and a double / two singles compiled; off: handed back
extern bool g_vfp_movrr;
/// svctick (exp5, default on): SVC 0x28 GetSystemTick answered in the interpreter's SWI (timer charge + r0/r1
/// as the HLE path) without SVCContext, the kernel lock and the host clock reads; off: the HLE call
extern bool g_svc_tick;
/// jitsvc (exp5, default off; needs svctick): an unconditional SVC 0x28 inside a region calls JitSvcTick (the
/// timer charged for the instructions run so far, as dyncom's SWI) instead of ending the region there
extern bool g_jit_svc;
/// jitmedia (Exp7; default on, jitmedia=0 turns it off): ARMv6 media ops (uqsub8, sel, uxtb16, uhadd8,
/// uadd8, pkh*, usub8, uqadd8, ssub8 and
/// siblings; translate/media_swar.h) compiled natively, GE in CPSR; off: handed back to dyncom (JitRunOne)
extern bool g_jit_media;
/// vfprz (Exp7; default on, vfprz=0 turns it off): the native VFP paths also run when the guest FPSCR
/// rounds toward zero (host FPSCR[RN]
/// switched around each rounding instruction; translate/vfp_rz.h), and bank-0 destinations ignore LEN / STRIDE
extern bool g_vfp_rz;
/// jitdump=<hex pc>,...: log the ARM and PPC words of regions covering them
extern std::string g_dump;

} // namespace ArmJitPPC
