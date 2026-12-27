// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 / big-endian unit test of core/arm/dyncom/jit_ppc/translate/media_swar.h (jitmedia: the SWAR sequences the
// JIT emits for ARMv6 media instructions) against plain per-lane ARM semantics as dyncom implements them: every
// lane pair in every lane position (other lanes random), random words, random CPSR (GE and every other bit), every
// rotate / shift. Also the decoder against the FE deblock words and the forms that must hand back.
// Built and run by wiiu/tests/host (wiiu_host_tests, ctest).

#include <cstdint>
#include <cstdio>
#include <catch2/catch_test_macros.hpp>
#include "core/arm/dyncom/jit_ppc/translate/media_swar.h"

namespace {

using namespace ArmJitPPC::MediaSwar;

struct Rng {
    u32 s;
    u32 Next() {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return s;
    }
};

u32 Lane8(u32 v, int i) {
    return (v >> (8 * i)) & 0xff;
}
u32 Lane16(u32 v, int i) {
    return (v >> (16 * i)) & 0xffff;
}

// --- scalar references (ARM ARM pseudo-code; dyncom's handlers in arm_dyncom_interpreter.cpp) ---
Out RefByte(u32 a, u32 b, u32 cpsr, Op op) {
    u32 d = 0;
    cpsr &= ~0x000f0000u;
    for (int i = 0; i < 4; i++) {
        const s32 x = static_cast<s32>(Lane8(a, i)), y = static_cast<s32>(Lane8(b, i));
        const s32 sx = static_cast<std::int8_t>(x), sy = static_cast<std::int8_t>(y);
        s32 r = 0;
        bool ge = false;
        switch (op) {
        case Op::Uadd8: r = x + y; ge = r >= 0x100; break;
        case Op::Usub8: r = x - y; ge = r >= 0; break;
        case Op::Sadd8: r = sx + sy; ge = r >= 0; break;
        case Op::Ssub8: r = sx - sy; ge = r >= 0; break;
        case Op::Uqadd8: r = x + y > 255 ? 255 : x + y; break;
        case Op::Uqsub8: r = x - y < 0 ? 0 : x - y; break;
        case Op::Uhadd8: r = (x + y) >> 1; break;
        case Op::Uhsub8: r = (x - y) >> 1; break; // arithmetic: floor
        default: break;
        }
        d |= (static_cast<u32>(r) & 0xff) << (8 * i);
        if (ge)
            cpsr |= 1u << (16 + i);
    }
    return {d, cpsr};
}
Out RefHalf(u32 a, u32 b, u32 cpsr, Op op) {
    u32 d = 0;
    cpsr &= ~0x000f0000u;
    for (int i = 0; i < 2; i++) {
        const s32 x = static_cast<s32>(Lane16(a, i)), y = static_cast<s32>(Lane16(b, i));
        const s32 r = op == Op::Uadd16 ? x + y : x - y;
        const bool ge = op == Op::Uadd16 ? r >= 0x10000 : r >= 0;
        d |= (static_cast<u32>(r) & 0xffff) << (16 * i);
        if (ge)
            cpsr |= 3u << (16 + 2 * i);
    }
    return {d, cpsr};
}
u32 RefSel(u32 a, u32 b, u32 cpsr) {
    u32 d = 0;
    for (int i = 0; i < 4; i++)
        d |= ((cpsr >> (16 + i)) & 1 ? Lane8(a, i) : Lane8(b, i)) << (8 * i);
    return d;
}
u32 Ror(u32 v, u32 n) {
    return n ? (v >> n) | (v << (32 - n)) : v;
}
u32 RefUxtab16(u32 a, u32 b, u32 rot, bool add) {
    const u32 t = Ror(b, rot) & 0x00ff00ffu;
    if (!add)
        return t;
    return ((Lane16(a, 0) + (t & 0xff)) & 0xffff) | (((Lane16(a, 1) + (t >> 16)) & 0xffff) << 16);
}
u32 RefPkhbt(u32 a, u32 b, u32 imm) {
    return (a & 0xffff) | ((b << imm) & 0xffff0000u);
}
u32 RefPkhtb(u32 a, u32 b, u32 imm) {
    const u32 sh = imm ? imm : 32;
    const s32 v = sh == 32 ? (static_cast<s32>(b) < 0 ? -1 : 0) : static_cast<s32>(b) >> sh;
    return (static_cast<u32>(v) & 0xffff) | (a & 0xffff0000u);
}

/// The SWAR form of a lane op (result, CPSR)
Out Swar(Op op, u32 a, u32 b, u32 cpsr) {
    switch (op) {
    case Op::Uadd8: return Uadd8(a, b, cpsr);
    case Op::Sadd8: return Uadd8(a, b, cpsr, true);
    case Op::Usub8: return Usub8(a, b, cpsr);
    case Op::Ssub8: return Usub8(a, b, cpsr, true);
    case Op::Uqadd8: return {Uqadd8(a, b), cpsr};
    case Op::Uqsub8: return {Uqsub8(a, b), cpsr};
    case Op::Uhadd8: return {Uhadd8(a, b), cpsr};
    case Op::Uhsub8: return {Uhsub8(a, b), cpsr};
    case Op::Uadd16: return Uadd16(a, b, cpsr);
    case Op::Usub16: return Usub16(a, b, cpsr);
    default: return {0, 0};
    }
}
bool SetsGe(Op op) {
    return op == Op::Uadd8 || op == Op::Sadd8 || op == Op::Usub8 || op == Op::Ssub8 || op == Op::Uadd16 ||
           op == Op::Usub16;
}
Out Ref(Op op, u32 a, u32 b, u32 cpsr) {
    const bool half = op == Op::Uadd16 || op == Op::Usub16;
    const Out r = half ? RefHalf(a, b, cpsr, op) : RefByte(a, b, cpsr, op);
    return SetsGe(op) ? r : Out{r.d, cpsr};
}

constexpr Op LaneOps[] = {Op::Uadd8, Op::Sadd8, Op::Usub8, Op::Ssub8, Op::Uqadd8, Op::Uqsub8,
                          Op::Uhadd8, Op::Uhsub8, Op::Uadd16, Op::Usub16};
const char* Name(Op op) {
    static const char* const n[] = {"none", "uadd8", "sadd8", "usub8", "ssub8", "uqadd8", "uqsub8", "uhadd8",
                                    "uhsub8", "uadd16", "usub16", "sel", "pkhbt", "pkhtb", "uxtb16", "uxtab16"};
    return n[static_cast<int>(op)];
}

} // namespace

