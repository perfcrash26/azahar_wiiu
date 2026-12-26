// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// ARM -> PowerPC JIT (jit_ppc) differential test: the same guest code runs from the same state in
// dyncom alone (the oracle: the battery hashes are pinned to it) and with the JIT, and the
// registers, flags, T bit, PC and the data pages must come out identical. Builds and runs only on
// a 32-bit PowerPC host (big-endian Linux under qemu-ppc: the citra-ppcref image), where the JIT's
// code can run. Case sets:
//   arm-alu / arm-mem       random ARM blocks (data processing, conditions, multiplies, loads/stores)
//   arm-dual                LDRD / STRD in every addressing mode, with loads / stores / ALU (jitdual)
//   thumb-alu / thumb-mem   random Thumb blocks (every 16-bit format but branches and SWI)
//   thumb-flow              Bcc x 14 conditions x 16 NZCV, B, BL, BLX to ARM and back, BX, POP {pc},
//                           ARM -> Thumb interworking, literal loads and ADD Rd, PC at both alignments
//   vfp-dbl                 VMUL/VNMUL.F64, VCVT F32<->F64 and single VMUL/VADD over edge values
//                           (zero, denormal, inf/NaN, under/overflow, FLT_MIN/MAX) and FPSCR modes;
//                           (vfprelaxed=0); VFP registers and FPSCR are compared in every group
//   vfp-edge                directed: values rounding up to FLT_MIN / DBL_MIN under FZ, overflow
//   vfp-mov                 VMOV Rt, Rt2 <-> Dm / Sm, Sm+1 and Rt <-> Sn among VFP and ALU ops (jitvmovrr)
//   svc-tick                SVC 0x28 (GetSystemTick) among ALU ops, some conditional, from timer bases
//                           around 2^32: r0 / r1, the timer and the returned count compared (jitsvc)
//   guest hooks             a hooked PC reached mid-block / by fallthrough, by a branch and by a call:
//                           the hook runs once per arrival in both engines; a replacing hook equals
//                           the guest code it replaces; an empty table emits the same JIT code;
//                           a hook that ends the slice (waitskip) at its n-th arrival: both engines
//                           stop at the hooked PC with the same registers, the whole budget counted
// Each block loops (it ends with a branch back) so the JIT compiles it after its threshold and
// runs it for the remaining iterations; instruction budgets are uneven so regions also meet a
// short budget. A group fails if the JIT ran none of its code.

#include <catch2/catch_test_macros.hpp>
#include "core/arm/dyncom/jit_ppc/arm_jit.h"

#if defined(CITRA_JIT_PPC32)

#include <algorithm>
#include <array>
#include <cstdio>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include "common/feature_keys.h"
#include "core/arm/dyncom/arm_dyncom_interpreter.h"
#include "core/arm/dyncom/arm_dyncom_trans.h"
#include "core/arm/dyncom/guest_hooks.h"
#include "core/arm/skyeye_common/armstate.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/memory.h"

namespace {

class Keys final : public Common::FeatureKeys {
public:
    explicit Keys(std::map<std::string, std::string> m_) : m(std::move(m_)) {}
    std::string Get(const char* key, const char* def) const override {
        const auto it = m.find(key);
        return it == m.end() ? def : it->second;
    }

private:
    std::map<std::string, std::string> m;
};

constexpr VAddr CodeBase = 0x00100000, DataBase = 0x00200000;
constexpr u32 CodeSize = 0x4000, DataSize = 0x4000;
constexpr u32 DataMid = DataBase + 0x2000; // bases and SP point here (blocks move them a little)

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
    bool Coin() {
        return Next() & 1;
    }
};

/// The guest state a case starts from and the one it is compared by
struct State {
    std::array<u32, 16> reg{};
    u32 nzcv = 0; // bits 31-28
    u32 ge = 0;   // CPSR GE3..0, bits 19-16 (in and compared; jitmedia)
    bool thumb = false;
    std::vector<u8> data;
    std::array<u32, 64> ext{}; // VFP registers (S0-S63 / D0-D31 as dyncom keeps them)
    u32 fpscr = 0;
    u64 tick_base = 0; // in: the timer's start (SVC 0x28 reads it)
    u64 ticks = 0;     // out: the timer after the run
    u32 ran = 0;       // out: what InterpreterMainLoop returned (instructions since the last SWI)
};

struct Program {
    std::vector<std::pair<VAddr, u32>> words; // (address, value): 4-byte ARM words / literals
    std::vector<std::pair<VAddr, u16>> halves; // Thumb instructions
    VAddr entry = CodeBase;
    bool thumb = false;
    u64 instrs = 0; // instructions to run
};

class Harness {
public:
    Harness() {
        memory.MapMemoryRegion(*table, CodeBase, CodeSize, memory.GetFCRAMRef(0));
        memory.MapMemoryRegion(*table, DataBase, DataSize, memory.GetFCRAMRef(CodeSize));
        memory.SetCurrentPageTable(table);
        jit = std::make_unique<ArmJitPPC::Jit>(jit_cpu);
        jit_cpu.jit = jit.get();
        // SVC 0x28 charges and reads a timer per engine (no cores here)
        g_svc_timer_hook = [](ARMul_State* cpu) -> void* { return TimerOf(cpu); };
    }

    static Core::Timing::Timer* TimerOf(ARMul_State* cpu);

    /// Runs the program in both engines; empty when they agree, else what differs
    std::string Diff(const Program& p, const State& in) {
        const State a = Run(ref_cpu, p, in);
        const u64 before = ArmJitPPC::g_stats.instrs;
        const State b = Run(jit_cpu, p, in);
        jit_instrs += ArmJitPPC::g_stats.instrs - before;
        std::string out;
        char buf[96];
        for (u32 r = 0; r < 16; r++)
            if (a.reg[r] != b.reg[r]) {
                std::snprintf(buf, sizeof(buf), " r%u %08x/%08x", r, a.reg[r], b.reg[r]);
                out += buf;
            }
        if (a.nzcv != b.nzcv) {
            std::snprintf(buf, sizeof(buf), " nzcv %x/%x", a.nzcv >> 28, b.nzcv >> 28);
            out += buf;
        }
        if (a.ge != b.ge) {
            std::snprintf(buf, sizeof(buf), " ge %x/%x", a.ge >> 16, b.ge >> 16);
            out += buf;
        }
        if (a.thumb != b.thumb)
            out += a.thumb ? " T 1/0" : " T 0/1";
        for (u32 i = 0; i < 64; i++)
            if (a.ext[i] != b.ext[i]) {
                std::snprintf(buf, sizeof(buf), " s%u %08x/%08x", i, a.ext[i], b.ext[i]);
                out += buf;
            }
        if (a.fpscr != b.fpscr) {
            std::snprintf(buf, sizeof(buf), " fpscr %08x/%08x", a.fpscr, b.fpscr);
            out += buf;
        }
        if (a.ticks != b.ticks || a.ran != b.ran) {
            std::snprintf(buf, sizeof(buf), " ticks %llx+%u/%llx+%u",
                          static_cast<unsigned long long>(a.ticks), a.ran,
                          static_cast<unsigned long long>(b.ticks), b.ran);
            out += buf;
        }
        for (u32 i = 0; i < DataSize; i++)
            if (a.data[i] != b.data[i]) {
                std::snprintf(buf, sizeof(buf), " data[%x] %02x/%02x", i, a.data[i], b.data[i]);
                out += buf;
                break;
            }
        return out;
    }

    /// One engine alone (jit: the JIT one), for cases that compare more than the two engines
    State RunOne(bool on_jit, const Program& p, const State& in) {
        return Run(on_jit ? jit_cpu : ref_cpu, p, in);
    }
    /// The JIT code area emitted since the last flush
    std::vector<u32> JitCode() const {
        return {jit->CodeBegin(), jit->CodeEnd()};
    }

    u64 jit_instrs = 0;
    u32 EntryState(u32 key) const {
        return jit->PeekState(key);
    }
    u32 EntryStop(u32 key) const {
        return jit->SlotStop(key);
    }

private:
    State Run(ARMul_State& cpu, const Program& p, const State& in) {
        // a new translation generation: dyncom's block cache and the JIT's regions are dropped
        // at the next DISPATCH (the code under test changed)
        ResetTranslationBuffer();
        if (&cpu == &jit_cpu)
            jit->Clear(); // and the slot marks: every case starts cold
        for (const auto& [a, v] : p.words)
            memory.Write32(a, v);
        for (const auto& [a, v] : p.halves)
            memory.Write16(a, v);
        for (u32 i = 0; i < DataSize; i++)
            memory.Write8(DataBase + i, in.data[i]);
        cpu.Reg = in.reg;
        cpu.Reg[15] = p.entry;
        cpu.ExtReg = in.ext;
        cpu.VFP[VFP_FPSCR] = in.fpscr;
        // user mode, IRQs masked (DISPATCH stops on a pending IRQ otherwise), flags and T
        cpu.Cpsr = 0x10 | 0x80 | (in.nzcv & 0xf0000000u) | (in.ge & 0x000f0000u) | (p.thumb ? 0x20 : 0);
        cpu.TFlag = p.thumb;
        cpu.NumInstrsToExecute = p.instrs;
        auto& timer = &cpu == &jit_cpu ? jit_timer : ref_timer;
        timer = std::make_unique<Core::Timing::Timer>(static_cast<s64>(in.tick_base));
        const u32 ran = InterpreterMainLoop(&cpu);
        State out;
        out.ticks = timer->GetTicks();
        out.ran = ran;
        out.reg = cpu.Reg;
        out.nzcv = cpu.Cpsr & 0xf0000000u;
        out.ge = cpu.Cpsr & 0x000f0000u;
        out.thumb = (cpu.Cpsr >> 5) & 1;
        out.ext = cpu.ExtReg;
        out.fpscr = cpu.VFP[VFP_FPSCR];
        out.data.resize(DataSize);
        for (u32 i = 0; i < DataSize; i++)
            out.data[i] = memory.Read8(DataBase + i);
        return out;
    }

    Core::System system;
    Memory::MemorySystem memory{system};
    std::shared_ptr<Memory::PageTable> table = std::make_shared<Memory::PageTable>();
    ARMul_State ref_cpu{system, memory, USER32MODE};
    ARMul_State jit_cpu{system, memory, USER32MODE};
    std::unique_ptr<ArmJitPPC::Jit> jit;
    std::unique_ptr<Core::Timing::Timer> ref_timer, jit_timer;
};

Harness& TheHarness() {
    static Harness* h = new Harness; // one JIT for the run (its code slice is never returned); never destroyed
    return *h;
}

Core::Timing::Timer* Harness::TimerOf(ARMul_State* cpu) {
    Harness& h = TheHarness();
    return cpu == &h.jit_cpu ? h.jit_timer.get() : h.ref_timer.get();
}

void ApplyConfig(const std::map<std::string, std::string>& keys) {
    ArmJitPPC::ApplyKeys(Keys(keys));
}

State RandomState(Rng& rng, bool thumb, bool memory_case) {
    State s;
    for (u32 r = 0; r < 15; r++) {
        const u32 pick = rng.Below(8);
        s.reg[r] = pick == 0 ? 0 : pick == 1 ? 0xffffffffu : pick == 2 ? 0x80000000u
                 : pick == 3 ? 0x7fffffffu : pick == 4 ? rng.Below(64) : rng.Next();
    }
    if (memory_case) {
        // r0, r1: small aligned offsets; r4-r7 and SP: bases in the data pages
        s.reg[0] = rng.Below(16) * 4;
        s.reg[1] = rng.Below(16) * 4;
        for (u32 r = 4; r < 8; r++)
            s.reg[r] = DataMid - 0x400 + rng.Below(0x200) * 4;
        s.reg[13] = DataMid + 0x800;
    }
    s.nzcv = rng.Next() & 0xf0000000u;
    s.thumb = thumb;
    s.data.resize(DataSize);
    for (auto& b : s.data)
        b = static_cast<u8>(rng.Next());
    return s;
}

// --- Thumb encodings -----------------------------------------------------------------------

u16 ThumbB(VAddr at, VAddr target) {
    const u32 imm = (target - (at + 4)) >> 1;
    return static_cast<u16>(0xe000 | (imm & 0x7ff));
}

/// A random Thumb instruction that neither branches nor touches memory (any of r0-r12, r14)
u16 ThumbAlu(Rng& rng) {
    const u32 rd = rng.Below(8), rs = rng.Below(8), rn = rng.Below(8);
    switch (rng.Below(9)) {
    case 0: // LSL / LSR / ASR #imm
        return static_cast<u16>((rng.Below(3) << 11) | (rng.Below(32) << 6) | (rs << 3) | rd);
    case 1: // ADD / SUB register or imm3
        return static_cast<u16>(0x1800 | (rng.Below(4) << 9) | (rn << 6) | (rs << 3) | rd);
    case 2: // MOV / CMP / ADD / SUB #imm8
        return static_cast<u16>(0x2000 | (rng.Below(4) << 11) | (rd << 8) | rng.Below(256));
    case 3:
    case 4: // ALU ops (incl. register shifts, ADC, SBC, MUL)
        return static_cast<u16>(0x4000 | (rng.Below(16) << 6) | (rs << 3) | rd);
    case 5: { // high-register ADD / CMP / MOV (no PC, no SP)
        static constexpr u32 regs[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14};
        const u32 hd = regs[rng.Below(14)], hs = regs[rng.Below(14)];
        return static_cast<u16>(0x4400 | (rng.Below(3) << 8) | ((hd & 8) << 4) | (hs << 3) | (hd & 7));
    }
    case 6: // SXTH SXTB UXTH UXTB
        return static_cast<u16>(0xb200 | (rng.Below(4) << 6) | (rs << 3) | rd);
    case 7: { // REV REV16 REVSH
        static constexpr u32 ops[] = {0, 1, 3};
        return static_cast<u16>(0xba00 | (ops[rng.Below(3)] << 6) | (rs << 3) | rd);
    }
    default: // ADD Rd, SP / PC, #imm8
        return static_cast<u16>((rng.Coin() ? 0xa800 : 0xa000) | (rd << 8) | rng.Below(256));
    }
}

