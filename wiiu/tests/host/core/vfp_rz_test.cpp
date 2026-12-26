// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 / arm64 / big-endian (qemu-ppc) unit test of core/arm/dyncom/jit_ppc/translate/vfp_rz.h (vfprz: native VFP
// when the guest FPSCR rounds toward zero):
// - the mode gate over every FPSCR mode byte, scalar and vector, the bank-0 rule and the result exponent bound
// - the value model of the checked VADD / VSUB / VMUL / VNMUL / VDIV path with the host FPU in round-toward-zero
//   (fesetround; on the big-endian run that is the PowerPC FPSCR[RN] = 01 of qemu-ppc, the Espresso's rounding
//   the JIT sets with mtfsb1 31) against an independent exact integer reference of IEEE single round-toward-zero
//   (truncation of the exact value, inexact flag): every native result is the reference's bits and inexact flag,
//   every overflow (RZ: FLT_MAX + OFC) and every tiny result goes to dyncom, every other normal result stays native
// - int -> float (VCVT.F32.S32 / U32: the exact double, frsp) the same way
// dyncom = the reference is checked by the qemu-ppc JIT diff [vfprz] (src/tests/core/arm/jit_ppc_diff.cpp).
// Built and run by wiiu/tests/host (wiiu_host_tests, ctest), with -frounding-math for this file.

#include <cfenv>
#include <cstring>
#include <catch2/catch_test_macros.hpp>
#include "core/arm/dyncom/jit_ppc/translate/vfp_rz.h"

namespace RZ = ArmJitPPC::VfpRz;