TEST_CASE("jitmedia: rotate / mask helpers are the PowerPC forms", "[jitmedia]") {
    CHECK(PpcMask(0, 31) == 0xffffffffu);
    CHECK(PpcMask(16, 31) == 0x0000ffffu);
    CHECK(PpcMask(0, 15) == 0xffff0000u);
    CHECK(PpcMask(8, 15) == 0x00ff0000u);
    CHECK(PpcMask(24, 31) == 0x000000ffu);
    CHECK(PpcMask(15, 15) == 0x00010000u);
    CHECK(PpcMask(30, 1) == 0xc0000003u); // wrap
    CHECK(Rlwinm(0x12345678u, 8, 0, 31) == 0x34567812u);
    CHECK(Rlwimi(0xffffffffu, 0, 0, 8, 15) == 0xff00ffffu);
    // every GE position alone, both directions
    for (u32 i = 0; i < 4; i++) {
        CHECK(GeWriteBytes(0, 0x80u << (8 * i), false) == 1u << (16 + i));
        CHECK(GeWriteBytes(0xffffffffu, ~(0x80u << (8 * i)), false) == ~(1u << (16 + i)));
        CHECK(Sel(0xffffffffu, 0, 1u << (16 + i)) == 0xffu << (8 * i));
    }
    CHECK(GeWriteHalves(0, 0x10000u, 0, false) == 0x00030000u);
    CHECK(GeWriteHalves(0, 0, 0x10000u, false) == 0x000c0000u);
}