/// A random Thumb load/store: bases r4-r7 / SP, offsets r0-r1, loaded values into r2-r3
u16 ThumbMem(Rng& rng) {
    const u32 rb = 4 + rng.Below(4), ro = rng.Below(2), rt = 2 + rng.Below(2);
    switch (rng.Below(8)) {
    case 0: { // register offset: STR STRH STRB LDRSB LDR LDRH LDRB LDRSH
        const u32 op = rng.Below(8);
        const u32 rd = op < 3 ? rng.Below(4) : rt;
        return static_cast<u16>(0x5000 | (op << 9) | (ro << 6) | (rb << 3) | rd);
    }
    case 1:
    case 2: { // STR LDR STRB LDRB #imm5
        const u32 op = rng.Below(4);
        const u32 rd = (op & 1) ? rt : rng.Below(4);
        return static_cast<u16>(0x6000 | (op << 11) | (rng.Below(32) << 6) | (rb << 3) | rd);
    }
    case 3: { // STRH LDRH #imm5
        const bool load = rng.Coin();
        return static_cast<u16>(0x8000 | (load << 11) | (rng.Below(32) << 6) | (rb << 3) |
                                (load ? rt : rng.Below(4)));
    }
    case 4: { // STR LDR [SP, #imm8]
        const bool load = rng.Coin();
        return static_cast<u16>(0x9000 | (load << 11) | ((load ? rt : rng.Below(4)) << 8) |
                                rng.Below(256));
    }
    case 5: // LDR Rd, [PC, #imm8] (a literal in the code pages)
        return static_cast<u16>(0x4800 | (rt << 8) | rng.Below(256));
    case 6: { // PUSH {list, lr?} / POP {r2, r3}
        if (rng.Coin())
            return static_cast<u16>(0xb400 | (rng.Coin() << 8) | (rng.Below(255) + 1));
        return static_cast<u16>(0xbc00 | ((rng.Below(3) + 1) << 2));
    }
    default: { // STMIA rb!, {r0-r3} / LDMIA rb!, {r2, r3}
        if (rng.Coin())
            return static_cast<u16>(0xc000 | (rb << 8) | (rng.Below(15) + 1));
        return static_cast<u16>(0xc800 | (rb << 8) | ((rng.Below(3) + 1) << 2));
    }
    }
}

/// count random instructions from gen, then B back to the start; runs `loops` times plus a
/// random part of one more
Program ThumbLoop(Rng& rng, u32 count, const std::function<u16(Rng&)>& gen, u32 loops) {
    Program p;
    p.thumb = true;
    p.entry = CodeBase + 2 * rng.Below(2); // both word alignments
    VAddr at = p.entry;
    for (u32 i = 0; i < count; i++, at += 2)
        p.halves.emplace_back(at, gen(rng));
    p.halves.emplace_back(at, ThumbB(at, p.entry));
    p.instrs = static_cast<u64>(count + 1) * loops + rng.Below(count + 1);
    return p;
}

// --- ARM encodings --------------------------------------------------------------------------

u32 ArmB(VAddr at, VAddr target, u32 cond = 0xe) {
    return (cond << 28) | 0x0a000000 | (((target - (at + 8)) >> 2) & 0xffffff);
}

/// A random ARM data-processing or multiply instruction (r0-r12, r14; any condition). rd >= 0:
/// that destination, data processing only
u32 ArmAlu(Rng& rng, bool multiply = true, int rd = -1) {
    static constexpr u32 regs[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14};
    const auto reg = [&] { return regs[rng.Below(14)]; };
    const u32 cond = rng.Below(4) == 0 ? rng.Below(15) : 0xe;
    if (multiply && rd < 0 && rng.Below(8) == 0) { // MUL / MLA (S)
        return (cond << 28) | (rng.Coin() << 21) | (rng.Coin() << 20) | (reg() << 16) |
               (reg() << 12) | (reg() << 8) | 0x90 | reg();
    }
    const u32 op = rng.Below(16), s = (op >= 8 && op <= 11) ? 1 : rng.Coin();
    u32 operand;
    if (rng.Coin())
        operand = (1u << 25) | (rng.Below(16) << 8) | rng.Below(256); // rotated immediate
    else if (rng.Below(4))
        operand = (rng.Below(32) << 7) | (rng.Below(4) << 5) | reg(); // shift by immediate
    else
        operand = (reg() << 8) | (rng.Below(4) << 5) | 0x10 | reg(); // shift by register
    const u32 dst = rd >= 0 ? static_cast<u32>(rd) : reg();
    return (cond << 28) | (op << 21) | (s << 20) | (reg() << 16) | (dst << 12) | operand;
}

/// A random ARM LDR / STR / LDRB / STRB with an immediate offset from r4-r7 (values r0-r3)
u32 ArmMem(Rng& rng) {
    const bool load = rng.Coin(), byte = rng.Coin();
    const u32 rd = load ? 2 + rng.Below(2) : rng.Below(4);
    const u32 imm = byte ? rng.Below(256) : rng.Below(64) * 4;
    return 0xe5000000 | (rng.Coin() << 23) | (byte << 22) | (load << 20) | ((4 + rng.Below(4)) << 16) |
           (rd << 12) | imm;
}

/// A random LDRD / STRD from r4-r7 (immediate up to 255 or + / - r1, pre / post / writeback, aligned
/// or not); pairs r2-r3, r8-r9, r10-r11 (loads) and r0-r1, r12-r13 too (stores), now and then an odd
/// Rd or a writeback into the pair (dyncom's forms the JIT hands back)
u32 ArmDual(Rng& rng) {
    const bool store = rng.Coin(), p = rng.Below(3) != 0, u = rng.Coin(), imm = rng.Below(4) != 0;
    const bool w = p && rng.Below(3) == 0;
    const u32 rn = 4 + rng.Below(4);
    static constexpr u32 load_pairs[] = {2, 8, 10}, store_pairs[] = {0, 2, 8, 10, 12};
    u32 rd = store ? store_pairs[rng.Below(5)] : load_pairs[rng.Below(3)];
    if (rng.Below(12) == 0) // an odd Rd (r9 / r11: no base in the pair); stores: the pair holds the base
        rd = store && rng.Coin() ? (rn & ~1u) : rng.Coin() ? 9 : 11;
    const u32 off = rng.Below(4) == 0 ? rng.Below(256) : rng.Below(32) * 8;
    const u32 low = imm ? (((off >> 4) << 8) | (off & 0xf)) : 1;
    return 0xe0000000 | (p << 24) | (u << 23) | (imm << 22) | (w << 21) | (rn << 16) | (rd << 12) |
           (store ? 0xf0 : 0xd0) | low;
}

Program ArmLoop(Rng& rng, u32 count, const std::function<u32(Rng&)>& gen, u32 loops) {
    Program p;
    VAddr at = p.entry;
    for (u32 i = 0; i < count; i++, at += 4)
        p.words.emplace_back(at, gen(rng));
    p.words.emplace_back(at, ArmB(at, p.entry));
    p.instrs = static_cast<u64>(count + 1) * loops + rng.Below(count + 1);
    return p;
}

// --- running groups -------------------------------------------------------------------------

struct Group {
    const char* name;
    u32 cases;
    std::function<std::pair<Program, State>(Rng&, u32 index)> make;
};

/// Runs a group under a key set; returns the number of mismatching cases (printed). expect_jit:
/// the JIT must have run some of the group's code
u32 RunGroup(const Group& g, const std::map<std::string, std::string>& keys, u32 seed,
             bool expect_jit = true) {
    ApplyConfig(keys);
    Harness& h = TheHarness();
    h.jit_instrs = 0;
    const u64 thumb_regions = ArmJitPPC::g_stats.thumb_compiled;
    const u64 compiled0 = ArmJitPPC::g_stats.compiled, failed0 = ArmJitPPC::g_stats.failed;
    u32 last_key = 0;
    u32 bad = 0;
    for (u32 c = 0; c < g.cases; c++) {
        Rng rng{seed * 7919u + c * 104729u + 1};
        const auto [p, in] = g.make(rng, c);
        last_key = p.entry | p.thumb;
        const std::string d = h.Diff(p, in);
        if (!d.empty() && bad++ < 20) {
            std::printf("DIFF %s case %u (seed %u):%s\n  code:", g.name, c, seed, d.c_str());
            for (const auto& [a, v] : p.halves)
                std::printf(" %04x", v);
            for (const auto& [a, v] : p.words)
                std::printf(" %08x", v);
            std::printf("\n");
        }
    }
    std::string config;
    for (const auto& [k, v] : keys)
        config += " " + k + "=" + v;
    std::printf("GROUP %-11s%s: %u cases, %u differ; JIT ran %llu instrs, %llu Thumb regions "
                "(compiled %llu failed %llu; last entry %08x state %u stop %x)\n", g.name,
                config.c_str(), g.cases, bad, static_cast<unsigned long long>(h.jit_instrs),
                static_cast<unsigned long long>(ArmJitPPC::g_stats.thumb_compiled - thumb_regions),
                static_cast<unsigned long long>(ArmJitPPC::g_stats.compiled - compiled0),
                static_cast<unsigned long long>(ArmJitPPC::g_stats.failed - failed0), last_key,
                h.EntryState(last_key), h.EntryStop(last_key));
    std::fflush(stdout);
    if (expect_jit)
        CHECK(h.jit_instrs > 0); // the group really ran JIT code
    return bad;
}

const Group arm_alu{"arm-alu", 400, [](Rng& rng, u32) {
                        return std::make_pair(ArmLoop(rng, 1 + rng.Below(40), [](Rng& r) { return ArmAlu(r); }, 12),
                                              RandomState(rng, false, false));
                    }};
const Group arm_mem{"arm-mem", 300, [](Rng& rng, u32) {
                        return std::make_pair(
                            ArmLoop(rng, 1 + rng.Below(24),
                                    [](Rng& r) { return r.Coin() ? ArmMem(r) : ArmAlu(r, false, 0); }, 12),
                            RandomState(rng, false, true));
                    }};
const Group arm_dual{"arm-dual", 500, [](Rng& rng, u32) {
                         return std::make_pair(
                             ArmLoop(rng, 1 + rng.Below(16),
                                     [](Rng& r) {
                                         const u32 k = r.Below(4);
                                         return k < 2 ? ArmDual(r) : k == 2 ? ArmMem(r) : ArmAlu(r, false, 0);
                                     },
                                     12),
                             RandomState(rng, false, true));
                     }};
const Group thumb_alu{"thumb-alu", 600, [](Rng& rng, u32) {
                          return std::make_pair(ThumbLoop(rng, 1 + rng.Below(40), ThumbAlu, 12),
                                                RandomState(rng, true, false));
                      }};
const Group thumb_mem{"thumb-mem", 600, [](Rng& rng, u32) {
                          return std::make_pair(ThumbLoop(rng, 1 + rng.Below(24), ThumbMem, 12),
                                                RandomState(rng, true, true));
                      }};

// --- Thumb control flow ---------------------------------------------------------------------

/// B<cond> over a flagless ADD r0, r10, then ADD r2, r11, B back: every condition x NZCV
std::pair<Program, State> CondCase(u32 index) {
    const u32 cond = index % 14, nzcv = (index / 14) % 16;
    Program p;
    p.thumb = true;
    const VAddr s = CodeBase;
    p.halves = {{s, static_cast<u16>(0xd000 | (cond << 8) | 0)}, // B<cond> +0 -> s + 4
                {s + 2, 0x4450},                                  // ADD r0, r10 (no flags)
                {s + 4, 0x445a},                                  // ADD r2, r11
                {s + 6, ThumbB(s + 6, s)}};
    p.instrs = 4 * 12 + index % 4;
    Rng rng{index + 11};
    State st = RandomState(rng, true, false);
    st.nzcv = nzcv << 28;
    return {p, st};
}

/// Hand-written control-flow programs (index picks one; the state is random)
std::pair<Program, State> FlowCase(u32 index) {
    Rng rng{index * 31u + 5};
    Program p;
    p.thumb = true;
    const VAddr s = CodeBase + 2 * (index & 1); // both alignments
    const VAddr sub = CodeBase + 0x200, arm_sub = CodeBase + 0x400;
    // BL / BLX prefix and suffix for a target
    const auto bl = [&](VAddr at, VAddr target, bool to_arm) {
        const u32 off = target - (at + 4);
        p.halves.emplace_back(at, static_cast<u16>(0xf000 | ((off >> 12) & 0x7ff)));
        p.halves.emplace_back(at + 2, static_cast<u16>((to_arm ? 0xe800 : 0xf800) | ((off >> 1) & 0x7ff)));
    };
    switch (index / 2 % 8) {
    case 0: // BL sub; ADD r2, #1; B s.  sub: ADD r3, r1; BX LR
        bl(s, sub, false);
        p.halves.emplace_back(s + 4, 0x3201);
        p.halves.emplace_back(s + 6, ThumbB(s + 6, s));
        p.halves.emplace_back(sub, 0x185b);
        p.halves.emplace_back(sub + 2, 0x4770);
        break;
    case 1: // BLX arm_sub; ADD r2, #1; B s.  arm_sub: ADD r3, r3, #5; BX LR
        bl(s, arm_sub, true);
        p.halves.emplace_back(s + 4, 0x3201);
        p.halves.emplace_back(s + 6, ThumbB(s + 6, s));
        p.words.emplace_back(arm_sub, 0xe2833005);
        p.words.emplace_back(arm_sub + 4, 0xe12fff1e);
        break;
    case 2: // PUSH {r4, lr}; BL sub; POP {r4, pc} as a callee, called by BL from s
        bl(s, sub, false);
        p.halves.emplace_back(s + 4, ThumbB(s + 4, s));
        p.halves.emplace_back(sub, 0xb510);      // PUSH {r4, lr}
        p.halves.emplace_back(sub + 2, 0x3401);  // ADD r4, #1
        p.halves.emplace_back(sub + 4, 0x1c23);  // ADDS r3, r4, #0
        p.halves.emplace_back(sub + 6, 0xbd10);  // POP {r4, pc}
        break;
    case 3: // BX r5 to ARM code, which BX r6 back to Thumb (r5 = ARM | 0, r6 = s | 1)
        p.halves.emplace_back(s, 0x3101);        // ADD r1, #1
        p.halves.emplace_back(s + 2, 0x4728);    // BX r5
        p.words.emplace_back(arm_sub, 0xe2822003); // ADD r2, r2, #3
        p.words.emplace_back(arm_sub + 4, 0xe12fff16); // BX r6
        break;
    case 4: // BLX r7 (register) to ARM, back by BX LR
        p.halves.emplace_back(s, 0x47b8);        // BLX r7
        p.halves.emplace_back(s + 2, 0x3101);    // ADD r1, #1
        p.halves.emplace_back(s + 4, ThumbB(s + 4, s));
        p.words.emplace_back(arm_sub, 0xe2822003);
        p.words.emplace_back(arm_sub + 4, 0xe12fff1e);
        break;
    case 5: // literal loads and ADD Rd, PC at this alignment, a literal pool word after
        p.halves.emplace_back(s, 0x4a02);        // LDR r2, [PC, #8] (Align(pc + 4, 4) + 8 = CodeBase + 12)
        p.halves.emplace_back(s + 2, 0xa301);    // ADD r3, PC, #4
        p.halves.emplace_back(s + 4, 0x18d2);    // ADDS r2, r2, r3
        p.halves.emplace_back(s + 6, ThumbB(s + 6, s));
        p.words.emplace_back(CodeBase + 12, 0x12345678);
        p.words.emplace_back(CodeBase + 16, 0x9abcdef0);
        break;
    case 6: // a countdown loop with BNE (taken and not taken), then an ARM-mode entry
        p.halves.emplace_back(s, 0x2005);        // MOVS r0, #5
        p.halves.emplace_back(s + 2, 0x1849);    // ADDS r1, r1, r1
        p.halves.emplace_back(s + 4, 0x3801);    // SUBS r0, #1
        p.halves.emplace_back(s + 6, 0xd1fc);    // BNE s + 2
        p.halves.emplace_back(s + 8, ThumbB(s + 8, s));
        break;
    default: { // ARM entry: BX into the Thumb loop (ARM -> Thumb), a Thumb B back to the BX
        p.thumb = false;
        p.entry = arm_sub;
        p.words.emplace_back(arm_sub, 0xe2811001); // ADD r1, r1, #1
        p.words.emplace_back(arm_sub + 4, 0xe12fff16); // BX r6 (s | 1)
        p.halves.emplace_back(s, 0x3202);        // ADD r2, #2
        p.halves.emplace_back(s + 2, 0x4728);    // BX r5 (arm_sub)
        break;
    }
    }
    if (p.thumb)
        p.entry = s;
    p.instrs = 200 + rng.Below(7);
    State st = RandomState(rng, p.thumb, true);
    st.reg[5] = arm_sub;
    st.reg[6] = s | 1;
    st.reg[7] = arm_sub;
    return {p, st};
}

