// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The JIT's switches (set by ApplyKeys, jit_keys.cpp). Older ones start off; the levers since exp5 start at
// their key defaults

#include <string>
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/options.h"

namespace ArmJitPPC {

bool g_enabled = false;
u32 g_diag = 0;
bool g_vfp_ldst = false;
bool g_vfp_cdp = false;
bool g_vfp_move = false;
bool g_vfp_fast = false;
bool g_vfp_cmp = false;
bool g_vfp_mla = false;
bool g_vfp_cvt = false;
bool g_hoist = false;
u32 g_pad = 0;          // jitpad=N: N nops after each guest instruction (code-size sensitivity test)
bool g_pad_skip = false; // jitpadskip=1: a branch over the pad (size without the executed nops)
u32 g_fm_reg = 0; // jitfmreg=1: the fastmem base in r25 (pool of 11) instead of reloaded per access; 2: pool of 11 only (Cemu test)
bool g_fm_mask = false; // jitfmmask=1: fastmem address = guest address & 0x3FFFFFFF, no alignment / range branch (pa22: misaligned brx accesses never trap on Espresso)
bool g_fm_check = false; // jitfmchk=1: fastmem stubs (faults, patched hot sites) try a page-table access before the C++ slow path
bool g_fast_ldm = false;
bool g_fast_excl = false;
bool g_superblock = false;
bool g_thumb = true;
bool g_thumb_one = true;
bool g_reg_shift = true;
bool g_vfp_double = true;
bool g_dual = true;
bool g_vfp_movrr = true;
bool g_svc_tick = true;
bool g_jit_svc = false;
bool g_jit_media = true;
bool g_vfp_rz = true;
std::string g_dump;
bool g_cold = false;
bool g_vfp_cold = false;
bool g_vfp_addr = false;
bool g_fwd = false;
u32 g_fixed = 0;
bool g_cached_branch = false;
bool g_sched_lookup = false;
bool g_vmla_hw = false;
bool g_vfp_relaxed = false;
bool g_vfp_relaxed_ni = false;
bool g_vfp_relaxed_mla = false;
Stats g_stats;

} // namespace ArmJitPPC