TEST_CASE("jitmedia: lane ops, every lane pair in every position", "[jitmedia]") {
    Rng rng{12345};
    std::uint64_t checks = 0;
    for (const Op op : LaneOps) {
        const bool half = op == Op::Uadd16 || op == Op::Usub16;
        u32 bad = 0;
        for (int pos = 0; pos < (half ? 2 : 4); pos++) {
            for (u32 x = 0; x < 256; x++) {
                for (u32 y = 0; y < 256; y++) {
                    u32 a = rng.Next(), b = rng.Next();
                    const u32 cpsr = rng.Next();
                    if (half) {
                        // 16-bit lanes: x, y spread over the half (low byte, high byte, both)
                        const u32 xv = (x << 8) | (y & 0x0f) | ((x & 1) ? 0xff : 0);
                        const u32 yv = (y << 8) | (x & 0xf0) | ((y & 2) ? 0xff : 0);
                        a = (a & ~(0xffffu << (16 * pos))) | ((xv & 0xffff) << (16 * pos));
                        b = (b & ~(0xffffu << (16 * pos))) | ((yv & 0xffff) << (16 * pos));
                    } else {
                        a = (a & ~(0xffu << (8 * pos))) | (x << (8 * pos));
                        b = (b & ~(0xffu << (8 * pos))) | (y << (8 * pos));
                    }
                    const Out s = Swar(op, a, b, cpsr), r = Ref(op, a, b, cpsr);
                    if ((s.d != r.d || s.cpsr != r.cpsr) && bad++ < 4)
                        std::printf("%s a=%08x b=%08x cpsr=%08x: swar %08x/%08x ref %08x/%08x\n", Name(op), a, b,
                                    cpsr, s.d, s.cpsr, r.d, r.cpsr);
                    checks++;
                }
            }
        }
        // edge words: every lane from {00, 01, 7f, 80, 81, fe, ff}
        static constexpr u32 edge[] = {0x00, 0x01, 0x7f, 0x80, 0x81, 0xfe, 0xff};
        for (int k = 0; k < 20000; k++) {
            u32 a = 0, b = 0;
            for (int i = 0; i < 4; i++) {
                a |= edge[rng.Next() % 7] << (8 * i);
                b |= edge[rng.Next() % 7] << (8 * i);
            }
            const u32 cpsr = rng.Next();
            const Out s = Swar(op, a, b, cpsr), r = Ref(op, a, b, cpsr);
            if ((s.d != r.d || s.cpsr != r.cpsr) && bad++ < 4)
                std::printf("%s edge a=%08x b=%08x: swar %08x/%08x ref %08x/%08x\n", Name(op), a, b, s.d, s.cpsr,
                            r.d, r.cpsr);
            checks++;
        }
        INFO(Name(op));
        CHECK(bad == 0);
    }
    std::printf("jitmedia lane ops: %llu checks\n", static_cast<unsigned long long>(checks));
}

TEST_CASE("jitmedia: sel, every GE pattern", "[jitmedia]") {
    Rng rng{777};
    u32 bad = 0;
    for (u32 k = 0; k < 200000; k++) {
        const u32 a = rng.Next(), b = rng.Next(), cpsr = rng.Next();
        bad += Sel(a, b, cpsr) != RefSel(a, b, cpsr);
    }
    for (u32 ge = 0; ge < 16; ge++)
        bad += Sel(0x11223344u, 0xaabbccddu, ge << 16) != RefSel(0x11223344u, 0xaabbccddu, ge << 16);
    CHECK(bad == 0);
}