const Group thumb_cond{"thumb-cond", 14 * 16 * 2, [](Rng&, u32 index) { return CondCase(index); }};
const Group thumb_flow{"thumb-flow", 160, [](Rng&, u32 index) { return FlowCase(index); }};

// --- VFP double precision (jitvdbl) ----------------------------------------------------------

/// A double from the classes the native paths split on: ordinary, +-0, denormal, inf/NaN, tiny
/// (products underflow), huge (products overflow), next to the single range's ends (VCVT.F32.F64
/// rounds to FLT_MIN / overflows), small integers (exact products)
u64 VfpDoubleValue(Rng& rng) {
    const u64 sign = static_cast<u64>(rng.Coin()) << 63;
    const u64 mant = (static_cast<u64>(rng.Next()) << 32 | rng.Next()) & 0xfffffffffffffull;
    const auto make = [&](u64 exp, u64 m) { return sign | (exp << 52) | m; };
    switch (rng.Below(10)) {
    case 0: return sign;
    case 1: return make(0, mant | 1);
    case 2: return make(2047, rng.Coin() ? 0 : mant | 1);
    case 3: return make(1 + rng.Below(40), mant);
    case 4: return make(2046 - rng.Below(40), mant);
    case 5: // around FLT_MIN (2^-126) and its denormals, all-ones mantissas included
        return make(1023 - 126 - 3 + rng.Below(5), rng.Coin() ? 0xfffffffffffffull - rng.Below(1u << 30) : mant);
    case 6: // around FLT_MAX
        return make(1023 + 126 + rng.Below(3), rng.Coin() ? 0xfffffffffffffull - rng.Below(1u << 30) : mant);
    case 7: return make(1023 + rng.Below(8), static_cast<u64>(rng.Below(16)) << 48);
    default: return make(1023 - 30 + rng.Below(60), mant);
    }
}

u32 VfpSingleValue(Rng& rng) {
    const u32 sign = rng.Coin() << 31, mant = rng.Next() & 0x7fffff;
    switch (rng.Below(8)) {
    case 0: return sign;
    case 1: return sign | mant | 1;
    case 2: return sign | 0x7f800000 | (rng.Coin() ? 0 : mant | 1);
    case 3: return sign | ((1 + rng.Below(4)) << 23) | mant;
    default: return sign | ((127 - 20 + rng.Below(40)) << 23) | mant;
    }
}

/// VMUL/VNMUL.F64, VCVT.F64.F32 / VCVT.F32.F64, and single VMUL/VADD (the aliasing S <-> D) on
/// D0-D7 / S0-S15 (sometimes the D/N/M bit: D16+ / odd S)
u32 VfpDoubleOp(Rng& rng) {
    const u32 cond = rng.Below(6) == 0 ? rng.Below(15) : 0xe;
    const u32 d = rng.Below(8), m = rng.Below(8);
    u32 n = rng.Below(8);
    const u32 dbit = rng.Below(8) == 0, mbit = rng.Below(8) == 0;
    u32 nbit = rng.Below(8) == 0;
    u32 base;
    switch (rng.Below(8)) {
    case 0: case 1: case 2: base = 0x0e200b00 | (rng.Coin() << 6); break; // VMUL / VNMUL.F64
    case 3: case 4: base = 0x0eb70ac0; n = 0; nbit = 0; break;              // VCVT.F64.F32
    case 5: case 6: base = 0x0eb70bc0; n = 0; nbit = 0; break;              // VCVT.F32.F64
    default: base = rng.Coin() ? 0x0e200a00 : 0x0e300a00; break;            // VMUL / VADD.F32
    }
    if (base == 0x0eb70ac0 || base == 0x0eb70bc0)
        return (cond << 28) | base | (dbit << 22) | (d << 12) | (mbit << 5) | m;
    return (cond << 28) | base | (dbit << 22) | (n << 16) | (d << 12) | (nbit << 7) | (mbit << 5) | m;
}

State VfpState(Rng& rng) {
    State s = RandomState(rng, false, false);
    for (u32 i = 0; i < 32; i++) {
        if (rng.Below(3)) {
            const u64 v = VfpDoubleValue(rng);
            s.ext[2 * i] = static_cast<u32>(v);
            s.ext[2 * i + 1] = static_cast<u32>(v >> 32);
        } else {
            s.ext[2 * i] = VfpSingleValue(rng);
            s.ext[2 * i + 1] = VfpSingleValue(rng);
        }
    }
    const u32 pick = rng.Below(10);
    s.fpscr = pick < 5 ? 0 : pick < 7 ? 0x01000000 /* FZ */ : pick < 8 ? rng.Below(4) << 22 /* RMode */
            : pick < 9 ? 0x03000000 /* FZ DN */ : (1 + rng.Below(3)) << 16; /* LEN */
    s.fpscr |= rng.Next() & 0x9f; // cumulative exception bits
    return s;
}

const Group vfp_dbl{"vfp-dbl", 800, [](Rng& rng, u32) {
                        return std::make_pair(ArmLoop(rng, 1 + rng.Below(12), VfpDoubleOp, 12), VfpState(rng));
                    }};

/// Directed edges: VCVT.F32.F64 S0, D1 and VMUL.F64 D2, D3, D4 on values that round up to the
/// lowest normal (FLT_MIN / DBL_MIN, which flush-to-zero treats as tiny before rounding), their
/// neighbours, and exact / overflowing ones, under FPSCR 0, FZ and FZ+DN
std::pair<Program, State> VfpEdgeCase(u32 index) {
    static constexpr u64 cvt[] = {0x380ffffff0000000ull, 0x380fffffe0000000ull, 0x380fffffffffffffull,
                                  0x3810000000000000ull, 0x3810000000000001ull, 0x47efffffe0000000ull,
                                  0x47efffffffffffffull, 0xb80ffffff0000000ull, 0x3ff0000000000000ull,
                                  0x36a0000000000000ull};
    static constexpr std::pair<u64, u64> mul[] = {
        {0x001fffffffffffffull, 0x3fe0000000000000ull}, // rounds up to DBL_MIN
        {0x001ffffffffffffeull, 0x3fe0000000000000ull}, // exact, top of the denormals
        {0x0020000000000000ull, 0x3fe0000000000000ull}, // DBL_MIN exactly
        {0x8020000000000001ull, 0x3fe0000000000000ull}, // -(DBL_MIN + ulp)
        {0x3ff0000000000001ull, 0x3ff0000000000001ull}, // inexact
        {0x7fe0000000000000ull, 0x4000000000000000ull}, // overflow
        {0x0000000000000000ull, 0x8000000000000001ull}, // 0 x denormal
        {0x1ff0000000000000ull, 0x2000000000000000ull}, // 2^-512 x 2^-511: DBL_MIN... below
    };
    static constexpr u32 modes[] = {0, 0x01000000, 0x03000000};
    const u32 n_cvt = std::size(cvt), n_mul = std::size(mul);
    const u32 mode = modes[index % 3], c = (index / 3) % n_cvt, m = (index / 3 / n_cvt) % n_mul;
    Program p;
    p.words = {{CodeBase, 0xeeb70bc1}, {CodeBase + 4, 0xee232b04}, {CodeBase + 8, ArmB(CodeBase + 8, CodeBase)}};
    p.instrs = 3 * 12;
    Rng rng{index + 17};
    State s = RandomState(rng, false, false);
    const auto put = [&s](u32 d, u64 v) {
        s.ext[2 * d] = static_cast<u32>(v);
        s.ext[2 * d + 1] = static_cast<u32>(v >> 32);
    };
    put(1, cvt[c]);
    put(3, mul[m].first);
    put(4, mul[m].second);
    s.fpscr = mode;
    return {p, s};
}

const Group vfp_edge{"vfp-edge", 3 * 10 * 8, [](Rng&, u32 index) { return VfpEdgeCase(index); }};

/// VMOV Rt, Rt2 <-> Dm / Sm, Sm+1 (now and then Rt = Rt2, S31), VMOV Rt <-> Sn, single VADD and ALU
/// ops on the core registers (r0-r12, r14)
u32 VfpMoveOp(Rng& rng) {
    static constexpr u32 regs[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14};
    const u32 t = regs[rng.Below(14)], t2 = rng.Below(10) == 0 ? t : regs[rng.Below(14)];
    const u32 cond = rng.Below(6) == 0 ? rng.Below(15) : 0xe;
    switch (rng.Below(6)) {
    case 0: case 1: { // VMOV pair, single or double, either way
        const u32 m = rng.Below(16), mbit = rng.Below(4) == 0;
        return (cond << 28) | 0x0c400a10 | (rng.Coin() << 20) | (t2 << 16) | (t << 12) |
               (rng.Coin() << 8) | (mbit << 5) | m;
    }
    case 2: // VMOV Rt <-> Sn
        return (cond << 28) | 0x0e000a10 | (rng.Coin() << 20) | (rng.Below(16) << 16) | (t << 12) |
               (rng.Coin() << 7);
    case 3: return VfpDoubleOp(rng);
    default: return ArmAlu(rng, false);
    }
}

const Group vfp_mov{"vfp-mov", 500, [](Rng& rng, u32) {
                        return std::make_pair(ArmLoop(rng, 1 + rng.Below(16), VfpMoveOp, 12), VfpState(rng));
                    }};

/// SVC 0x28 (now and then under a condition, which jitsvc leaves to dyncom) among ALU ops that
/// read and write r0 / r1
u32 SvcTickOp(Rng& rng) {
    switch (rng.Below(6)) {
    case 0: return 0xef000028;
    case 1: return rng.Below(3) == 0 ? (rng.Below(14) << 28) | 0x0f000028 : 0xef000028;
    default: return ArmAlu(rng);
    }
}

State SvcTickState(Rng& rng) {
    State s = RandomState(rng, false, false);
    switch (rng.Below(4)) { // r1 = the high word: carries across 2^32 too
    case 0: s.tick_base = 0xffffff00u + rng.Below(0x200); break;
    case 1: s.tick_base = (static_cast<u64>(rng.Below(16)) << 32) | rng.Next(); break;
    case 2: s.tick_base = rng.Below(1000); break;
    default: s.tick_base = 0xfffffffffff00000ull >> rng.Below(24); break;
    }
    return s;
}

const Group svc_tick{"svc-tick", 400, [](Rng& rng, u32) {
                         return std::make_pair(ArmLoop(rng, 1 + rng.Below(12), SvcTickOp, 12),
                                               SvcTickState(rng));
                     }};

const std::map<std::string, std::string> defaults{};
const std::map<std::string, std::string> thumb_on{{"jitthumb", "1"}};
const std::map<std::string, std::string> thumb_plain{
    {"jitthumb", "1"}, {"jitfwd", "0"}, {"jitcb", "0"}, {"jitthumbone", "0"}};

} // namespace

TEST_CASE("jit_ppc diff: ARM blocks", "[jit][arm]") {
    CHECK(RunGroup(arm_alu, defaults, 1) == 0);
    CHECK(RunGroup(arm_mem, defaults, 1) == 0);
}

TEST_CASE("jit_ppc diff: Thumb blocks (jitthumb)", "[jit][thumb]") {
    for (const auto* keys : {&thumb_on, &thumb_plain}) {
        CHECK(RunGroup(thumb_alu, *keys, 2) == 0);
        CHECK(RunGroup(thumb_mem, *keys, 2) == 0);
        CHECK(RunGroup(thumb_cond, *keys, 2) == 0);
        CHECK(RunGroup(thumb_flow, *keys, 2) == 0);
    }
    CHECK(ArmJitPPC::g_stats.thumb_compiled > 0);
}

TEST_CASE("jit_ppc diff: register-shift operands (jitregshift)", "[jit][regshift]") {
    const std::map<std::string, std::string> on{{"jitregshift", "1"}};
    const std::map<std::string, std::string> plain{
        {"jitregshift", "1"}, {"jitfwd", "0"}, {"jitcb", "0"}, {"jitthumbone", "0"}};
    for (const auto* keys : {&on, &plain}) {
        const u64 before = ArmJitPPC::g_stats.via_dyncom;
        CHECK(RunGroup(arm_alu, *keys, 4) == 0);
        CHECK(RunGroup(arm_mem, *keys, 4) == 0);
        CHECK(RunGroup(thumb_alu, *keys, 4) == 0);
        std::printf("  hand-backs compiled in these groups: %llu\n",
                    static_cast<unsigned long long>(ArmJitPPC::g_stats.via_dyncom - before));
    }
}

TEST_CASE("jit_ppc diff: Thumb with jitthumb off stays in dyncom", "[jit][thumb]") {
    const u64 before = ArmJitPPC::g_stats.thumb_compiled;
    RunGroup(thumb_alu, {{"jitthumb", "0"}}, 3, false);
    CHECK(ArmJitPPC::g_stats.thumb_compiled == before);
}

