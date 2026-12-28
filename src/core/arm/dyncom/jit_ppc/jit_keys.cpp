// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cstdlib>
#include "common/feature_keys.h"
#include "common/logging/log.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/fastmem/sites.h"
#include "core/arm/dyncom/jit_ppc/options.h"

namespace ArmJitPPC {

void ApplyKeys(const Common::FeatureKeys& k) {
    g_enabled = k.On("jit", true);
    // Float JIT keys, on by default since p27 (console MK7 hashes identical, +14-19%);
    // a battery key =0 turns one off
    g_vfp_ldst = k.On("jitvldst", true);
    g_vfp_cdp = k.On("jitvcdp", true);
    g_vfp_move = k.On("jitvmov", true);
    g_vfp_fast = k.On("jitvfast", true);
    g_vfp_cmp = k.On("jitvcmp", true);
    g_vfp_mla = k.On("jitvmla", true);
    g_vfp_cvt = k.On("jitvcvt", true);
    g_fast_ldm = k.On("jitldm", true);
    g_fast_excl = k.On("jitexcl", false);
    g_ldst_count = k.On("jitldcount", false);
    g_dump = k.Get("jitdump");
    g_cold = k.On("jitcold", true);
    g_hoist = k.On("jithoist", false);
    // code-size sensitivity (R1 gate): pad every compiled guest instruction
    g_pad = static_cast<u32>(std::clamp(std::atoi(k.Get("jitpad", "0").c_str()), 0, 16));
    g_pad_skip = g_pad && k.On("jitpadskip", false);
    // R1 cut 2: the fastmem base kept in r25 (one word less per access, one guest register less
    // cached). pa21 (exact): MK7 +2.3%, NSMB2 +1.3%; hot words per ARM 12.7 -> 11.5 with cut 1 (no gain alone)
    g_fm_reg = static_cast<u32>(std::clamp(std::atoi(k.Get("jitfmreg", "1").c_str()), 0, 2));
    // R1 cut 3: no alignment / window branch per fastmem access (pa22: misaligned lwbrx etc. never trap,
    // cost 0.25-0.28 ticks either way); addresses >= 0x40000000 then alias the window (retail games: none). pa23 (exact): MK7 +1.3%, NSMB2 +2.3%
    g_fm_mask = k.On("jitfmmask", true);
    // pa24: Pokemon 4583 hot sites patched to the slow stub (20% of ARM time in 10 M C++ calls, 97% to
    // normal memory); this sends them through the page table instead. pa25 (exact): NSMB2 +2.2%, MK7 +0.6%,
    // Pokemon core-1 ARM time -22% (fps unchanged: the title is GPU-thread bound)
    g_fm_check = k.On("jitfmchk", true);
    g_fm_hot = static_cast<u16>(std::max<u32>(1, k.Num("fmhot", 16))); // core-0 stall hunt: fewer fastmem faults
    g_jit_dup = k.On("jitdup", false); // pa28: region overlap (duplication) per window
    g_dispstat = k.On("dispstat", false); // pa31: C++ dispatch round trips
    // p131/p134 (exact, hashes unchanged): with jitvaddr MK7 +0.9% play / +1.6% steady, NSMB2 +2.2%
    g_vfp_cold = k.On("jitvcold", true);
    g_vfp_addr = k.On("jitvaddr", true);
#ifndef CITRA_WIIU_RELEASE // diag builds only
    g_one_prof = k.On("onepc", false); // hand-backs by guest PC / op / thread (diag)
    g_cdp_mode = k.On("cdpmode", false); // FPSCR mode at each VFP fallback (diag)
#endif
    g_thread_time = g_one_prof || k.On("threadtime", false); // (onepc: the thread ids)
    g_fwd = k.On("jitfwd", true);
    g_cached_branch = k.On("jitcb", true);   // J0: conditional branches on cached flags
    g_sched_lookup = k.On("jitsched", true); // memory checks around the table load
    g_superblock = k.On("jitsb", false);     // C7d step 2: regions past conditional branches
    g_thumb = k.On("jitthumb", true); // exp5 Thumb regions; console A/B 12-20: MH Stories +6.9 %, others flat
    g_thumb_one = k.On("jitthumbone", true); // exp5: hand-backs inside Thumb regions
    g_reg_shift = k.On("jitregshift", true); // exp5; console A/B 12-20: MH Stories +6.0 %, others flat
    g_vfp_double = k.On("jitvdbl", true);    // exp5; console A/B 12-20: MH Stories +3.4 %, others flat
    g_dual = k.On("jitdual", true);          // exp5; console A/B 12-20: MH Stories +1.7 %, others flat
    g_vfp_movrr = k.On("jitvmovrr", true);  // exp5; console A/B 12-20: MH Stories +1.7 %, others flat
    g_svc_tick = k.On("svctick", true);      // exp5; console A/B 12-21 (with markwords): MH Stories +7.3 %
    g_jit_svc = g_svc_tick && k.On("jitsvc", false); // exp5: SVC 0x28 inside regions (JitSvcTick)
    g_jit_media = k.On("jitmedia", true);   // Exp7: ARMv6 media ops natively (translate/media.cpp)
    g_vfp_rz = k.On("vfprz", true);         // Exp7: native VFP under round-toward-zero (translate/vfp_rz.h)
    g_vmla_hw = k.On("vmlahw", false);       // V1: VMLA as a real 3DS (fmuls + fadds)
    // G3: VFP arithmetic straight on the FPU: no operand/result class checks, no inexact flag
    // (normal results identical; sticky flags, flush-to-zero and NaN details may differ)
    // vfprelaxed=1: as above; =2: also the host FPSCR[NI] (flush denormals) follows the guest FZ
    {
        // p117: =3 default (exact: video and audio hashes = before), NSMB2 +4.5%, MK7 +2.8% (steady +4.7%)
        const int relaxed = std::atoi(k.Get("vfprelaxed", "3").c_str());
        g_vfp_relaxed = relaxed >= 1;
        g_vfp_relaxed_ni = relaxed == 2;
        g_vfp_relaxed_mla = relaxed == 1 || relaxed == 2; // =3: VMLA family stays exact
    }
    g_ledger_detail = k.On("ledger", false);
    // c5=<hex mask>: guest registers/flags kept in fixed host registers across regions (C5)
    {
        const u32 mask =
            static_cast<u32>(std::strtoul(k.Get("c5", "76001").c_str(), nullptr, 16)) & 0xFFFFF;
        g_fixed = __builtin_popcount(mask) <= 6 ? mask : 0;
        if (g_fixed)
            LOG_INFO(Core_ARM11, "C5: guest state {:05x} in fixed host registers", g_fixed);
    }
    // fptest=1: native FP vs dyncom bit-exactness test at JIT start
    g_fptest = k.On("fptest", false);
    // Console JIT bisect: battery key jitdiag=N (Diag* bits)
    g_diag = k.Num("jitdiag", 0);
}

} // namespace ArmJitPPC