TEST_CASE("jitmedia: uxtb16 / uxtab16 / pkhbt / pkhtb, every rotate and shift", "[jitmedia]") {
    Rng rng{4242};
    u32 bad = 0;
    for (u32 k = 0; k < 50000; k++) {
        const u32 a = rng.Next(), b = (k & 7) == 0 ? 0x80008000u ^ rng.Next() % 3 : rng.Next();
        for (u32 rot = 0; rot < 32; rot += 8) {
            bad += Uxtb16(b, rot) != RefUxtab16(a, b, rot, false);
            bad += Uxtb16InPlace(b, rot) != RefUxtab16(a, b, rot, false);
            bad += Uxtab16(a, b, rot) != RefUxtab16(a, b, rot, true);
        }
        for (u32 imm = 0; imm < 32; imm++) {
            bad += Pkhbt(a, b, imm) != RefPkhbt(a, b, imm);
            bad += PkhbtInPlace(a, b, imm) != RefPkhbt(a, b, imm);
            bad += Pkhtb(a, b, imm) != RefPkhtb(a, b, imm);
            bad += PkhtbInPlace(a, b, imm) != RefPkhtb(a, b, imm);
        }
    }
    CHECK(bad == 0);
}

TEST_CASE("jitmedia: decoder (FE deblock words, forms that hand back)", "[jitmedia]") {
    CHECK(Decode(0xe666aff2) == Op::Uqsub8); // uqsub8 sl, r6, r2
    CHECK(Decode(0xe6816fb6) == Op::Sel);    // sel r6, r1, r6
    CHECK(Decode(0xe6cf1073) == Op::Uxtb16); // uxtb16 r1, r3
    CHECK(Decode(0xe6cf3473) == Op::Uxtb16); // uxtb16 r3, r3, ror #8
    CHECK(Decode(0xe672cf93) == Op::Uhadd8); // uhadd8 ip, r2, r3
    CHECK(Decode(0xe65aaf9b) == Op::Uadd8);  // uadd8 sl, sl, fp
    CHECK(Decode(0xe65aaff9) == Op::Usub8);  // usub8 sl, sl, r9
    CHECK(Decode(0xe686a813) == Op::Pkhbt);  // pkhbt sl, r6, r3, lsl #16
    CHECK(Decode(0xe6833856) == Op::Pkhtb);  // pkhtb r3, r3, r6, asr #16
    CHECK(Decode(0xe66c5f9b) == Op::Uqadd8); // uqadd8 r5, ip, fp
    CHECK(Decode(0xe61aaff2) == Op::Ssub8);  // ssub8 sl, sl, r2
    CHECK(Decode(0xe6110f92) == Op::Sadd8);
    CHECK(Decode(0xe6710ff2) == Op::Uhsub8);
    CHECK(Decode(0xe6510f12) == Op::Uadd16);
    CHECK(Decode(0xe6510f72) == Op::Usub16);
    CHECK(Decode(0xe6c21073) == Op::Uxtab16);
    // hand back: PC operands, SBO fields, other media forms
    CHECK(Decode(0xe65faf9b) == Op::None);  // uadd8 with Rn = PC
    CHECK(Decode(0xe65aff9b) == Op::None);  // Rd = PC
    CHECK(Decode(0xe65aaf9f) == Op::None);  // Rm = PC
    CHECK(Decode(0xe65aa09b) == Op::None);  // bits 11:8 = 0000
    CHECK(Decode(0xe6cf1173) == Op::None);  // uxtb16 bits 9:8 != 00
    CHECK(Decode(0xe6cff073) == Op::None);  // uxtb16 Rd = PC
    CHECK(Decode(0xe6620f12) == Op::None);  // uqadd16 (not lowered)
    CHECK(Decode(0xe780f312) == Op::None);  // usad8
    CHECK(Decode(0xe68f1073) == Op::None);  // sxtb16
    CHECK(Decode(0xe6ef1073) == Op::None);  // uxtb
    CHECK(Decode(0xe6210f92) == Op::None);  // qadd8
}