TEST_CASE("jit_ppc diff: VFP double precision (jitvdbl)", "[jit][vfp]") {
    // vfprelaxed=0: the single-precision fast paths exact too (the default, 3, runs VADD/VSUB/VMUL/
    // VDIV.F32 straight on the FPU: flush-to-zero, NaN and sticky-flag details differ by design).
    // off: the VFP state comparison over the existing paths; on: the native doubles, which must
    // also take fewer JitVfpCdp calls than off (the fast paths really ran)
    const std::map<std::string, std::string> off{{"jitvdbl", "0"}, {"vfprelaxed", "0"}};
    const std::map<std::string, std::string> on{{"jitvdbl", "1"}, {"vfprelaxed", "0"}};
    const std::map<std::string, std::string> plain{
        {"jitvdbl", "1"}, {"vfprelaxed", "0"}, {"jitvcold", "0"}, {"jitfwd", "0"}, {"jitcb", "0"}};
    u64 calls[3];
    int i = 0;
    for (const auto* keys : {&off, &on, &plain}) {
        const u64 before = ArmJitPPC::g_stats.one_calls[ArmJitPPC::OneVfpCdpDirect];
        CHECK(RunGroup(vfp_dbl, *keys, 5) == 0);
        CHECK(RunGroup(vfp_edge, *keys, 5) == 0);
        calls[i] = ArmJitPPC::g_stats.one_calls[ArmJitPPC::OneVfpCdpDirect] - before;
        std::printf("  JitVfpCdp calls: %llu\n", static_cast<unsigned long long>(calls[i]));
        i++;
    }
    CHECK(calls[1] * 4 < calls[0] * 3); // (edge inputs fall back by design)
    ApplyConfig(defaults);
}

TEST_CASE("jit_ppc diff: LDRD / STRD (jitdual)", "[jit][dual]") {
    // off: dyncom runs them (hand-backs); on: compiled, so the dual hand-backs must drop
    const std::map<std::string, std::string> off{{"jitdual", "0"}};
    const std::map<std::string, std::string> on{{"jitdual", "1"}};
    const std::map<std::string, std::string> plain{
        {"jitdual", "1"}, {"jitfwd", "0"}, {"jitcb", "0"}, {"jitcold", "0"}};
    u64 calls[3];
    int i = 0;
    for (const auto* keys : {&off, &on, &plain}) {
        const u64 before = ArmJitPPC::g_stats.one_calls[ArmJitPPC::OneDual];
        CHECK(RunGroup(arm_dual, *keys, 6) == 0);
        calls[i] = ArmJitPPC::g_stats.one_calls[ArmJitPPC::OneDual] - before;
        std::printf("  dual hand-backs: %llu\n", static_cast<unsigned long long>(calls[i]));
        i++;
    }
    CHECK(calls[1] * 4 < calls[0]); // (odd Rd / writeback into the pair stay in dyncom)
    ApplyConfig(defaults);
}

TEST_CASE("jit_ppc diff: VMOV core pair <-> VFP (jitvmovrr)", "[jit][vmovrr]") {
    // off: handed back; on: compiled, so the vfp-ldst class hand-backs must drop
    const std::map<std::string, std::string> off{{"jitvmovrr", "0"}, {"vfprelaxed", "0"}};
    const std::map<std::string, std::string> on{{"jitvmovrr", "1"}, {"vfprelaxed", "0"}};
    const std::map<std::string, std::string> plain{
        {"jitvmovrr", "1"}, {"vfprelaxed", "0"}, {"jitfwd", "0"}, {"jitcb", "0"}, {"jitcold", "0"}};
    u64 calls[3];
    int i = 0;
    for (const auto* keys : {&off, &on, &plain}) {
        const u64 before = ArmJitPPC::g_stats.one_calls[ArmJitPPC::OneVfpLdSt];
        CHECK(RunGroup(vfp_mov, *keys, 7) == 0);
        calls[i] = ArmJitPPC::g_stats.one_calls[ArmJitPPC::OneVfpLdSt] - before;
        std::printf("  vfp-ldst hand-backs: %llu\n", static_cast<unsigned long long>(calls[i]));
        i++;
    }
    CHECK(calls[1] * 4 < calls[0]); // (Rt = Rt2 reads, S31 pairs stay in dyncom)
    ApplyConfig(defaults);
}

TEST_CASE("jit_ppc diff: SVC 0x28 inside regions (jitsvc)", "[jit][svc]") {
    // off: the region ends at the SVC and dyncom's SWI answers it; on: JitSvcTick from the region,
    // which must charge the timer exactly as dyncom (r0 / r1, the timer, the returned count).
    // c5=3 keeps r0 / r1 in fixed host registers (reloaded after the call); jitsb: taken exits
    // give back budget after an SVC charged
    const std::map<std::string, std::string> off{{"jitsvc", "0"}};
    const std::map<std::string, std::string> on{{"jitsvc", "1"}};
    const std::map<std::string, std::string> plain{
        {"jitsvc", "1"}, {"jitfwd", "0"}, {"jitcb", "0"}, {"jitcold", "0"}};
    const std::map<std::string, std::string> fixed{{"jitsvc", "1"}, {"c5", "3"}};
    const std::map<std::string, std::string> sb{{"jitsvc", "1"}, {"jitsb", "1"}};
    u64 calls[5];
    int i = 0;
    for (const auto* keys : {&off, &on, &plain, &fixed, &sb}) {
        const u32 before = Core::dyncom_stats.svc_fast_tick_jit;
        CHECK(RunGroup(svc_tick, *keys, 8) == 0);
        calls[i] = Core::dyncom_stats.svc_fast_tick_jit - before;
        std::printf("  SVC 0x28 from regions: %llu\n", static_cast<unsigned long long>(calls[i]));
        i++;
    }
    CHECK(calls[0] == 0);
    for (int k = 1; k < 5; k++)
        CHECK(calls[k] > 0);
    ApplyConfig(defaults);
}

namespace {

// --- guest hooks (fmvnative / fmvcheck) ------------------------------------------------------

constexpr u32 AddR1 = 0xe2811001, AddR2 = 0xe2822001, AddR3By3 = 0xe2833003, AddR1R2 = 0xe0811002;
constexpr u32 MovR0R1 = 0xe1a00001, EorR4R0 = 0xe0244000, TstR1One = 0xe3110001;
constexpr u32 TripleR0 = 0xe0800080, IncR0 = 0xe2800001, BxLr = 0xe12fff1e;

u32 ArmBl(VAddr at, VAddr target) {
    return 0xeb000000 | (((target - (at + 8)) >> 2) & 0xffffff);
}

u64 g_hook_hits = 0;

AzaharGuestHooks::Result ObserveHook(ARMul_State&, void*) {
    g_hook_hits++;
    return {};
}

/// Does what TripleR0, IncR0, BxLr do: r0 = r0 * 3 + 1, return
AzaharGuestHooks::Result ReplaceHook(ARMul_State& cpu, void*) {
    g_hook_hits++;
    cpu.Reg[0] = cpu.Reg[0] * 3 + 1;
    cpu.Reg[15] = cpu.Reg[14] & ~3u;
    return {true, 3};
}

struct HookCase {
    const char* name;
    Program p;
    VAddr hook;
    std::function<u64(u64 budget)> expected; // guest executions of the hooked PC
};

/// A: hooked PC in the middle of straight-line code (a JIT region and a dyncom block would run
/// through it); B: hooked PC as a branch target and after a not-taken branch; C: a called function
HookCase MakeHookCase(int which, u64 budget) {
    HookCase c;
    Program& p = c.p;
    const VAddr b = CodeBase;
    p.instrs = budget;
    if (which == 0) {
        c.name = "mid-block";
        p.words = {{b, AddR1}, {b + 4, AddR2}, {b + 8, AddR3By3}, {b + 12, AddR1R2},
                   {b + 16, ArmB(b + 16, b)}};
        c.hook = b + 8;
        c.expected = [](u64 n) { return n > 2 ? (n - 3) / 5 + 1 : 0; };
    } else if (which == 1) {
        c.name = "branch";
        p.words = {{b, AddR1}, {b + 4, TstR1One}, {b + 8, ArmB(b + 8, b + 16, 0x1)},
                   {b + 12, AddR2}, {b + 16, AddR3By3}, {b + 20, ArmB(b + 20, b)}};
        c.hook = b + 16;
        c.expected = nullptr; // compared between the engines only
    } else {
        c.name = "call";
        p.words = {{b, AddR1},          {b + 4, MovR0R1},         {b + 8, ArmBl(b + 8, b + 0x40)},
                   {b + 12, EorR4R0},   {b + 16, ArmB(b + 16, b)}, {b + 0x40, TripleR0},
                   {b + 0x44, IncR0},   {b + 0x48, BxLr}};
        c.hook = b + 0x40;
        c.expected = [](u64 n) { return n > 3 ? (n - 4) / 8 + 1 : 0; };
    }
    return c;
}

} // namespace

TEST_CASE("jit_ppc diff: guest hooks", "[jit][hooks]") {
    ApplyConfig(defaults);
    Harness& h = TheHarness();
    Rng rng{99};
    AzaharGuestHooks::Clear();
    for (int which = 0; which < 3; which++) {
        for (u32 k = 0; k < 24; k++) {
            const u64 budget = 40 * 8 + rng.Below(64); // > the compile threshold, uneven ends
            HookCase c = MakeHookCase(which, budget);
            const State in = RandomState(rng, false, false);
            // table empty: no hook runs; the engines agree
            const State ref0 = h.RunOne(false, c.p, in);
            const State jit0 = h.RunOne(true, c.p, in);
            CHECK(ref0.reg == jit0.reg);
            CHECK(ref0.ran == jit0.ran);
            // observing hook: once per arrival in both engines, nothing else changes
            REQUIRE(AzaharGuestHooks::Install(c.hook, ObserveHook, nullptr));
            g_hook_hits = 0;
            const State ref1 = h.RunOne(false, c.p, in);
            const u64 ref_hits = g_hook_hits;
            g_hook_hits = 0;
            const u64 before = ArmJitPPC::g_stats.instrs;
            const State jit1 = h.RunOne(true, c.p, in);
            const u64 jit_ran = ArmJitPPC::g_stats.instrs - before;
            const u64 jit_hits = g_hook_hits;
            CHECK(ref1.reg == ref0.reg);
            CHECK(jit1.reg == ref0.reg);
            CHECK(ref1.ran == ref0.ran);
            CHECK(jit1.ran == ref0.ran);
            CHECK(ref_hits == jit_hits);
            CHECK(ref_hits > 0);
            if (c.expected)
                CHECK(ref_hits == c.expected(budget));
            CHECK(jit_ran > 0);                        // the JIT ran the code around the hook
            CHECK(h.EntryState(c.hook) != 1);          // and never compiled the hooked PC
            if (ref_hits != jit_hits || (c.expected && ref_hits != c.expected(budget)))
                std::printf("HOOK %s budget %llu: hits dyncom %llu jit %llu expected %llu\n", c.name,
                            static_cast<unsigned long long>(budget),
                            static_cast<unsigned long long>(ref_hits),
                            static_cast<unsigned long long>(jit_hits),
                            static_cast<unsigned long long>(c.expected ? c.expected(budget) : 0));
            AzaharGuestHooks::Clear();
        }
    }
    // replacing hook = the guest function it replaces (registers, instruction count), whole calls
    for (u32 loops : {12u, 40u, 41u}) {
        HookCase c = MakeHookCase(2, loops * 8);
        const State in = RandomState(rng, false, false);
        const State ref0 = h.RunOne(false, c.p, in);
        const State jit0 = h.RunOne(true, c.p, in);
        REQUIRE(AzaharGuestHooks::Install(c.hook, ReplaceHook, nullptr));
        g_hook_hits = 0;
        const State ref1 = h.RunOne(false, c.p, in);
        const State jit1 = h.RunOne(true, c.p, in);
        CHECK(g_hook_hits == 2 * loops);
        CHECK(ref1.reg == ref0.reg);
        CHECK(jit1.reg == jit0.reg);
        CHECK(ref1.ran == ref0.ran);
        CHECK(jit1.ran == jit0.ran);
        AzaharGuestHooks::Clear();
    }
    // codegen: no table, a table that was cleared and a table hooking a PC outside the code all
    // emit the same JIT code
    const HookCase c = MakeHookCase(0, 40 * 5);
    const State in = RandomState(rng, false, false);
    h.RunOne(true, c.p, in);
    const std::vector<u32> plain = h.JitCode();
    REQUIRE(AzaharGuestHooks::Install(CodeBase + 0x1000, ObserveHook, nullptr));
    h.RunOne(true, c.p, in);
    CHECK(h.JitCode() == plain);
    AzaharGuestHooks::Clear();
    h.RunOne(true, c.p, in);
    CHECK(h.JitCode() == plain);
    // and the hooked one differs (its region ends before the hook)
    REQUIRE(AzaharGuestHooks::Install(c.hook, ObserveHook, nullptr));
    h.RunOne(true, c.p, in);
    CHECK(h.JitCode() != plain);
    AzaharGuestHooks::Clear();
    CHECK(AzaharGuestHooks::g_table.count == 0);
}


namespace {

u64 g_end_at = 0;       // waitskip test: the arrival that ends the slice
u32 g_end_instrs = 0;   // the instructions run before it (AzaharGuestHooks::g_slice_instrs)

AzaharGuestHooks::Result EndSliceHook(ARMul_State&, void*) {
    g_hook_hits++;
    AzaharGuestHooks::Result r;
    if (g_hook_hits == g_end_at) {
        g_end_instrs = AzaharGuestHooks::g_slice_instrs;
        r.end_slice = true;
    }
    return r;
}

} // namespace