namespace {

struct Rng {
    u32 s;
    u32 Next() {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return s;
    }
    u32 Below(u32 n) {
        return Next() % n;
    }
};

u32 Bits(float f) {
    u32 u;
    std::memcpy(&u, &f, 4);
    return u;
}
float Float(u32 u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

// --- exact reference: IEEE single, round toward zero ---------------------------------------------------------

enum class Kind { Normal, Zero, Overflow, Tiny };
struct Ref {
    Kind kind;
    u32 bits;
    bool inexact;
};

/// sign, value = mag * 2^exp2 with sticky (an extra nonzero below bit 0) -> the RZ single
Ref Pack(u32 sign, u64 mag, int exp2, bool sticky) {
    if (mag == 0)
        return {sticky ? Kind::Tiny : Kind::Zero, sign, sticky};
    int top = 63;
    while (!(mag >> top))
        top--;
    // value = 1.xxx * 2^(exp2 + top); biased exponent
    const int e = exp2 + top + 127;
    if (e >= 255)
        return {Kind::Overflow, 0, true};
    if (e < 1)
        return {Kind::Tiny, 0, true};
    u32 sig;
    bool lost = sticky;
    if (top >= 23) {
        const int drop = top - 23;
        sig = static_cast<u32>(mag >> drop);
        if (drop && (mag & ((u64(1) << drop) - 1)))
            lost = true;
    } else {
        sig = static_cast<u32>(mag << (23 - top));
    }
    return {Kind::Normal, sign | (static_cast<u32>(e) << 23) | (sig & 0x7fffff), lost};
}

/// (significand with the hidden bit, exponent of its unit) of a normal or zero single
void Unpack(u32 v, u64& mag, int& exp2) {
    const u32 e = (v >> 23) & 0xff;
    mag = e ? ((v & 0x7fffff) | 0x800000u) : 0;
    exp2 = static_cast<int>(e) - 150;
}

Ref RefOp(RZ::Op op, u32 n, u32 m) {
    u64 a, b;
    int ea, eb;
    Unpack(n, a, ea);
    Unpack(m, b, eb);
    const u32 sn = n & 0x80000000u, sm = m & 0x80000000u;
    switch (op) {
    case RZ::Op::Mul:
    case RZ::Op::NMul: {
        Ref r = Pack(sn ^ sm, a * b, ea + eb, false);
        if (op == RZ::Op::NMul && (r.kind == Kind::Normal || r.kind == Kind::Zero))
            r.bits ^= 0x80000000u;
        return r;
    }
    case RZ::Op::Div: {
        if (b == 0)
            return {Kind::Overflow, 0, true}; // (a zero divisor: DZC, never native)
        // a / b = (a << 40) / b * 2^(ea - eb - 40)
        const u64 num = a << 40;
        return Pack(sn ^ sm, num / b, ea - eb - 40, (num % b) != 0);
    }
    default: {
        const u32 sb = op == RZ::Op::Sub ? sm ^ 0x80000000u : sm;
        if (a == 0 && b == 0)
            return {Kind::Zero, (sn == sb) ? sn : 0u, false}; // +0 unless both -0 (RZ)
        if (a == 0)
            return Pack(sb, b, eb, false);
        if (b == 0)
            return Pack(sn, a, ea, false);
        // the larger exponent first; both at bit 62 - 23 = 39 of a u64, the other shifted right with sticky
        u32 s1 = sn, s2 = sb;
        u64 x = a, y = b;
        int e1 = ea, e2 = eb;
        if (e1 < e2 || (e1 == e2 && x < y)) {
            std::swap(x, y);
            std::swap(e1, e2);
            std::swap(s1, s2);
        }
        x <<= 39;
        y <<= 39;
        const int d = e1 - e2;
        bool sticky = false;
        if (d >= 63) {
            sticky = y != 0;
            y = 0;
        } else if (d) {
            sticky = (y & ((u64(1) << d) - 1)) != 0;
            y >>= d;
        }
        if (s1 == s2)
            return Pack(s1, x + y, e1 - 39, sticky);
        // x > y in magnitude: x - y - (sticky part) truncates like x - y - epsilon: borrow one unit and keep
        // the sticky (x - y - eps = (x - y - 1) + (1 - eps))
        u64 r = x - y;
        if (sticky)
            r -= 1;
        if (r == 0 && !sticky)
            return {Kind::Zero, 0u, false}; // exact cancellation: +0 (RZ)
        return Pack(s1, r, e1 - 39, sticky);
    }
    }
}

// --- the host FPU under round toward zero ---------------------------------------------------------------------

u32 HostOp(RZ::Op op, u32 n, u32 m, bool& inexact) {
    volatile float a = Float(n), b = Float(m);
    volatile float r;
    std::feclearexcept(FE_ALL_EXCEPT);
    switch (op) {
    case RZ::Op::Add: r = a + b; break;
    case RZ::Op::Sub: r = a - b; break;
    case RZ::Op::Div: r = a / b; break;
    default: r = a * b; break;
    }
    inexact = std::fetestexcept(FE_INEXACT) != 0;
    return Bits(r);
}

u32 Value(Rng& rng) {
    const u32 sign = (rng.Next() & 1) << 31, mant = rng.Next() & 0x7fffff;
    switch (rng.Below(12)) {
    case 0: return sign;                                          // +-0
    case 1: return sign | ((254 - rng.Below(3)) << 23) | mant;    // near FLT_MAX
    case 2: return sign | 0x7f7fffffu;                            // FLT_MAX
    case 3: return sign | ((1 + rng.Below(3)) << 23) | mant;      // near FLT_MIN
    case 4: return sign | (127 + rng.Below(24)) << 23;            // powers of two
    case 5: return sign | ((127 + rng.Below(8)) << 23) | (mant & 0x7f0000); // short mantissas (exact ops)
    case 6: return sign | (127 << 23) | 0x7fffff;                 // 2 - ulp
    default: return sign | ((1 + rng.Below(254)) << 23) | mant;   // any normal
    }
}

/// m close to n (cancellation), sometimes equal magnitude
u32 Near(Rng& rng, u32 n) {
    const u32 delta = rng.Below(4) == 0 ? 0 : rng.Below(1u << rng.Below(24));
    u32 m = (n & 0x7fffffff) + (rng.Next() & 1 ? delta : 0u - delta);
    if (((m >> 23) & 0xff) == 0 || ((m >> 23) & 0xff) == 255)
        m = n & 0x7fffffff;
    return m | (rng.Next() & 0x80000000u);
}

} // namespace

TEST_CASE("vfprz: the mode gate", "[vfprz]") {
    for (u32 byte = 0; byte < 256; byte++) {
        const u32 fpscr = (byte << 16) | 0xf000009fu; // NZCV, flags: ignored
        const u32 rmode = byte >> 6, len = byte & 7, stride = (byte >> 4) & 3;
        const bool vec = len || stride;
        for (const bool scalar : {false, true}) {
            const RZ::Path want = (rmode == 0 && (scalar || !vec))   ? RZ::Path::Nearest
                                  : (rmode == 3 && (scalar || !vec)) ? RZ::Path::TowardZero
                                                                     : RZ::Path::Slow;
            INFO("byte " << byte << " scalar " << scalar);
            CHECK(RZ::Gate(fpscr, scalar) == want);
        }
    }
    // FZ, DN and bit 19 never matter; the MGS3D modes
    CHECK(RZ::Gate(0x03c00000, false) == RZ::Path::TowardZero);
    CHECK(RZ::Gate(0x03c30000, false) == RZ::Path::Slow);
    CHECK(RZ::Gate(0x03c30000, true) == RZ::Path::TowardZero);
    CHECK(RZ::Gate(0x03080000, false) == RZ::Path::Nearest);
    CHECK(RZ::Gate(0x00400000, true) == RZ::Path::Slow); // RP
    CHECK(RZ::Gate(0x00800000, true) == RZ::Path::Slow); // RM
}

TEST_CASE("vfprz: bank-0 rule and result bound", "[vfprz]") {
    for (u32 s = 0; s < 32; s++)
        CHECK(RZ::ScalarDest(s) == (s < 8));
    CHECK(RZ::ResultExpOk(0x7f7fffffu, false));
    CHECK_FALSE(RZ::ResultExpOk(0x7f7fffffu, true));
    CHECK_FALSE(RZ::ResultExpOk(0xff000000u, true));
    CHECK(RZ::ResultExpOk(0x7effffffu, true));
    CHECK(RZ::ResultExpOk(0x00800000u, true));
    CHECK_FALSE(RZ::ResultExpOk(0x007fffffu, true));
    CHECK_FALSE(RZ::ResultExpOk(0x7f800000u, false));
}

TEST_CASE("vfprz: checked fast path in RZ = exact truncation", "[vfprz]") {
    const int saved = std::fegetround();
    REQUIRE(std::fesetround(FE_TOWARDZERO) == 0);
    static constexpr RZ::Op ops[] = {RZ::Op::Add, RZ::Op::Sub, RZ::Op::Mul, RZ::Op::NMul, RZ::Op::Div};
    static constexpr const char* names[] = {"vadd", "vsub", "vmul", "vnmul", "vdiv"};
    u64 native = 0, slow = 0, overflow = 0, tiny = 0, inexact = 0;
    u32 bad = 0;
    for (u32 k = 0; k < 5; k++) {
        Rng rng{0x9e3779b9u + k};
        for (u32 i = 0; i < 400000; i++) {
            const u32 n = Value(rng);
            const u32 m = (k <= 1 && rng.Below(3) == 0) ? Near(rng, n) : Value(rng);
            const Ref ref = RefOp(ops[k], n, m);
            bool host_inexact;
            const u32 host = HostOp(ops[k], n, m, host_inexact);
            u32 out;
            bool ixc;
            const bool keep = RZ::NativeSingle(ops[k], n, m, host, host_inexact, true, out, ixc);
            const bool divisor_zero = ops[k] == RZ::Op::Div && (m & 0x7fffffff) == 0;
            bool ok = true;
            if (keep) {
                native++;
                inexact += ixc;
                ok = (ref.kind == Kind::Normal || ref.kind == Kind::Zero) && out == ref.bits && ixc == ref.inexact;
            } else {
                slow++;
                overflow += ref.kind == Kind::Overflow;
                tiny += ref.kind == Kind::Tiny;
                // only overflow, tiny, the top binade, a zero divisor or an inexact zero may leave
                const bool must_keep = !divisor_zero && ref.kind == Kind::Normal && RZ::ResultExpOk(ref.bits, true);
                ok = !must_keep;
            }
            if (!ok && bad++ < 10)
                FAIL_CHECK(names[k] << " " << std::hex << n << " " << m << ": ref kind " << int(ref.kind) << " bits "
                                    << ref.bits << " ixc " << ref.inexact << ", host " << host << " ixc "
                                    << host_inexact << ", native " << keep << " " << out);
        }
    }
    std::fesetround(saved);
    INFO("native " << native << " slow " << slow << " (overflow " << overflow << ", tiny " << tiny << ") inexact "
                   << inexact);
    CHECK(bad == 0);
    CHECK(native > 1500000); // most cases stay native
    CHECK(overflow > 1000);
    CHECK(tiny > 1000);
    CHECK(inexact > 100000);
}

TEST_CASE("vfprz: int -> float in RZ = truncation", "[vfprz]") {
    const int saved = std::fegetround();
    REQUIRE(std::fesetround(FE_TOWARDZERO) == 0);
    Rng rng{7};
    u32 bad = 0, inexact = 0;
    for (u32 i = 0; i < 400000; i++) {
        u32 v;
        switch (i < 64 ? 4 : rng.Below(4)) {
        case 0: v = rng.Next(); break;
        case 1: v = rng.Next() >> rng.Below(32); break;
        case 2: v = (1u << rng.Below(32)) + rng.Below(5) - 2; break;
        default: v = i < 64 ? (0x80000000u >> (i / 2)) - (i & 1) : 0xffffffffu - rng.Below(300); break;
        }
        for (const bool is_signed : {false, true}) {
            volatile u32 uv = v;
            volatile s32 sv = static_cast<s32>(v);
            std::feclearexcept(FE_ALL_EXCEPT);
            // as the JIT does it: the integer exactly as a double, one rounding to single
            volatile double d = is_signed ? static_cast<double>(sv) : static_cast<double>(uv);
            volatile float f = static_cast<float>(d);
            const bool host_inexact = std::fetestexcept(FE_INEXACT) != 0;
            const u32 sign = is_signed && sv < 0 ? 0x80000000u : 0u;
            const u64 mag = is_signed ? (sv < 0 ? u64(0) - static_cast<s64>(sv) : static_cast<u64>(sv)) : uv;
            const Ref ref = Pack(sign, mag, 0, false);
            const u32 want = ref.kind == Kind::Zero ? 0u : ref.bits;
            inexact += ref.inexact;
            if ((Bits(f) != want || host_inexact != ref.inexact) && bad++ < 10)
                FAIL_CHECK(std::hex << v << " signed " << is_signed << ": host " << Bits(f) << " ixc " << host_inexact
                                    << ", ref " << want << " ixc " << ref.inexact);
        }
    }
    std::fesetround(saved);
    CHECK(bad == 0);
    CHECK(inexact > 1000);
}
