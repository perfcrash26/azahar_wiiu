// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// vfprz (Exp7): native VFP data processing when the guest FPSCR rounds toward zero. Pure rules shared by the
// emitter (translate/vfp_data.cpp) and the host unit test (wiiu/tests/host/core/vfp_rz_test.cpp):
// - Gate: which guest FPSCR modes run the native code (round to nearest as before, or toward zero) and which go
//   to dyncom. The emitter tests the same byte: rlwinm r0, fpscr, 16, 24, 31; andi. r0, r0, mask; == 0 nearest,
//   == RzKey toward zero, else slow.
// - ScalarDest: dyncom's FREG_BANK rule (vfp_single_cpdo): a destination in S0-S7 makes the op scalar whatever
//   FPSCR.LEN says, so a bank-0 op ignores LEN / STRIDE.
// - ResultExpOk: the native result's exponent field (1..253 with the key: under RZ an overflow returns FLT_MAX with
//   OFC, so the top binade goes to the slow path; 1..254 without, as before).
// - NativeSingle (host test only): the value-level model of the checked VADD / VSUB / VMUL / VDIV path: which
//   operand / result classes are native, and the result from the host FPU (rounding set by the caller).

#pragma once

#include <cstring>
#include "common/common_types.h"

namespace ArmJitPPC::VfpRz {

/// The FPSCR byte the gate tests: (fpscr >> 16) & 0xff = LEN (bits 0-2), bit 19 (3), STRIDE (4-5), RMode (6-7)
inline constexpr u32 ModeByte(u32 fpscr) {
    return (fpscr >> 16) & 0xff;
}
inline constexpr u32 MaskVector = 0xf7; // LEN, STRIDE, RMode
inline constexpr u32 MaskScalar = 0xc0; // RMode only (OP_SCALAR ops, bank-0 destinations)
inline constexpr u32 RzKey = 0xc0;      // RMode 3: toward zero

enum class Path { Nearest, TowardZero, Slow };

inline constexpr Path Gate(u32 fpscr, bool scalar) {
    const u32 k = ModeByte(fpscr) & (scalar ? MaskScalar : MaskVector);
    return k == 0 ? Path::Nearest : k == RzKey ? Path::TowardZero : Path::Slow;
}

/// Single-precision register number (Vd:D) in bank 0 (S0-S7): dyncom runs the op once whatever LEN is
inline constexpr bool ScalarDest(u32 sd) {
    return (sd & 0x18) == 0;
}

/// The highest exponent field - 1 a native single result may have (CMPLWI after exponent - 1)
inline constexpr u32 MaxResultExpM1(bool rz_key) {
    return rz_key ? 252 : 253;
}
inline constexpr bool ResultExpOk(u32 bits, bool rz_key) {
    return ((bits >> 23) & 0xff) - 1u <= MaxResultExpM1(rz_key);
}

inline constexpr bool NormalOrZero(u32 v) {
    return (v & 0x7fffffff) == 0 || ((v >> 23) & 0xff) - 1u <= 253;
}

enum class Op { Add, Sub, Mul, Div, NMul };

/// Model of the checked native path (vfp_data.cpp VfpFastChecked) on values: true when the native code keeps the
/// instruction (result and inexact set), false when it goes to dyncom. `inexact` is what FPSCR[FI] would say: the
/// caller passes the host FPU's result and inexact flag for n op m (computed in the guest's rounding mode).
inline bool NativeSingle(Op op, u32 n, u32 m, u32 host_result, bool host_inexact, bool rz_key, u32& result,
                         bool& ixc) {
    if (!NormalOrZero(n))
        return false;
    if (op == Op::Div ? (((m >> 23) & 0xff) - 1u > 253) : !NormalOrZero(m))
        return false; // (a zero divisor: DZC)
    u32 r = host_result;
    if (op == Op::NMul)
        r ^= 0x80000000u;
    if ((r & 0x7fffffff) == 0) {
        // zero only when exact by construction
        const u32 an = n & 0x7fffffff, am = m & 0x7fffffff;
        const bool exact = op == Op::Div ? an == 0 : (op == Op::Mul || op == Op::NMul) ? (an == 0 || am == 0) : an == am;
        if (!exact)
            return false;
        result = r;
        ixc = false;
        return true;
    }
    if (!ResultExpOk(r, rz_key))
        return false;
    result = r;
    ixc = host_inexact;
    return true;
}

} // namespace ArmJitPPC::VfpRz