// waitskip: a hook that ends the slice at its n-th arrival. Both engines stop at the hooked PC with the
// registers of a plain run cut at the same instruction count, and count the whole budget
TEST_CASE("jit_ppc diff: guest hook ends the slice", "[jit][hooks]") {
    ApplyConfig(defaults);
    Harness& h = TheHarness();
    Rng rng{1234};
    AzaharGuestHooks::Clear();
    u64 cases = 0;
    for (int which = 0; which < 3; which++) {
        for (u32 k = 0; k < 16; k++) {
            const u64 budget = 40 * 8 + 200 + rng.Below(64);
            HookCase c = MakeHookCase(which, budget);
            const State in = RandomState(rng, false, false);
            // the arrivals in this budget, then end at one of the later ones (the JIT is warm by then)
            REQUIRE(AzaharGuestHooks::Install(c.hook, ObserveHook, nullptr));
            g_hook_hits = 0;
            h.RunOne(false, c.p, in);
            const u64 arrivals = g_hook_hits;
            REQUIRE(arrivals > 4);
            g_end_at = arrivals - 1 - rng.Below(3);
            REQUIRE(AzaharGuestHooks::Install(c.hook, EndSliceHook, nullptr));
            g_hook_hits = 0;
            const State ref = h.RunOne(false, c.p, in);
            const u32 ref_instrs = g_end_instrs;
            g_hook_hits = 0;
            const u64 before = ArmJitPPC::g_stats.instrs;
            const State jit = h.RunOne(true, c.p, in);
            const u64 jit_ran = ArmJitPPC::g_stats.instrs - before;
            const u32 jit_instrs = g_end_instrs;
            AzaharGuestHooks::Clear();
            // a plain run with the budget cut where the hook ended the slice
            Program cut = c.p;
            cut.instrs = ref_instrs;
            const State plain = h.RunOne(false, cut, in);
            CHECK(ref.reg[15] == c.hook);
            CHECK(jit.reg[15] == c.hook);
            CHECK(ref.reg == jit.reg);
            CHECK(ref.nzcv == jit.nzcv);
            CHECK(ref.reg == plain.reg);
            CHECK(ref_instrs == jit_instrs);
            CHECK(ref.ran == budget); // the rest of the slice counted
            CHECK(jit.ran == budget);
            CHECK(jit_ran > 0);
            cases++;
        }
    }
    CHECK(cases == 48);
}

// Exp7 FE deblock profile: what the JIT emits for the ARMv6 media instructions of Fire Emblem Echoes' deblock
// loops (hand-backs) vs native ones, and the real hottest loop (census .code 0x13f684..0x13fd94, 453 words, 29 %
// of the video's guest instructions with waitskip=1) run in both engines. Prints the sizes; checks equality.
namespace {
// census fe_echoes .code 0x13f684..0x13fd94 (ends in bgt back to its start)
constexpr u32 FeDeblockB1[] = {
    0xe5906204, 0xe5905208, 0xe5903604, 0xe590b608, 0xe5907004, 0xe5904008, 0xe5902404, 0xe5901408, 0xe686a813,
    0xe6833856, 0xe6876812, 0xe6822857, 0xe68b7855, 0xe685581b, 0xe681b854, 0xe6844811, 0xe6cf1073, 0xe6cfe072,
    0xe18e1401, 0xe6cf3473, 0xe6cf2472, 0xe1822403, 0xe6cfa47a, 0xe6cf6476, 0xe186640a, 0xe6cf3075, 0xe6cfa074,
    0xe18a3403, 0xe6cf5475, 0xe6cf4474, 0xe1844405, 0xe6cf7077, 0xe6cfb07b, 0xe18b7407, 0xe672cf93, 0xe666aff2,
    0xe662bff6, 0xe67c6f96, 0xe65aaf9b, 0xe65aaff9, 0xe6816fb6, 0xe6675ff3, 0xe663bff7, 0xe59de004, 0xe1e0a004,
    0xe67aaf91, 0xe67c7f97, 0xe67aaf9e, 0xe6555f9b, 0xe67aaf9e, 0xe59de008, 0xe6555ff9, 0xe6847fb7, 0xe66abffe,
    0xe66eaffa, 0xe66c5f9b, 0xe66ccffb, 0xe6655ffa, 0xe66ccf9a, 0xe661aff2, 0xe662bff1, 0xe663eff4, 0xe65aaf9b,
    0xe65aaff9, 0xe6825fb5, 0xe683cfbc, 0xe6816fb6, 0xe6847fb7, 0xe664bff3, 0xe662aff3, 0xe65eef9b, 0xe65eeff9,
    0xe6825fb5, 0xe683cfbc, 0xe6816fb6, 0xe6847fb7, 0xe663bff2, 0xf5d0f020, 0xe65aaf9b, 0xe65aaff8, 0xe6825fb5,
    0xe683cfbc, 0xe6816fb6, 0xe6847fb7, 0xe5c06006, 0xe5c05007, 0xe5c0c008, 0xe5c07009, 0xe1a06426, 0xe1a05425,
    0xe1a0c42c, 0xe1a07427, 0xe5c06206, 0xe5c05207, 0xe5c0c208, 0xe5c07209, 0xe1a06426, 0xe1a05425, 0xe1a0c42c,
    0xe1a07427, 0xe5c06406, 0xe5c05407, 0xe5c0c408, 0xe5c07409, 0xe1a06426, 0xe1a05425, 0xe1a0c42c, 0xe1a07427,
    0xe5c06606, 0xe5c05607, 0xe5c0c608, 0xe5c07609, 0xe590620c, 0xe5905210, 0xe590360c, 0xe590b610, 0xe590700c,
    0xe5904010, 0xe590240c, 0xe5901410, 0xe686a813, 0xe6833856, 0xe6876812, 0xe6822857, 0xe68b7855, 0xe685581b,
    0xe681b854, 0xe6844811, 0xe6cf1073, 0xe6cfe072, 0xe18e1401, 0xe6cf3473, 0xe6cf2472, 0xe1822403, 0xe6cfa47a,
    0xe6cf6476, 0xe186640a, 0xe6cf3075, 0xe6cfa074, 0xe18a3403, 0xe6cf5475, 0xe6cf4474, 0xe1844405, 0xe6cf7077,
    0xe6cfb07b, 0xe18b7407, 0xe672cf93, 0xe666aff2, 0xe662bff6, 0xe67c6f96, 0xe65aaf9b, 0xe65aaff9, 0xe6816fb6,
    0xe6675ff3, 0xe663bff7, 0xe59de004, 0xe1e0a004, 0xe67aaf91, 0xe67c7f97, 0xe67aaf9e, 0xe6555f9b, 0xe67aaf9e,
    0xe59de008, 0xe6555ff9, 0xe6847fb7, 0xe66abffe, 0xe66eaffa, 0xe66c5f9b, 0xe66ccffb, 0xe6655ffa, 0xe66ccf9a,
    0xe661aff2, 0xe662bff1, 0xe663eff4, 0xe65aaf9b, 0xe65aaff9, 0xe6825fb5, 0xe683cfbc, 0xe6816fb6, 0xe6847fb7,
    0xe664bff3, 0xe662aff3, 0xe65eef9b, 0xe65eeff9, 0xe6825fb5, 0xe683cfbc, 0xe6816fb6, 0xe6847fb7, 0xe663bff2,
    0xf5d0f220, 0xe65aaf9b, 0xe65aaff8, 0xe6825fb5, 0xe683cfbc, 0xe6816fb6, 0xe6847fb7, 0xe5c0600e, 0xe5c0500f,
    0xe5c0c010, 0xe5c07011, 0xe1a06426, 0xe1a05425, 0xe1a0c42c, 0xe1a07427, 0xe5c0620e, 0xe5c0520f, 0xe5c0c210,
    0xe5c07211, 0xe1a06426, 0xe1a05425, 0xe1a0c42c, 0xe1a07427, 0xe5c0640e, 0xe5c0540f, 0xe5c0c410, 0xe5c07411,
    0xe1a06426, 0xe1a05425, 0xe1a0c42c, 0xe1a07427, 0xe5c0660e, 0xe5c0560f, 0xe5c0c610, 0xe5c07611, 0xe5906214,
    0xe5905218, 0xe5903614, 0xe590b618, 0xe5907014, 0xe5904018, 0xe5902414, 0xe5901418, 0xe686a813, 0xe6833856,
    0xe6876812, 0xe6822857, 0xe68b7855, 0xe685581b, 0xe681b854, 0xe6844811, 0xe6cf1073, 0xe6cfe072, 0xe18e1401,
    0xe6cf3473, 0xe6cf2472, 0xe1822403, 0xe6cfa47a, 0xe6cf6476, 0xe186640a, 0xe6cf3075, 0xe6cfa074, 0xe18a3403,
    0xe6cf5475, 0xe6cf4474, 0xe1844405, 0xe6cf7077, 0xe6cfb07b, 0xe18b7407, 0xe672cf93, 0xe666aff2, 0xe662bff6,
    0xe67c6f96, 0xe65aaf9b, 0xe65aaff9, 0xe6816fb6, 0xe6675ff3, 0xe663bff7, 0xe59de004, 0xe1e0a004, 0xe67aaf91,
    0xe67c7f97, 0xe67aaf9e, 0xe6555f9b, 0xe67aaf9e, 0xe59de008, 0xe6555ff9, 0xe6847fb7, 0xe66abffe, 0xe66eaffa,
    0xe66c5f9b, 0xe66ccffb, 0xe6655ffa, 0xe66ccf9a, 0xe661aff2, 0xe662bff1, 0xe663eff4, 0xe65aaf9b, 0xe65aaff9,
    0xe6825fb5, 0xe683cfbc, 0xe6816fb6, 0xe6847fb7, 0xe664bff3, 0xe662aff3, 0xe65eef9b, 0xe65eeff9, 0xe6825fb5,
    0xe683cfbc, 0xe6816fb6, 0xe6847fb7, 0xe663bff2, 0xf5d0f420, 0xe65aaf9b, 0xe65aaff8, 0xe6825fb5, 0xe683cfbc,
    0xe6816fb6, 0xe6847fb7, 0xe5c06016, 0xe5c05017, 0xe5c0c018, 0xe5c07019, 0xe1a06426, 0xe1a05425, 0xe1a0c42c,
    0xe1a07427, 0xe5c06216, 0xe5c05217, 0xe5c0c218, 0xe5c07219, 0xe1a06426, 0xe1a05425, 0xe1a0c42c, 0xe1a07427,
    0xe5c06416, 0xe5c05417, 0xe5c0c418, 0xe5c07419, 0xe1a06426, 0xe1a05425, 0xe1a0c42c, 0xe1a07427, 0xe5c06616,
    0xe5c05617, 0xe5c0c618, 0xe5c07619, 0xe590621c, 0xe5905220, 0xe590361c, 0xe590b620, 0xe590701c, 0xe5904020,
    0xe590241c, 0xe5901420, 0xe686a813, 0xe6833856, 0xe6876812, 0xe6822857, 0xe68b7855, 0xe685581b, 0xe681b854,
    0xe6844811, 0xe6cf1073, 0xe6cfe072, 0xe18e1401, 0xe6cf3473, 0xe6cf2472, 0xe1822403, 0xe6cfa47a, 0xe6cf6476,
    0xe186640a, 0xe6cf3075, 0xe6cfa074, 0xe18a3403, 0xe6cf5475, 0xe6cf4474, 0xe1844405, 0xe6cf7077, 0xe6cfb07b,
    0xe18b7407, 0xe672cf93, 0xe666aff2, 0xe662bff6, 0xe67c6f96, 0xe65aaf9b, 0xe65aaff9, 0xe6816fb6, 0xe6675ff3,
    0xe663bff7, 0xe59de004, 0xe1e0a004, 0xe67aaf91, 0xe67c7f97, 0xe67aaf9e, 0xe6555f9b, 0xe67aaf9e, 0xe59de008,
    0xe6555ff9, 0xe6847fb7, 0xe66abffe, 0xe66eaffa, 0xe66c5f9b, 0xe66ccffb, 0xe6655ffa, 0xe66ccf9a, 0xe661aff2,
    0xe662bff1, 0xe663eff4, 0xe65aaf9b, 0xe65aaff9, 0xe6825fb5, 0xe683cfbc, 0xe6816fb6, 0xe6847fb7, 0xe664bff3,
    0xe662aff3, 0xe65eef9b, 0xe65eeff9, 0xe6825fb5, 0xe683cfbc, 0xe6816fb6, 0xe6847fb7, 0xe663bff2, 0xf5d0f640,
    0xe65aaf9b, 0xe65aaff8, 0xe6825fb5, 0xe683cfbc, 0xe6816fb6, 0xe6847fb7, 0xe5c0601e, 0xe5c0501f, 0xe5c0c020,
    0xe5c07021, 0xe1a06426, 0xe1a05425, 0xe1a0c42c, 0xe1a07427, 0xe5c0621e, 0xe5c0521f, 0xe5c0c220, 0xe5c07221,
    0xe1a06426, 0xe1a05425, 0xe1a0c42c, 0xe1a07427, 0xe5c0641e, 0xe5c0541f, 0xe5c0c420, 0xe5c07421, 0xe1a06426,
    0xe1a05425, 0xe1a0c42c, 0xe1a07427, 0xe5c0661e, 0xe5c0561f, 0xe5c0c620, 0xe5c07621, 0xe59d1000, 0xe2800020,
    0xe2511020, 0xc58d1000, 0xcafffe3a
};

struct CostSample {
    const char* name;
    u32 word;
    bool memory;
};
} // namespace

