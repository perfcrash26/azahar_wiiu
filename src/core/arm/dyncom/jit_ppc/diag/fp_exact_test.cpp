// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// fptest=1: native single-precision results vs dyncom's, at JIT start (Wii U)

#include <cstring>
#include "common/logging/log.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/diag/hooks.h"
#include "core/arm/dyncom/jit_ppc/dyncom_bridge.h"
#include "core/arm/skyeye_common/armstate.h"
#include "core/arm/skyeye_common/vfp/vfp.h"

namespace ArmJitPPC {

bool g_fptest = false;

#if defined(__WIIU__)
// fptest=1: native single-precision results vs dyncom's (JitVfpCdp on S0 = S0 op S1, S2), for
// operands and results that are normal numbers (the native fast paths' condition)
namespace {
float AsF(u32 v) { float f; std::memcpy(&f, &v, 4); return f; }
u32 AsU(float f) { u32 v; std::memcpy(&v, &f, 4); return v; }
bool Normal(u32 v) { const u32 e = (v >> 23) & 0xff; return e != 0 && e != 0xff; }
u32 NativeOp(int k, u32 d, u32 n, u32 m) {
    const float fd = AsF(d), fn = AsF(n), fm = AsF(m);
    float r = 0;
    switch (k) {
    case 0: asm("fmadds %0,%1,%2,%3" : "=f"(r) : "f"(fn), "f"(fm), "f"(fd)); break;  // VMLA  d + n*m
    case 1: asm("fnmsubs %0,%1,%2,%3" : "=f"(r) : "f"(fn), "f"(fm), "f"(fd)); break; // VMLS  d - n*m
    case 2: asm("fnmadds %0,%1,%2,%3" : "=f"(r) : "f"(fn), "f"(fm), "f"(fd)); break; // VNMLA -d - n*m
    case 3: asm("fmsubs %0,%1,%2,%3" : "=f"(r) : "f"(fn), "f"(fm), "f"(fd)); break;  // VNMLS -d + n*m
    case 4: asm("fadds %0,%1,%2" : "=f"(r) : "f"(fn), "f"(fm)); break;
    case 5: asm("fsubs %0,%1,%2" : "=f"(r) : "f"(fn), "f"(fm)); break;
    case 6: asm("fmuls %0,%1,%2" : "=f"(r) : "f"(fn), "f"(fm)); break;
    case 7: asm("fdivs %0,%1,%2" : "=f"(r) : "f"(fn), "f"(fm)); break;
    case 8: { // VMLA as fmuls + fadds (two single roundings)
        float p;
        asm("fmuls %0,%1,%2" : "=f"(p) : "f"(fn), "f"(fm));
        asm("fadds %0,%1,%2" : "=f"(r) : "f"(fd), "f"(p));
        break;
    }
    case 9: { // VMLA in double: exact product, sum rounded to double, then to single
        double p, s;
        asm("fmul %0,%1,%2" : "=f"(p) : "f"(fn), "f"(fm));
        asm("fadd %0,%1,%2" : "=f"(s) : "f"(fd), "f"(p));
        asm("frsp %0,%1" : "=f"(r) : "f"(s));
        break;
    }
    default: { // VMLA as a double fused multiply-add, then rounded to single
        double s;
        asm("fmadd %0,%1,%2,%3" : "=f"(s) : "f"(fn), "f"(fm), "f"(fd));
        asm("frsp %0,%1" : "=f"(r) : "f"(s));
        break;
    }
    }
    return AsU(r);
}
} // namespace

void RunFpExactTest(ARMul_State& cpu) {
    static const char* const names[] = {"VMLA", "VMLS", "VNMLA", "VNMLS", "VADD", "VSUB", "VMUL", "VDIV",
                                        "VMLA(fmuls+fadds)", "VMLA(double mul+add)", "VMLA(double fmadd)"};
    // VFP data processing on S0 (Sd, accumulator), S1 (Sn), S2 (Sm)
    static const u32 encodings[] = {0xEE000A81u, 0xEE000AC1u, 0xEE100AC1u, 0xEE100A81u,
                                    0xEE300A81u, 0xEE300AC1u, 0xEE200A81u, 0xEE800A81u,
                                    0xEE000A81u, 0xEE000A81u, 0xEE000A81u};
    const auto saved_ext = cpu.ExtReg;
    const u32 saved_fpscr = cpu.VFP[VFP_FPSCR];
    u32 seed = 0x12345678;
    const auto rnd = [&seed] { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
    // operands: exponent 100..154 (products and sums stay normal mostly), random sign and mantissa
    const auto operand = [&rnd] { const u32 r = rnd(); return (r & 0x807fffffu) | ((100u + (rnd() % 55u)) << 23); };
    for (const u32 fpscr : {0u, 0x03000000u}) { // plain; RunFast (FZ, DN)
        for (int k = 0; k < 11; k++) {
            u32 tested = 0, mismatches = 0, skipped = 0;
            std::string first;
            const u32 t0 = Tick();
            for (u32 i = 0; i < 50000; i++) {
                const u32 d = operand(), n = operand(), m = operand();
                const u32 native = NativeOp(k, d, n, m);
                if (!Normal(native)) {
                    skipped++;
                    continue;
                }
                cpu.VFP[VFP_FPSCR] = fpscr;
                cpu.ExtReg[0] = d;
                cpu.ExtReg[1] = n;
                cpu.ExtReg[2] = m;
                JitVfpCdp(&cpu, encodings[k]);
                const u32 dyn = cpu.ExtReg[0];
                tested++;
                if (dyn != native) {
                    if (mismatches++ < 3)
                        first += fmt::format(" d={:08x} n={:08x} m={:08x} dyn={:08x} ppc={:08x}", d, n, m, dyn, native);
                }
            }
            LOG_INFO(Core_ARM11, "FPTEST {} fpscr={:08x} tested={} mismatches={} skipped={} ticks={}{}",
                     names[k], fpscr, tested, mismatches, skipped, Tick() - t0, first);
        }
    }
    // JitVmlaNormal vs dyncom: the four VMLA ops, wide and narrow exponents, near-cancellation
    for (const u32 fpscr : {0u, 0x03000000u, 0x03c00000u}) { // (+ RZ FZ DN: vfprz)
        for (int k = 0; k < 4; k++) {
            u32 tested = 0, mismatches = 0, declined = 0;
            std::string first;
            for (u32 i = 0; i < 200000; i++) {
                const u32 r = rnd();
                const u32 wide = 1u + (rnd() % 254u), narrow = 100u + (rnd() % 55u);
                const u32 n = (rnd() & 0x807fffffu) | (((r & 1) ? wide : narrow) << 23);
                const u32 m = (rnd() & 0x807fffffu) | ((100u + (rnd() % 55u)) << 23);
                u32 d = (rnd() & 0x807fffffu) | ((1u + (rnd() % 254u)) << 23);
                if (r & 2) { // d close to -(n*m) or +(n*m): cancellation in the add
                    const u32 p = AsU(AsF(n) * AsF(m));
                    if (Normal(p))
                        d = (p ^ ((r & 4) ? 0x80000000u : 0u)) + ((rnd() % 5u) - 2u);
                }
                if (!Normal(d))
                    continue;
                cpu.ExtReg[0] = d;
                cpu.ExtReg[1] = n;
                cpu.ExtReg[2] = m;
                cpu.VFP[VFP_FPSCR] = fpscr;
                if (!JitVmlaNormal(&cpu, encodings[k])) {
                    declined++;
                    continue;
                }
                const u32 fast = cpu.ExtReg[0], fast_fpscr = cpu.VFP[VFP_FPSCR];
                cpu.ExtReg[0] = d;
                cpu.VFP[VFP_FPSCR] = fpscr;
                JitVfpCdp(&cpu, encodings[k]);
                tested++;
                if (fast != cpu.ExtReg[0] || fast_fpscr != cpu.VFP[VFP_FPSCR]) {
                    if (mismatches++ < 3)
                        first += fmt::format(" d={:08x} n={:08x} m={:08x} dyn={:08x}/{:08x} fast={:08x}/{:08x}", d, n,
                                             m, cpu.ExtReg[0], cpu.VFP[VFP_FPSCR], fast, fast_fpscr);
                }
            }
            LOG_INFO(Core_ARM11, "FPTEST {}(JitVmlaNormal) fpscr={:08x} tested={} mismatches={} declined={}{}",
                     names[k], fpscr, tested, mismatches, declined, first);
        }
    }
    cpu.ExtReg = saved_ext;
    cpu.VFP[VFP_FPSCR] = saved_fpscr;
}
#else
void RunFpExactTest(ARMul_State&) {}
#endif

} // namespace ArmJitPPC