TEST_CASE("jit_ppc diff: FE deblock media cost (code per guest instruction)", "[jit][fedeblock]") {
    ApplyConfig(defaults);
    Harness& h = TheHarness();
    static const CostSample samples[] = {
        {"uqsub8", 0xe666aff2, false}, {"sel", 0xe6816fb6, false},   {"uxtb16", 0xe6cf1073, false},
        {"uhadd8", 0xe672cf93, false}, {"uadd8", 0xe65aaf9b, false}, {"usub8", 0xe65aaff9, false},
        {"pkhbt", 0xe686a813, false},  {"pkhtb", 0xe6833856, false}, {"uqadd8", 0xe66c5f9b, false},
        {"ssub8", 0xe61aaff2, false},  {"orr-lsl", 0xe18e1401, false}, {"lsr", 0xe1a06426, false},
        {"mvn", 0xe1e0a004, false},    {"ldr", 0xe5946004, true},    {"strb", 0xe5c46006, true},
    };
    Rng rng{77};
    for (const auto& s : samples) {
        u64 code[2] = {}, instrs[2] = {}, back[2] = {};
        const u32 counts[2] = {4, 28};
        for (int k = 0; k < 2; k++) {
            Program p;
            VAddr at = p.entry;
            for (u32 i = 0; i < counts[k]; i++, at += 4)
                p.words.emplace_back(at, s.word);
            p.words.emplace_back(at, ArmB(at, p.entry));
            p.instrs = (counts[k] + 1) * 20; // (compiled after 8 dispatches: CompileThreshold)
            const State in = RandomState(rng, false, s.memory);
            const u64 c0 = ArmJitPPC::g_stats.tier1_code, i0 = ArmJitPPC::g_stats.tier1_instrs,
                      v0 = ArmJitPPC::g_stats.via_dyncom;
            const std::string d = h.Diff(p, in);
            CHECK(d.empty());
            code[k] = ArmJitPPC::g_stats.tier1_code - c0;
            instrs[k] = ArmJitPPC::g_stats.tier1_instrs - i0;
            back[k] = ArmJitPPC::g_stats.via_dyncom - v0;
        }
        const double per = instrs[1] > instrs[0] ? double(code[1] - code[0]) / 4.0 / double(instrs[1] - instrs[0]) : 0.0;
        std::printf("FECOST %-8s %08x: PPC words per guest instruction %.1f (regions of 5 / 29: %llu / %llu bytes, "
                    "%llu / %llu instrs, hand-backs %llu / %llu)\n",
                    s.name, s.word, per, static_cast<unsigned long long>(code[0]), static_cast<unsigned long long>(code[1]),
                    static_cast<unsigned long long>(instrs[0]), static_cast<unsigned long long>(instrs[1]),
                    static_cast<unsigned long long>(back[0]), static_cast<unsigned long long>(back[1]));
        CHECK(instrs[1] > instrs[0]);
    }
    {
        // one hand-back region: the emitted words (uqsub8, then B back)
        Program p;
        p.words = {{p.entry, 0xe666aff2}, {p.entry + 4, ArmB(p.entry + 4, p.entry)}};
        p.instrs = 2 * 20;
        const State in = RandomState(rng, false, false);
        CHECK(h.Diff(p, in).empty());
        const auto words = h.JitCode();
        std::printf("FECOST code of [uqsub8; b] (%zu words):", words.size());
        for (u32 w : words)
            std::printf(" %08x", w);
        std::printf("\n");
    }
    // the real loop: r0 a row base in the data pages, [sp] the counter (160 iterations: region k of the 453-word
    // body is compiled after 8 more dispatches than region k - 1), [sp, 4] / [sp, 8] thresholds
    u32 differ = 0;
    for (u32 c = 0; c < 8; c++) {
        Program p;
        VAddr at = p.entry;
        for (u32 w : FeDeblockB1)
            p.words.emplace_back(at, w), at += 4;
        p.words.emplace_back(at, 0xeafffffe); // b . after the loop
        const u32 n = static_cast<u32>(std::size(FeDeblockB1));
        p.instrs = 160 * n + 2;
        State in = RandomState(rng, false, false);
        in.reg[0] = DataBase + 0x200 + 4 * rng.Below(16);
        in.reg[13] = DataMid + 0x800;
        const u32 sp = in.reg[13] - DataBase;
        for (u32 b = 0; b < 12; b++)
            in.data[sp + b] = 0;
        in.data[sp] = 0x00; // 5120 = 160 x 32
        in.data[sp + 1] = 0x14;
        in.data[sp + 4] = static_cast<u8>(rng.Next());
        in.data[sp + 8] = static_cast<u8>(rng.Next());
        const u64 c0 = ArmJitPPC::g_stats.tier1_code, i0 = ArmJitPPC::g_stats.tier1_instrs,
                  v0 = ArmJitPPC::g_stats.via_dyncom, r0 = ArmJitPPC::g_stats.compiled, j0 = h.jit_instrs;
        const std::string d = h.Diff(p, in);
        if (!d.empty() && differ++ < 4)
            std::printf("DIFF fe-b1 case %u:%s\n", c, d.c_str());
        if (c == 0)
            std::printf("FECOST fe-b1 (453 words, 264 media): %llu regions, %llu instrs compiled into %llu bytes "
                        "(%.1f PPC words per guest instruction), hand-backs compiled %llu, JIT ran %llu instrs\n",
                        static_cast<unsigned long long>(ArmJitPPC::g_stats.compiled - r0),
                        static_cast<unsigned long long>(ArmJitPPC::g_stats.tier1_instrs - i0),
                        static_cast<unsigned long long>(ArmJitPPC::g_stats.tier1_code - c0),
                        double(ArmJitPPC::g_stats.tier1_code - c0) / 4.0 /
                            double(std::max<u64>(ArmJitPPC::g_stats.tier1_instrs - i0, 1)),
                        static_cast<unsigned long long>(ArmJitPPC::g_stats.via_dyncom - v0),
                        static_cast<unsigned long long>(h.jit_instrs - j0));
    }
    CHECK(differ == 0);
}

// Exp7 jitmedia: ARMv6 media ops compiled natively (translate/media.cpp). Per op: random blocks of that op (random
// registers, rd == rn / rd == rm / rn == rm, every rotate / shift, any condition) among flag-setting ALU ops, from
// registers built of edge lanes (00 01 7f 80 81 fe ff) and a random GE; every op x condition x NZCV; mixed blocks
// with media forms that still hand back (GE written by one engine, read by the other inside a region). Under
// jitmedia=1 with and without the register cache, without the C5 fixed registers, and jitmedia=0 (hand-backs).
// Registers, NZCV, GE (CPSR 19:16) and memory compared after every case. The FE loop with jitmedia=1: no hand-back.
namespace {
struct MediaForm {
    const char* name;
    u32 base;
    int kind; // 0: Rn Rd Rm; 1: PKH (imm5); 2: UXTB16 (rotate, Rn = PC); 3: UXTAB16 (rotate)
};
constexpr MediaForm media_forms[] = {
    {"uqsub8", 0x06600ff0, 0}, {"sel", 0x06800fb0, 0},    {"uxtb16", 0x06cf0070, 2}, {"uhadd8", 0x06700f90, 0},
    {"uadd8", 0x06500f90, 0},  {"pkhbt", 0x06800010, 1},  {"pkhtb", 0x06800050, 1},  {"usub8", 0x06500ff0, 0},
    {"uqadd8", 0x06600f90, 0}, {"ssub8", 0x06100ff0, 0},  {"uxtab16", 0x06c00070, 3}, {"uhsub8", 0x06700ff0, 0},
    {"sadd8", 0x06100f90, 0},  {"uadd16", 0x06500f10, 0}, {"usub16", 0x06500f70, 0},
};
constexpr u32 MediaForms = static_cast<u32>(std::size(media_forms));
// media forms the JIT still hands back: uqadd16, qadd8, shadd8, uqsub16, sadd16 (Rn Rd Rm), sxtb16 (Rn = PC)
constexpr u32 media_handback[] = {0x06600f10, 0x06200f90, 0x06300f90, 0x06600f70, 0x06100f10};

u32 MediaOp(Rng& rng, u32 form, int cond = -1) {
    static constexpr u32 regs[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14};
    const auto reg = [&] { return regs[rng.Below(14)]; };
    const u32 c = cond >= 0 ? static_cast<u32>(cond) : rng.Coin() ? 0xe : rng.Below(15);
    const u32 rd = reg();
    const u32 rn = rng.Below(4) == 0 ? rd : reg();
    const u32 rm = rng.Below(4) == 0 ? rd : rng.Below(6) == 0 ? rn : reg();
    const MediaForm& f = media_forms[form];
    u32 w = (c << 28) | f.base | (rd << 12) | rm;
    if (f.kind != 2)
        w |= rn << 16;
    if (f.kind == 1)
        w |= rng.Below(32) << 7;
    if (f.kind >= 2)
        w |= rng.Below(4) << 10;
    return w;
}
u32 MediaHandback(Rng& rng) {
    const u32 rd = rng.Below(13), rn = rng.Below(13), rm = rng.Below(13);
    if (rng.Below(6) == 0)
        return 0xe68f0070 | (rd << 12) | (rng.Below(4) << 10) | rm; // sxtb16
    const u32 c = rng.Coin() ? 0xe : rng.Below(15);
    return (c << 28) | media_handback[rng.Below(5)] | (rn << 16) | (rd << 12) | rm;
}
u32 EdgeWord(Rng& rng) {
    static constexpr u32 lanes[] = {0x00, 0x01, 0x7f, 0x80, 0x81, 0xfe, 0xff};
    if (rng.Below(3) == 0)
        return rng.Next();
    u32 v = 0;
    for (int i = 0; i < 4; i++)
        v |= (rng.Below(8) == 7 ? rng.Next() & 0xff : lanes[rng.Below(7)]) << (8 * i);
    return v;
}
State MediaState(Rng& rng) {
    State s = RandomState(rng, false, false);
    for (u32 r = 0; r < 15; r++)
        if (r != 13 && rng.Below(4) != 0)
            s.reg[r] = EdgeWord(rng);
    s.ge = rng.Next() & 0x000f0000u;
    return s;
}
/// form < MediaForms: mostly that op; else any lowered op, now and then a hand-back form
Group MediaGroup(const char* name, u32 cases, u32 form) {
    return Group{name, cases, [form](Rng& rng, u32) {
                     const auto gen = [form](Rng& r) {
                         const u32 k = r.Below(10);
                         if (form < MediaForms)
                             return k < 7 ? MediaOp(r, form) : k < 9 ? ArmAlu(r, false) : MediaOp(r, r.Below(MediaForms));
                         return k < 6 ? MediaOp(r, r.Below(MediaForms)) : k < 8 ? ArmAlu(r, false) : MediaHandback(r);
                     };
                     return std::make_pair(ArmLoop(rng, 1 + rng.Below(16), gen, 12), MediaState(rng));
                 }};
}
/// every lowered op x condition x NZCV: [op<cond>; B back]
const Group media_cond{"media-cond", MediaForms * 15 * 16, [](Rng& rng, u32 index) {
                           const u32 form = index % MediaForms, cond = (index / MediaForms) % 15,
                                     nzcv = index / (MediaForms * 15);
                           Program p;
                           p.words = {{p.entry, MediaOp(rng, form, static_cast<int>(cond))},
                                      {p.entry + 4, ArmB(p.entry + 4, p.entry)}};
                           p.instrs = 2 * 12 + rng.Below(2);
                           State st = MediaState(rng);
                           st.nzcv = nzcv << 28;
                           return std::make_pair(p, st);
                       }};

const std::map<std::string, std::string> media_on{{"jitmedia", "1"}};
const std::map<std::string, std::string> media_plain{{"jitmedia", "1"}, {"jitfwd", "0"}, {"jitcb", "0"}};
const std::map<std::string, std::string> media_noc5{{"jitmedia", "1"}, {"c5", "0"}};
const std::map<std::string, std::string> media_off{{"jitmedia", "0"}};

/// Regions of n copies of word (and B back): code bytes, instructions compiled, hand-backs
struct Cost {
    u64 code, instrs, back;
};
Cost CostOf(u32 word, u32 n, Rng& rng) {
    Harness& h = TheHarness();
    Program p;
    VAddr at = p.entry;
    for (u32 i = 0; i < n; i++, at += 4)
        p.words.emplace_back(at, word);
    p.words.emplace_back(at, ArmB(at, p.entry));
    p.instrs = (n + 1) * 20;
    State in = MediaState(rng);
    const u64 c0 = ArmJitPPC::g_stats.tier1_code, i0 = ArmJitPPC::g_stats.tier1_instrs,
              v0 = ArmJitPPC::g_stats.via_dyncom;
    CHECK(h.Diff(p, in).empty());
    return {ArmJitPPC::g_stats.tier1_code - c0, ArmJitPPC::g_stats.tier1_instrs - i0,
            ArmJitPPC::g_stats.via_dyncom - v0};
}
} // namespace

TEST_CASE("jit_ppc diff: ARMv6 media ops (jitmedia)", "[jit][jitmedia]") {
    u32 cases = 0;
    for (const auto* keys : {&media_on, &media_plain, &media_noc5}) {
        for (u32 f = 0; f < MediaForms; f++) {
            const Group g = MediaGroup(media_forms[f].name, 300, f);
            const u64 back = ArmJitPPC::g_stats.via_dyncom;
            CHECK(RunGroup(g, *keys, 11 + f) == 0);
            INFO(media_forms[f].name);
            CHECK(ArmJitPPC::g_stats.via_dyncom == back); // compiled natively, never handed back
            cases += g.cases;
        }
        CHECK(RunGroup(media_cond, *keys, 12) == 0);
        cases += media_cond.cases;
        const Group mixed = MediaGroup("media-mixed", 1500, MediaForms);
        const u64 back = ArmJitPPC::g_stats.via_dyncom;
        CHECK(RunGroup(mixed, *keys, 13) == 0);
        CHECK(ArmJitPPC::g_stats.via_dyncom > back); // the hand-back forms are there
        cases += mixed.cases;
    }
    {
        // jitmedia=0: every media op handed back, the same results
        const Group mixed = MediaGroup("media-mixed", 600, MediaForms);
        const u64 back = ArmJitPPC::g_stats.via_dyncom;
        CHECK(RunGroup(mixed, media_off, 14) == 0);
        CHECK(ArmJitPPC::g_stats.via_dyncom > back);
        cases += mixed.cases;
    }
    // ARM / Thumb blocks with the key on: unchanged
    CHECK(RunGroup(arm_alu, media_on, 15) == 0);
    CHECK(RunGroup(arm_mem, media_on, 15) == 0);
    cases += arm_alu.cases + arm_mem.cases;
    std::printf("JITMEDIA %u cases\n", cases);
}

TEST_CASE("jit_ppc diff: FE deblock with jitmedia (code per op, the real loop)", "[jit][jitmedia][fedeblock]") {
    Rng rng{99};
    // the key off emits what 2fa0d3d4b emitted (fdjit.log): a hand-back region of 5 / 29 = 620 / 2732 bytes
    ApplyConfig(media_off);
    {
        const Cost c5 = CostOf(0xe666aff2, 4, rng), c29 = CostOf(0xe666aff2, 28, rng);
        CHECK(c5.code == 620);
        CHECK(c29.code == 2732);
        CHECK(c29.back == 28);
    }
    ApplyConfig(media_on);
    for (u32 f = 0; f < MediaForms; f++) {
        // the FE form where there is one (fixed registers: Rd = Rn for uadd8 / usub8 as in the loop)
        static constexpr u32 fe_words[] = {0xe666aff2, 0xe6816fb6, 0xe6cf1073, 0xe672cf93, 0xe65aaf9b, 0xe686a813,
                                           0xe6833856, 0xe65aaff9, 0xe66c5f9b, 0xe61aaff2, 0xe6c21473, 0xe6710ff2,
                                           0xe6110f92, 0xe6510f12, 0xe6510f72};
        const Cost a = CostOf(fe_words[f], 4, rng), b = CostOf(fe_words[f], 28, rng);
        const double per = b.instrs > a.instrs ? double(b.code - a.code) / 4.0 / double(b.instrs - a.instrs) : 0.0;
        std::printf("JMCOST %-8s %08x: PPC words per guest instruction %.1f (hand-backs %llu)\n", media_forms[f].name,
                    fe_words[f], per, static_cast<unsigned long long>(a.back + b.back));
        CHECK(a.back + b.back == 0);
    }
    // the real loop, as in [fedeblock], jitmedia=1
    Harness& h = TheHarness();
    u32 differ = 0;
    for (u32 c = 0; c < 8; c++) {
        Program p;
        VAddr at = p.entry;
        for (u32 w : FeDeblockB1)
            p.words.emplace_back(at, w), at += 4;
        p.words.emplace_back(at, 0xeafffffe);
        const u32 n = static_cast<u32>(std::size(FeDeblockB1));
        p.instrs = 160 * n + 2;
        State in = MediaState(rng);
        in.reg[0] = DataBase + 0x200 + 4 * rng.Below(16);
        in.reg[13] = DataMid + 0x800;
        const u32 sp = in.reg[13] - DataBase;
        for (u32 b = 0; b < 12; b++)
            in.data[sp + b] = 0;
        in.data[sp + 1] = 0x14; // 5120 = 160 x 32
        in.data[sp + 4] = static_cast<u8>(rng.Next());
        in.data[sp + 8] = static_cast<u8>(rng.Next());
        const u64 c0 = ArmJitPPC::g_stats.tier1_code, i0 = ArmJitPPC::g_stats.tier1_instrs,
                  v0 = ArmJitPPC::g_stats.via_dyncom, r0 = ArmJitPPC::g_stats.compiled, j0 = h.jit_instrs;
        const std::string d = h.Diff(p, in);
        if (!d.empty() && differ++ < 4)
            std::printf("DIFF fe-b1 jitmedia case %u:%s\n", c, d.c_str());
        CHECK(ArmJitPPC::g_stats.via_dyncom == v0);
        if (c == 0)
            std::printf("JMCOST fe-b1 (453 words, 264 media) jitmedia=1: %llu regions, %llu instrs compiled into %llu "
                        "bytes (%.1f PPC words per guest instruction), hand-backs compiled %llu, JIT ran %llu instrs\n",
                        static_cast<unsigned long long>(ArmJitPPC::g_stats.compiled - r0),
                        static_cast<unsigned long long>(ArmJitPPC::g_stats.tier1_instrs - i0),
                        static_cast<unsigned long long>(ArmJitPPC::g_stats.tier1_code - c0),
                        double(ArmJitPPC::g_stats.tier1_code - c0) / 4.0 /
                            double(std::max<u64>(ArmJitPPC::g_stats.tier1_instrs - i0, 1)),
                        static_cast<unsigned long long>(ArmJitPPC::g_stats.via_dyncom - v0),
                        static_cast<unsigned long long>(h.jit_instrs - j0));
    }
    CHECK(differ == 0);
}

// --- vfprz: native VFP under round toward zero ---------------------------------------------------

namespace {

/// Singles for the RZ cases: ordinary, +-0, denormals, inf, qNaN / sNaN, FLT_MAX and below, overflowing and
/// FLT_MIN-near magnitudes, integer bit patterns at the conversion boundaries, integral floats, short mantissas
u32 RzValue(Rng& rng) {
    const u32 sign = rng.Coin() << 31, mant = rng.Next() & 0x7fffff;
    switch (rng.Below(16)) {
    case 0: return sign;
    case 1: return sign | mant | 1;                                  // denormal
    case 2: return sign | 0x7f800000u;                               // inf
    case 3: return sign | 0x7fc00000u | (mant & 0x3fffff);           // qNaN
    case 4: return sign | 0x7f800000u | (mant & 0x3fffff) | 1;       // sNaN
    case 5: return sign | (0x7f7fffffu - rng.Below(4));              // FLT_MAX and below
    case 6: return sign | ((253 + rng.Below(2)) << 23) | mant;       // sums / products overflow
    case 7: return sign | ((1 + rng.Below(3)) << 23) | (rng.Coin() ? mant : rng.Below(4)); // near FLT_MIN
    case 8: { // integers: 2^24, 2^31, 2^32 - 1, 2^24 - 1, 0, +-2
        static constexpr u32 b[] = {0x01000000u, 0x80000000u, 0x7fffffffu, 0xffffffffu, 0x00ffffffu, 0u};
        return b[rng.Below(6)] + rng.Below(5) - 2;
    }
    case 9: return sign | ((127 + rng.Below(33)) << 23) | (mant & 0x7fff00); // 1 .. 2^32 (VCVT to integer)
    case 10: return sign | ((127 + rng.Below(8)) << 23) | (mant & 0x7f0000); // short mantissas (exact)
    default: return sign | ((127 - 20 + rng.Below(40)) << 23) | mant;
    }
}

/// S register index -> (Vx, X bit) fields at (vx_shift, x_shift)
u32 RzReg(u32 s, u32 vx_shift, u32 x_shift) {
    return ((s >> 1) << vx_shift) | ((s & 1) << x_shift);
}
u32 RzPickS(Rng& rng) {
    return rng.Below(10) < 7 ? rng.Below(16) : 16 + rng.Below(16); // bank 0 / 1 mostly, now and then 2-3
}

// single-precision forms: 3-operand (VMLA .. VDIV) and extension (Vn = opc2, bit 7 = op) words without registers
constexpr u32 rz_forms[] = {
    0x0e000a00, 0x0e000a40, 0x0e100a00, 0x0e100a40, // VMLA VMLS VNMLS VNMLA
    0x0e200a00, 0x0e200a40, 0x0e300a00, 0x0e300a40, // VMUL VNMUL VADD VSUB
    0x0e800a00,                                     // VDIV
    0x0eb00ac0, 0x0eb10a40, 0x0eb10ac0,             // VABS VNEG VSQRT (hand-back)
    0x0eb40a40, 0x0eb40ac0, 0x0eb50a40,             // VCMP VCMPE VCMP #0
    0x0eb80a40, 0x0eb80ac0,                         // VCVT.F32.U32 / .S32
    0x0ebc0a40, 0x0ebc0ac0, 0x0ebd0a40, 0x0ebd0ac0, // VCVTR / VCVT .U32 / .S32 .F32
    0x0eb00a40,                                     // VMOV.F32
};
constexpr u32 RzForms = static_cast<u32>(std::size(rz_forms));
constexpr const char* rz_form_names[RzForms] = {
    "vmla", "vmls", "vnmls", "vnmla", "vmul", "vnmul", "vadd", "vsub", "vdiv", "vabs", "vneg", "vsqrt",
    "vcmp", "vcmpe", "vcmpz", "vcvt.f32.u32", "vcvt.f32.s32", "vcvtr.u32", "vcvt.u32", "vcvtr.s32", "vcvt.s32",
    "vmov.f32"};

u32 RzOp(Rng& rng, u32 form, int cond_in = -1) {
    const u32 cond = cond_in >= 0 ? static_cast<u32>(cond_in) : rng.Below(6) == 0 ? rng.Below(15) : 0xe;
    const u32 base = rz_forms[form];
    const u32 d = RzPickS(rng), n = RzPickS(rng), m = RzPickS(rng);
    u32 w = (cond << 28) | base | RzReg(d, 12, 22) | RzReg(m, 0, 5);
    if (form < 9)
        w |= RzReg(n, 16, 7);
    if (base == 0x0eb50a40)
        w &= ~0x2fu; // VCMP #0: Vm = 0, M = 0
    return w;
}

/// Any VFP op of the mix: the single forms, VMRS APSR, the doubles (jitvdbl), an ALU op now and then
u32 RzMixOp(Rng& rng) {
    const u32 k = rng.Below(20);
    if (k < 15)
        return RzOp(rng, rng.Below(RzForms));
    if (k < 16)
        return 0xeef1fa10; // VMRS APSR_nzcv, FPSCR
    if (k < 18)
        return VfpDoubleOp(rng);
    return ArmAlu(rng, false);
}

constexpr u32 RzFz = 0x01000000u, RzDn = 0x02000000u, RzMode = 0x00c00000u;
/// plain round-to-nearest FPSCRs in RzState: only with vfprelaxed=0 (the default 3 runs VADD .. VDIV straight on the
/// FPU there: NaN / flush details differ from dyncom by design, key on or off)
bool g_rz_rn = false;

State RzState(Rng& rng) {
    State s = RandomState(rng, false, false);
    for (u32 i = 0; i < 64; i++)
        s.ext[i] = RzValue(rng);
    for (u32 i = 0; i < 4; i++) // some real doubles too
        if (rng.Coin()) {
            const u64 v = VfpDoubleValue(rng);
            const u32 d = rng.Below(32);
            s.ext[2 * d] = static_cast<u32>(v);
            s.ext[2 * d + 1] = static_cast<u32>(v >> 32);
        }
    static constexpr u32 modes[] = {
        RzMode | RzFz | RzDn, RzMode | RzFz | RzDn, RzMode | RzFz | RzDn, RzMode, RzMode | RzFz, RzMode | RzDn,
        RzMode | RzFz | RzDn | 0x00030000u,          // + LEN 3 (MGS3D)
        RzMode | RzFz | RzDn | 0x00330000u,          // + LEN 3 STRIDE 2
        RzMode | 0x00010000u,                        // + LEN 1
        0u, RzFz | RzDn, 0x00400000u, 0x00800000u,   // nearest, RP, RM
        0x00030000u};                                // nearest + LEN 3
    u32 mode;
    do
        mode = modes[rng.Below(static_cast<u32>(std::size(modes)))];
    while (!g_rz_rn && (mode & 0x00f70000u) == 0);
    s.fpscr = mode | (rng.Next() & 0xf000009fu);
    return s;
}

const Group rz_mix{"vfprz-mix", 3000, [](Rng& rng, u32) {
                       return std::make_pair(ArmLoop(rng, 1 + rng.Below(14), RzMixOp, 12), RzState(rng));
                   }};

/// one form, mostly: [form x 1-6, mixed with any VFP op] under RZ+FZ+DN or a random mode
Group RzFormGroup(const char* name, u32 cases, u32 form) {
    return Group{name, cases, [form](Rng& rng, u32) {
                     const auto gen = [form](Rng& r) { return r.Below(4) ? RzOp(r, form) : RzMixOp(r); };
                     State s = RzState(rng);
                     if (rng.Coin())
                         s.fpscr = (s.fpscr & 0xf000009fu) | RzMode | RzFz | RzDn;
                     return std::make_pair(ArmLoop(rng, 1 + rng.Below(6), gen, 12), s);
                 }};
}

/// every form x condition x NZCV: [op<cond>; B back], RZ+FZ+DN
const Group rz_cond{"vfprz-cond", RzForms * 15 * 4, [](Rng& rng, u32 index) {
                        const u32 form = index % RzForms, cond = (index / RzForms) % 15, nz = index / (RzForms * 15);
                        Program p;
                        p.words = {{p.entry, RzOp(rng, form, static_cast<int>(cond))},
                                   {p.entry + 4, ArmB(p.entry + 4, p.entry)}};
                        p.instrs = 2 * 12 + rng.Below(2);
                        State st = RzState(rng);
                        st.nzcv = ((nz * 5 + rng.Below(4)) & 15) << 28;
                        st.fpscr = (st.fpscr & 0xf000009fu) | RzMode | RzFz | RzDn;
                        return std::make_pair(p, st);
                    }};

/// Directed pairs on S2 = S4 op S6 (and VMLA's S2 accumulator): overflow to FLT_MAX, tiny, exact cancellation,
/// near cancellation, inexact, signed zeros, sNaN / qNaN / inf / denormal operands; S2's start value varies
std::pair<Program, State> RzEdgeCase(u32 index) {
    static constexpr std::pair<u32, u32> pairs[] = {
        {0x7f7fffffu, 0x7f7fffffu}, // FLT_MAX op FLT_MAX: sum overflows (RZ: FLT_MAX + OFC), product too
        {0x7f000000u, 0x40000000u}, // 2^127 op 2: product = 2^128 overflows
        {0x00800000u, 0x3f000000u}, // FLT_MIN op 0.5: product tiny (FZ: +0, UFC)
        {0x00800001u, 0x80800000u}, // FLT_MIN + ulp - FLT_MIN: tiny difference
        {0x3f800000u, 0xbf800000u}, // 1 op -1: exact cancellation (+0)
        {0x3f800001u, 0x3f800000u}, // near cancellation
        {0x3f800000u, 0x40400000u}, // 1 op 3: inexact quotient
        {0x80000000u, 0x00000000u}, // -0 op +0
        {0x80000000u, 0x80000000u}, // -0 op -0
        {0x3f800000u, 0x7f800001u}, // sNaN
        {0x7fc00001u, 0x3f800000u}, // qNaN
        {0x7f800000u, 0xff800000u}, // inf op -inf
        {0x00000001u, 0x3f800000u}, // denormal (FZ: zero, IDC)
        {0x4b800000u, 0xcb7fffffu}, // 2^24 - (2^24 - 1)
        {0x4f000000u, 0x3f800000u}, // 2^31 (integer conversions)
        {0x7f7ffffeu, 0x73800000u}, // FLT_MAX - 2 ulp + small: truncates below
        {0x3fffffffu, 0x3fffffffu}, // 2 - ulp: product rounds (RZ: down)
        {0xc1200000u, 0x3dcccccdu}, // -10 op 0.1
    };
    static constexpr u32 ops[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 15, 16, 17, 19, 10, 9};
    static constexpr u32 modes[] = {RzMode, RzMode | RzFz, RzMode | RzFz | RzDn, RzMode | RzFz | RzDn | 0x00030000u};
    const u32 np = static_cast<u32>(std::size(pairs)), no = static_cast<u32>(std::size(ops));
    const u32 mode = modes[index % 4], pi = (index / 4) % np, oi = (index / 4 / np) % no;
    Rng rng{index + 31};
    // S2 = S4 op S6 (bank 0, so LEN 3 is scalar), and the same at S10 = S12 op S14 (bank 1: a vector under LEN)
    const u32 w0 = 0xe0000000u | rz_forms[ops[oi]] | RzReg(2, 12, 22) | RzReg(6, 0, 5) |
                   (ops[oi] < 9 ? RzReg(4, 16, 7) : 0u);
    const u32 w1 = 0xe0000000u | rz_forms[ops[oi]] | RzReg(10, 12, 22) | RzReg(14, 0, 5) |
                   (ops[oi] < 9 ? RzReg(12, 16, 7) : 0u);
    Program p;
    p.words = {{CodeBase, w0}, {CodeBase + 4, w1}, {CodeBase + 8, ArmB(CodeBase + 8, CodeBase)}};
    p.instrs = 3 * 12;
    State s = RzState(rng);
    for (u32 k = 0; k < 8; k++) {
        s.ext[4 + k] = pairs[pi].first;  // S4.. S11 (the vector lanes too)
        s.ext[12 + k] = pairs[pi].first;
    }
    s.ext[6] = s.ext[14] = s.ext[15] = s.ext[8] = pairs[pi].second;
    s.ext[2] = rng.Coin() ? 0u : RzValue(rng);
    s.fpscr = mode | (rng.Next() & 0x9fu);
    return {p, s};
}
const Group rz_edge{"vfprz-edge", 4 * 18 * 15, [](Rng&, u32 index) { return RzEdgeCase(index); }};

const std::map<std::string, std::string> rz_on{{"vfprz", "1"}};
const std::map<std::string, std::string> rz_exact{{"vfprz", "1"}, {"vfprelaxed", "0"}};
const std::map<std::string, std::string> rz_plain{
    {"vfprz", "1"}, {"jitvcold", "0"}, {"jitfwd", "0"}, {"jitcb", "0"}};
const std::map<std::string, std::string> rz_off{{"vfprz", "0"}};

// MGS3D title, census .code (gprof-dis.sh mgs3d): straight VFP runs of the hot functions, loads / stores / branches
// left out (the values come from the state)
constexpr u32 mgs_2e7d4c[] = { // 0x2e7974 batch builder (vsub vsub vmul vmla vsqrt vmov cmp; vmov vsub vmla vmul)
    0xee300a61, 0xee301ac1, 0xee600a00, 0xee410a01, 0xeef10ae0, 0xee101a90, 0xe1520001,
    0xeef00a69, 0xee002a10, 0xee300a68, 0xee400a09, 0xee200a8a};
constexpr u32 mgs_166f98[] = { // 0x166f98 table sin/cos, the range loop left out (vabs vcvt.u32 vcmpe vmov uxth vmov
                               // vcvt.f32.u32 vsub vmla vmla vmrs vnegcc)
    0xeef00ac0, 0xeebc1ae0, 0xeeb40ac2, 0xee112a10, 0xe6ff2072, 0xee012a10,
    0xeeb81a41, 0xee700ac1, 0xee001aa1, 0xee401aa2, 0xeef1fa10, 0x3eb11a41};
constexpr u32 mgs_167034[] = { // 0x167028 projection setup (vdiv vmov vsub vdiv vmul vsub vdiv vmul vadd vmul)
    0xee811a02, 0xeeb00a60, 0xee320ac0, 0xee820a00, 0xee200a22, 0xee721ae1,
    0xee830a00, 0xee611a80, 0xee710aa0, 0xee200a80};

/// MGS3D-like values: angles / coordinates (normal, 2^-8 .. 2^15: S0 below the sin/cos range step), now and then
/// zero; FPSCR RZ+FZ+DN
State MgsState(Rng& rng) {
    State s = RandomState(rng, false, false);
    for (u32 i = 0; i < 64; i++) {
        const u32 sign = rng.Coin() << 31;
        s.ext[i] = rng.Below(40) == 0 ? sign : sign | ((127 - 8 + rng.Below(23)) << 23) | (rng.Next() & 0x7fffff);
    }
    s.reg[2] = 0x3f800000 | (rng.Next() & 0x7fffff);
    s.fpscr = RzMode | RzFz | RzDn | (rng.Next() & 0x10u);
    return s;
}

struct RzBlockResult {
    u64 cdp_calls, handbacks, code, instrs, jit_instrs;
    u32 differ;
};
RzBlockResult RunMgsBlock(const char* name, const u32* words, u32 n, const std::map<std::string, std::string>& keys) {
    ApplyConfig(keys);
    Harness& h = TheHarness();
    RzBlockResult r{};
    const u64 c0 = ArmJitPPC::g_stats.one_calls[ArmJitPPC::OneVfpCdpDirect], v0 = ArmJitPPC::g_stats.via_dyncom,
              k0 = ArmJitPPC::g_stats.tier1_code, i0 = ArmJitPPC::g_stats.tier1_instrs;
    h.jit_instrs = 0;
    for (u32 c = 0; c < 300; c++) {
        Rng rng{c * 7u + 5};
        Program p;
        VAddr at = p.entry;
        for (u32 i = 0; i < n; i++, at += 4)
            p.words.emplace_back(at, words[i]);
        p.words.emplace_back(at, ArmB(at, p.entry));
        p.instrs = (n + 1) * 16;
        const std::string d = h.Diff(p, MgsState(rng));
        if (!d.empty() && r.differ++ < 4)
            std::printf("DIFF %s case %u:%s\n", name, c, d.c_str());
    }
    r.cdp_calls = ArmJitPPC::g_stats.one_calls[ArmJitPPC::OneVfpCdpDirect] - c0;
    r.handbacks = ArmJitPPC::g_stats.via_dyncom - v0;
    r.code = ArmJitPPC::g_stats.tier1_code - k0;
    r.instrs = ArmJitPPC::g_stats.tier1_instrs - i0;
    r.jit_instrs = h.jit_instrs;
    return r;
}


/// Runs a group with the key on and, case by case, with the same keys but vfprz=0. Returns the cases where the key
/// changed anything (a new or a different mismatch against dyncom: must be 0). Cases where both builds differ from
/// dyncom the same way are counted in *same (pre-existing; printed)
u32 RunGroupVsOff(const Group& g, const std::map<std::string, std::string>& keys, u32 seed, u32* same) {
    auto base = keys;
    base["vfprz"] = "0";
    Harness& h = TheHarness();
    u32 changed = 0;
    *same = 0;
    for (u32 c = 0; c < g.cases; c++) {
        Rng rng{seed * 7919u + c * 104729u + 1};
        const auto [p, in] = g.make(rng, c);
        ApplyConfig(base);
        const std::string d0 = h.Diff(p, in);
        ApplyConfig(keys);
        const std::string d1 = h.Diff(p, in);
        if (d1 == d0) {
            *same += !d1.empty();
            continue;
        }
        if (changed++ < 20) {
            std::printf("DIFF %s case %u (seed %u): key off:%s\n  key on:%s\n  code:", g.name, c, seed, d0.c_str(),
                        d1.c_str());
            for (const auto& [a, v] : p.words)
                std::printf(" %08x", v);
            std::printf(" fpscr %08x\n", in.fpscr);
        }
    }
    std::string config;
    for (const auto& [k, v] : keys)
        config += " " + k + "=" + v;
    std::printf("VSOFF %-11s%s: %u cases, %u changed by the key, %u differ from dyncom the same way key off\n", g.name,
                config.c_str(), g.cases, changed, *same);
    std::fflush(stdout);
    return changed;
}

/// Emitted code of one region holding every VFP form the vfprz change touches, key off: words hashed with the
/// lis / ori immediates masked (absolute host addresses differ between builds); compared with the hash printed
/// by the same case on the build before the change
std::pair<u64, u64> KeyOffCodeHash() {
    ApplyConfig(rz_off);
    Harness& h = TheHarness();
    Program p;
    VAddr at = p.entry;
    Rng rng{4242};
    for (u32 f = 0; f < RzForms; f++)
        for (const u32 s : {2u, 10u}) { // bank 0 and bank 1 destinations
            u32 w = 0xe0000000u | rz_forms[f] | RzReg(s, 12, 22) | RzReg(s + 2, 0, 5) |
                    (f < 9 ? RzReg(s + 4, 16, 7) : 0u);
            if (rz_forms[f] == 0x0eb50a40)
                w &= ~0x2fu; // VCMP #0: Vm = 0
            p.words.emplace_back(at, w);
            at += 4;
        }
    for (const u32 w : {0xee232b04u, 0xee232b44u, 0xeeb70ac1u, 0xeeb70bc1u}) // VMUL / VNMUL.F64, VCVT both ways
        p.words.emplace_back(at, w), at += 4;
    p.words.emplace_back(at, ArmB(at, p.entry));
    p.instrs = (at - p.entry + 4) / 4 * 12;
    const u64 c0 = ArmJitPPC::g_stats.compiled, f0 = ArmJitPPC::g_stats.failed;
    h.jit_instrs = 0;
    const std::string d = h.Diff(p, RzState(rng));
    std::printf("VFPRZKEYOFF block %zu words: regions compiled %llu failed %llu, JIT ran %llu instrs, entry state %u "
                "stop %x%s\n", p.words.size(), static_cast<unsigned long long>(ArmJitPPC::g_stats.compiled - c0),
                static_cast<unsigned long long>(ArmJitPPC::g_stats.failed - f0),
                static_cast<unsigned long long>(h.jit_instrs), h.EntryState(p.entry), h.EntryStop(p.entry),
                d.empty() ? "" : " (engines differ)");
    u64 hash = 14695981039346656037ull, words = 0;
    const std::vector<u32> code = h.JitCode();
    for (const u32* w = code.data(), *end = w + code.size(); w != end; ++w, ++words) {
        const u32 op = *w >> 26;
        const u32 v = (op == 15 || op == 24) ? *w & 0xffff0000u : *w;
        hash = (hash ^ v) * 1099511628211ull;
    }
    return {hash, words};
}

} // namespace

TEST_CASE("jit_ppc diff: VFP under round toward zero, key off code (vfprz)", "[jit][vfprz][keyoff]") {
    const auto [hash, words] = KeyOffCodeHash();
    std::printf("VFPRZKEYOFF code %llu words, hash %016llx\n", static_cast<unsigned long long>(words),
                static_cast<unsigned long long>(hash));
    // aa163e4bd (before the vfprz change) printed 1190 words, hash 8e2d476bd57eaed5 for this region: key off emits
    // the same code. Pinned here so later changes that touch these forms show up (update the value with a note)
    CHECK(words == 1190);
    CHECK(hash == 0x8e2d476bd57eaed5ull);
    ApplyConfig(defaults);
}

TEST_CASE("jit_ppc diff: VFP under round toward zero (vfprz)", "[jit][vfprz]") {
    // mix and per-form groups: the key must change nothing against key off (both compared with dyncom); short
    // vector sequences (LEN 3) that already differ from dyncom key off are counted, not failed. Conditional and
    // directed edge groups: equal to dyncom outright
    u32 cases = 0, same = 0, pre_existing = 0;
    u64 calls[4];
    int i = 0;
    for (const auto* keys : {&rz_off, &rz_on, &rz_exact, &rz_plain}) {
        g_rz_rn = keys == &rz_exact;
        const u64 c0 = ArmJitPPC::g_stats.one_calls[ArmJitPPC::OneVfpCdpDirect];
        const u32 mix_bad = RunGroup(rz_mix, *keys, 21);
        calls[i++] = ArmJitPPC::g_stats.one_calls[ArmJitPPC::OneVfpCdpDirect] - c0;
        if (keys == &rz_off) {
            pre_existing += mix_bad;
        } else {
            CHECK(RunGroupVsOff(rz_mix, *keys, 21, &same) == 0);
            pre_existing += same;
        }
        CHECK(RunGroup(rz_cond, *keys, 22) == 0);
        CHECK(RunGroup(rz_edge, *keys, 23) == 0);
        cases += rz_mix.cases + rz_cond.cases + rz_edge.cases;
        if (keys == &rz_on || keys == &rz_exact) {
            for (u32 f = 0; f < RzForms; f++) {
                const Group g = RzFormGroup(rz_form_names[f], 400, f);
                INFO(rz_form_names[f]);
                CHECK(RunGroupVsOff(g, *keys, 30 + f, &same) == 0);
                pre_existing += same;
                cases += g.cases;
            }
        }
    }
    std::printf("VFPRZ mix JitVfpCdp calls: off %llu, on %llu, exact %llu, plain %llu\n",
                static_cast<unsigned long long>(calls[0]), static_cast<unsigned long long>(calls[1]),
                static_cast<unsigned long long>(calls[2]), static_cast<unsigned long long>(calls[3]));
    CHECK(calls[1] * 5 < calls[0] * 4); // the native paths really ran under RZ (the mix also holds vector modes,
                                        // NaN / infinity / denormal inputs and VSQRT: those stay handed back)
    CHECK(calls[2] * 5 < calls[0] * 4);
    // ARM blocks and the earlier VFP groups with the key on: unchanged
    CHECK(RunGroup(arm_alu, rz_on, 24) == 0);
    CHECK(RunGroup(vfp_dbl, rz_exact, 25) == 0);
    CHECK(RunGroup(vfp_edge, rz_exact, 25) == 0);
    CHECK(RunGroup(vfp_mov, rz_on, 26) == 0);
    cases += arm_alu.cases + vfp_dbl.cases + vfp_edge.cases + vfp_mov.cases;
    std::printf("VFPRZ %u cases; %u differ from dyncom identically with the key off (pre-existing)\n", cases,
                pre_existing);
    ApplyConfig(defaults);
}

TEST_CASE("jit_ppc diff: MGS3D VFP blocks under RZ (vfprz)", "[jit][vfprz][mgs3d]") {
    struct B {
        const char* name;
        const u32* words;
        u32 n;
    };
    const B blocks[] = {{"mgs-2e7d4c", mgs_2e7d4c, static_cast<u32>(std::size(mgs_2e7d4c))},
                        {"mgs-166f98", mgs_166f98, static_cast<u32>(std::size(mgs_166f98))},
                        {"mgs-167034", mgs_167034, static_cast<u32>(std::size(mgs_167034))}};
    for (const B& b : blocks) {
        const RzBlockResult off = RunMgsBlock(b.name, b.words, b.n, rz_off);
        const RzBlockResult on = RunMgsBlock(b.name, b.words, b.n, rz_on);
        CHECK(off.differ == 0);
        CHECK(on.differ == 0);
        std::printf("VFPRZMGS %s (%u words): JitVfpCdp calls per JIT guest instr off %.3f (%llu / %llu) -> on %.3f "
                    "(%llu / %llu); hand-backs compiled %llu -> %llu; PPC words per guest instr %.1f -> %.1f\n",
                    b.name, b.n, double(off.cdp_calls) / double(std::max<u64>(off.jit_instrs, 1)),
                    static_cast<unsigned long long>(off.cdp_calls), static_cast<unsigned long long>(off.jit_instrs),
                    double(on.cdp_calls) / double(std::max<u64>(on.jit_instrs, 1)),
                    static_cast<unsigned long long>(on.cdp_calls), static_cast<unsigned long long>(on.jit_instrs),
                    static_cast<unsigned long long>(off.handbacks), static_cast<unsigned long long>(on.handbacks),
                    double(off.code) / 4.0 / double(std::max<u64>(off.instrs, 1)),
                    double(on.code) / 4.0 / double(std::max<u64>(on.instrs, 1)));
        CHECK(on.cdp_calls < off.cdp_calls);
    }
    ApplyConfig(defaults);
}
#endif // CITRA_JIT_PPC32
