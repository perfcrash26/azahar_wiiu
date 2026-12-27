// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The translator: ARM instructions of one region -> PowerPC code. One Compiler per region compile
// (regions/compile.cpp). Its methods live by instruction family in translate/*.cpp:
//   compiler.cpp       instruction entry, conditions, prologue / epilogue, out-of-line slow paths
//   guest_cache.cpp    guest registers and flags cached in host registers
//   alu.cpp            data processing, multiplies, extends, flags
//   branch.cpp         branches and region exits
//   load_store.cpp     LDR / STR / LDRH ..., LDM / STM
//   memory_access.cpp  the memory access itself: page-table or fastmem path, slow-path calls
//   vfp_data.cpp       VFP data processing and moves
//   vfp_load_store.cpp VLDR / VSTR / VLDM / VSTM
//   handback.cpp       instructions run by dyncom's handlers (incl. exclusive access and CP15)

#pragma once

#include <algorithm>
#include <array>
#include <initializer_list>
#include <utility>
#include <vector>
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/options.h"
#include "core/arm/dyncom/jit_ppc/translate/abi.h"

namespace ArmJitPPC {


enum class Result { Unsupported, Next, Ended };

// Internal linkage and inline member functions, so GCC inlines them as when they were defined in
// the class (the out-of-line build compiled regions measurably slower): translate/*.cpp and
// regions/compile.cpp build as one translation unit (UNITY_GROUP azahar_jit_translator in
// src/core/CMakeLists.txt).
namespace {

class Compiler {


public:
    Compiler(Emitter& e, const Offsets& o) : e(e), o(o) {
        fixed = g_fixed & ((1u << GuestCount) - 1);
        kfixed = static_cast<u32>(__builtin_popcount(fixed));
        Forget();
    }

    // u32 region(ARMul_State* cpu, u32 budget): returns the instructions it ran (regions it
    // links to included). Linked regions enter at their body, after this.
    // C2b (battery key jitcold): memory slow paths out of line, after the epilogue, so the fast
    // path falls through. bc reaches +-32 KB: Compile ends a region at ColdRegionWords and
    // at most ColdMax stubs are deferred (the rest stay inline).
    static constexpr u32 ColdRegionWords = 3500, ColdMax = 64;
    struct Cold {
        std::array<u32*, 6> from{};
        u32* back;
        u32 pc, width;
        bool write;
        u32 reg; // value register: the loaded value's destination, or the stored value's source
        u32* site = nullptr; // fastmem: the window access this stub redoes after a fault
        u32 vfp_inst = 0;    // jitvcold: a VFP fallback (dyncom's routine for this instruction)
    };
    std::vector<Cold> cold;
    const u32* region_start = nullptr;
    bool Deferrable() const {
        return g_cold && !recording && region_start && cold.size() < ColdMax &&
               e.Ptr() - region_start < static_cast<std::ptrdiff_t>(ColdRegionWords + InstrReserveWords);
    }
    /// The VFP fallback (dyncom's routine for inst) for these branches; jitvcold: out of line, so
    /// the fast paths of consecutive VFP instructions stay contiguous in the cache
    inline void VfpFallback(std::initializer_list<u32*> from, u32 inst);
    inline void EmitCold();

    inline void Prologue(u32 pages);

    inline void Epilogue();

    /// Leaves for a known ARM target: a 3-word stub that Jit::Link later turns into a budget
    /// check and a jump into the target region, then (until then, or when the budget is short)
    /// PC = target and return.
    inline void ExitTo(u32 target);
    /// Leaves after an indirect branch (PC already set)
    inline void ExitIndirect();
    u32* dispatcher = nullptr;

    // --- guest state cache: ARM r0-r14 and N/Z/C/V live in r14-r25 within a region. Loaded on
    // first use, written back on every exit path and before dyncom runs an instruction.
    // Conditional instructions run uncached (flushed first), so both paths agree at the join.
    static constexpr u32 F_N = 16, F_Z = 17, F_C = 18, F_V = 19, GuestCount = 20, PoolMax = 12;
    // jitfmreg: the fastmem base lives in r25 (the last pool register), so the pool is 11
    u32 pool = PoolMax;
    bool fm_reg = false;
    s8 host[GuestCount];
    bool dirty[GuestCount];
    s8 owner[PoolMax];
    u32 victim = 0;
    bool caching = true;
    // Dry run of a conditional instruction: records the guest state it touches, emits nothing
    bool recording = false;
    u32 used = 0;
    u32 pinned = 0;

    // Compile-time cache state, for code with two paths that make the same cache operations in
    // the same order (both end in the same state)
    struct CacheState {
        s8 host[GuestCount];
        bool dirty[GuestCount];
        s8 owner[PoolMax];
        u32 victim;
        bool operator==(const CacheState& b) const {
            return std::equal(std::begin(host), std::end(host), std::begin(b.host)) &&
                   std::equal(std::begin(dirty), std::end(dirty), std::begin(b.dirty)) &&
                   std::equal(std::begin(owner), std::end(owner), std::begin(b.owner)) &&
                   victim == b.victim;
        }
    };
    inline CacheState SaveCache() const;
    inline void RestoreCache(const CacheState& c);

    // C5 (battery key c5=<mask of guest ids>): these guest registers/flags keep one slot each
    // (slots 0..kfixed-1, in id order) across linked regions and the dispatcher. Loaded by the
    // prologue, stored by the epilogue (back to C++); around code that uses the CPU state in
    // memory (uncached instructions, dyncom hand-backs) stored first and reloaded after.
    u32 fixed = 0, kfixed = 0;
    bool IsFixed(u32 g) const {
        return (fixed >> g) & 1;
    }
    inline void Forget();
    inline void LoadFixed();
    inline void StoreFixed();
    s32 Off(u32 g) const {
        return g < 16 ? o.reg[g] : g == F_N ? o.n : g == F_Z ? o.z : g == F_C ? o.c : o.v;
    }
    /// jithoist: load these guest registers (in order) into the cache now, at most what leaves the
    /// pool room conditional instructions need
    inline void Preload(const u8* regs, u32 count);
    inline u32 HostReg(u32 g, bool load);
    inline void Load(u32 g, u32 dst);
    inline void Store(u32 src, u32 g);
    /// Emits the stores of dirty cached state (the compile-time state is left as it is); the C5
    /// fixed registers stay in their slots (all = true: stored too, for code that reads memory)
    inline void WriteBack(bool all = false);
    inline void Flush();

    std::vector<std::pair<u32*, u32>> links;

    std::vector<u32*> to_epilogue;

    void SetPC(u32 value) {
        e.LoadImm(R4, value);
        e.STW(R4, CPU, o.reg[15]);
    }

    /// Classes that run through dyncom's own handler (JitRunOne) inside a region: they never
    /// branch, and the handler checks the condition itself
    static inline bool ViaDyncom(u32 inst);

    /// OneClass of an instruction ViaDyncom accepted (same tests, same order)
    static inline u32 OneClassOf(u32 inst);

    /// Of ViaDyncom's instructions, what JitRunFast does: LDREX / STREX up to a word, MRC / MCR p15
    static inline bool FastOne(u32 inst);

    inline void RunViaDyncom(u32 pc, u32 offset, u32 inst);

    /// jitsvc: SVC 0x28 inside the region: JitSvcTick(cpu, instructions run so far, this one included)
    inline void SvcTick();
    // jitsvc: the addi after each SVC's subf (patched to index + 1 - n once n is known)
    std::vector<std::pair<u32*, u32>> svc_fixups;

    /// Emits one ARM instruction at pc, or nothing when it isn't supported.
    inline Result Instr(u32 inst, u32 pc);

    // A conditional, non-branching instruction with its guest state cached: a dry run finds the
    // registers and flags it touches, they are loaded (and pinned) before the condition check,
    // so the skip path and the executed path leave the cache in the same state
    inline Result CachedConditional(u32 inst, u32 pc, u32 cond);

    // J0 (battery key jitcb): a conditional B/BL/BX/BLX tests the cached flags; the taken and the
    // not-taken path each leave from the same compile-time cache state (no flush, no flag reload
    // from memory, and the C5 fixed registers stay in their slots)
    // jitsb: index of the instruction being compiled in its region, and the taken exits that
    // give back budget (patched to n - (index + 1) once the region's length n is known)
    u32 cur_index = 0;
    std::vector<std::pair<u32*, u32>> budget_fixups;

    inline Result CachedBranch(u32 inst, u32 pc, u32 cond);

    static inline u32 CondFlags(u32 cond);

    inline u32* CondSkipCached(u32 cond);

    inline Result InstrBody(u32 inst, u32 pc, u32 cond);

    // --- jitthumb (translate/thumb.cpp): a Thumb region. Branches are compiled here; every other
    // instruction goes through dyncom's Thumb -> ARM table (TranslateThumbInstruction) and the ARM
    // paths above, with Thumb's PC reads (pc + 4; word-aligned for literals) and exits keyed pc | 1
    bool thumb = false;
    /// PC as an operand: dyncom's CHECK_READ_REG15 (ARM pc + 8, Thumb pc + 4)
    u32 PcRead(u32 pc) const {
        return thumb ? (pc & ~1u) + 4 : pc + 8;
    }
    /// PC as a load/store base: CHECK_READ_REG15_WA (word-aligned)
    u32 PcReadAligned(u32 pc) const {
        return (pc & ~3u) + (thumb ? 4 : 8);
    }
    /// One Thumb instruction (word: the aligned word holding it). arm: its ARM equivalent when it
    /// has one (for a hand-back to dyncom when the result is Unsupported), else 0
    inline Result ThumbInstr(u32 word, u32 pc, u32& arm);
    // a BL / BLX prefix just compiled (BL1): its PC and the LR it set, for a constant target
    u32 bl_prefix_pc = 0, bl_prefix_lr = 0;
    inline Result ThumbCondBranch(u32 cond, u32 target, u32 next);
    inline Result ThumbBranchExchange(u32 rm, bool link, u32 pc);
    inline Result ThumbLongBranch(u32 t, u32 pc, bool to_arm);

private:
    // --- what is supported (checked before anything is emitted) ---
    static bool IsMovePC(u32 inst) {
        return (inst & 0x0ffffff0) == 0x01a0f000 && Bits(inst, 0, 3) != 15 && (inst >> 28) != 0xf;
    }

    // MUL/MLA and UMULL/SMULL (no PC operands)
    static inline bool IsMultiply(u32 inst);

    inline void Multiply(u32 inst);

    inline bool Supported(u32 inst) const;

    inline bool DataProcessingSupported(u32 inst) const;

    inline bool ExtraLoadStoreSupported(u32 inst) const;

    inline bool LoadStoreSupported(u32 inst) const;

    // VLDR/VSTR, and VLDM/VSTM (incl. VPUSH/VPOP) in the IA and DB! forms: words to or from
    // consecutive ExtReg entries, as dyncom's handlers do them (little-endian mode)
    inline bool VfpLoadStoreSupported(u32 inst) const;

    // VFP data processing that dyncom runs as cpdo + exception update (VFPv2 opcodes only; not
    // VMOV register/immediate, which have their own handlers)
    static inline bool VfpCdpSupported(u32 inst);

    // Single-precision VADD/VSUB/VMUL/VNMUL/VDIV natively when FPSCR is plain (no vector length/stride,
    // round to nearest) and the operands and the result are normal numbers: then PowerPC's
    // single-precision result is the IEEE one dyncom's soft float computes, and its FI bit says
    // whether to raise IXC. Anything else goes through JitVfpCdp (exact) with the inputs untouched.
    // VMOV register (dyncom's VMOVR: one register, single or double, whatever FPSCR.LEN says) and
    // single-precision VABS/VNEG (cpdo's fabs/fneg: sign-bit operations, no exceptions; native
    // only for a scalar FPSCR, else cpdo for the short vector)
    static inline bool VfpBitsSupported(u32 inst);

    inline void VfpBits(u32 inst);

    static inline bool VfpFastSupported(u32 inst);

    inline void VfpFast(u32 inst);
    // vfprz: the checked body of VfpFast (exact; RN or RZ, bank-0 destinations ignore LEN / STRIDE)
    inline void VfpFastChecked(u32 inst);
    // vfprz: guest FPSCR (loaded into r4) -> nearest / toward zero fall through, anything else the returned branch
    // (translate/vfp_rz.h Gate); scalar: LEN / STRIDE ignored
    inline u32* VfpModeGate(bool scalar);
    // the rounding instruction `op`: as it is (key off), else twice: the host FPSCR[RN] set to toward zero around
    // it when the guest FPSCR (r4) has RMode = RZ
    template <typename F>
    void VfpRounded(F op);

    // VMLA/VMLS/VNMLS/VNMLA.F32 (dyncom's multiply_accumulate: a = +-d, p = +-(n*m), a + p rounded
    // once; bit 20 negates d, bit 6 the product), natively in the two exact cases (plain FPSCR,
    // operands normal or +-0):
    // - a zero factor: p = +-0, so the result is a, or for a zero a the IEEE sum of two zeros
    //   (that zero if the signs agree, else +0); integer code, no exceptions
    // - a zero accumulator, normal factors: dyncom's add of a zero passes the jammed product
    //   through, so the result is its VMUL (fmuls for a normal result, IXC from FPSCR[FI])
    // All-normal operands: JitVmlaNormal, dyncom's steps in plain C (exact, no native form).
    // Anything else goes to JitVfpCdp with the inputs untouched.
    static inline bool VfpMlaSupported(u32 inst);

    inline void VfpMla(u32 inst);
    inline void VfpMlaFused(u32 inst, s32 sd, s32 sn, s32 sm, bool neg_acc, bool neg_product);
    inline u32* VfpMlaHardware(s32 sd, s32 sn, s32 sm, bool neg_acc, bool neg_product, std::vector<u32*>& slow);

    // VCVT.F32.S32/U32 Sd, Sm (dyncom's fsito/fuito: the integer rounded once by FPSCR's mode,
    // IXC when inexact, never denormal), natively for round to nearest: the integer exactly as a
    // double (2^52 magic), then frsp (round to nearest, FPSCR[FI] when inexact)
    static inline bool VfpCvtSupported(u32 inst);

    inline void VfpCvt(u32 inst);

    // VCVT.S32/U32.F32 Sd, Sm toward zero (dyncom's ftosiz/ftouiz: truncation, IXC for a
    // fraction, IOC from 2^31 up, IDC for a denormal), natively for +-0 and normal inputs below
    // 2^31 (U32: no sign bit): fctiwz, with IXC from FPSCR[FI]
    static inline bool VfpCvtToIntSupported(u32 inst);

    inline void VfpCvtToInt(u32 inst);

    // VCMP(E).F32 Sd, Sm / #0: dyncom's vfp_compare on anything but a NaN is an integer compare of
    // the bit patterns (+-0 equal, no flush, no exceptions) that sets FPSCR NZCV; a NaN goes to
    // JitVfpCdp (C+V and IOC)
    static inline bool VfpCmpSupported(u32 inst);

    inline void VfpCmp(u32 inst);

    // VMOV Rt <-> Sn and VMRS from FPSCR (Rt, or APSR_nzcv): bit moves, as dyncom's VMOVBRS and
    // VMRS handlers do them
    // jitvdbl: VMUL/VNMUL.F64 (dyncom's fmul/fnmul: one IEEE rounding, the sign flipped for VNMUL)
    // and VCVT.F64.F32 (exact) / VCVT.F32.F64 (one rounding), natively for a plain FPSCR and
    // normal or +-0 operands with a result that is +-0 by construction or normal above the lowest
    // binade (there FZ's flush of a value that rounds up to the minimum differs); IXC from
    // FPSCR[FI]. Anything else goes to JitVfpCdp with the inputs untouched.
    static inline bool VfpDoubleSupported(u32 inst);

    inline void VfpDouble(u32 inst);


    static inline bool VfpMoveSupported(u32 inst);

    inline void VfpMove(u32 inst);

    // jitvmovrr: VMOV Dm <-> Rt, Rt2 and VMOV Sm, Sm+1 <-> Rt, Rt2 (dyncom's VMOVBRRD / VMOVBRRSS:
    // word moves; Rt, Rt2 not PC, distinct when they are written; Sm below S31)
    inline bool VfpMoveRRSupported(u32 inst) const;

    inline void VfpMoveRR(u32 inst);


    static inline u32 VfpFirstWord(u32 inst);

    inline void VfpLoadStore(u32 inst, u32 pc);

    inline bool BlockTransferSupported(u32 inst) const;

    // --- registers and flags ---
    inline void LoadReg(u32 dst, u32 r, u32 pc);
    void StoreReg(u32 src, u32 r) {
        Store(src, r);
    }
    // C8h (jitfwd): a guest register's cached host register as a source operand (pinned while
    // the instruction runs; the caller restores `pinned`), or tmp loaded the usual way
    bool Fwd() const {
        return g_fwd && caching;
    }
    // (pin = false: used right away, before any other cache operation; LDM/STM lists are too
    // long to pin every register)
    inline u32 Src(u32 r, u32 pc, u32 tmp, bool pin = true);
    // ...and as the destination: written directly (marked dirty), or tmp for Done to store
    inline u32 Dst(u32 g, u32 tmp, bool load = false, bool pin = true);
    inline void Done(u32 g, u32 reg);
    inline void StoreNZ(u32 result);
    // Carry flag (0/1) -> XER[CA]
    inline void CarryIn();
    // XER[CA] -> dst (0/1)
    inline void CarryOut(u32 dst);

    /// Branches over the instruction when the condition fails; nullptr for AL.
    inline u32* CondSkip(u32 cond);

    // --- instructions ---
    inline Result Branch(u32 inst, u32 pc, u32 cond);

    inline Result BranchExchange(u32 inst, u32 pc, u32 cond);

    inline void Body(u32 inst, u32 pc);

    inline void Extend(u32 inst);

    // jitmedia (translate/media.cpp): ARMv6 media ops as SWAR on the cached registers (media_swar.h); GE in CPSR
    inline bool MediaSupported(u32 inst) const;
    inline void Media(u32 inst, u32 pc);
    /// CPSR GE3..0 = bit 7 of each byte of m (inverted: xoris)
    inline void EmitGeBytes(u32 m, bool invert);
    /// CPSR GE1:0 = bit 16 of lo, GE3:2 = bit 16 of hi (inverted: xoris)
    inline void EmitGeHalves(u32 lo, u32 hi, bool invert);

    /// The shifter operand into out, and its carry-out into carry when wanted.
    /// Operand 2 of a data-processing instruction; returns the register holding it (`out`, or
    /// with jitfwd the cached register of an unshifted Rm)
    inline u32 ShifterOperand(u32 inst, u32 pc, u32 out, bool want_carry, u32 carry);
    inline u32 RegShiftOperand(u32 inst, u32 pc, u32 out, bool want_carry, u32 carry);

    inline void DataProcessing(u32 inst, u32 pc);

    // C1 (battery key jitldm): one check for a run of `words` word transfers from MADDR: aligned,
    // inside one page, page mapped -> r6 = host address of the first word. Else the branches in
    // `slow`, bound by the caller to the per-word path (EmitRead/EmitWrite, the same checks per
    // word). Clobbers r0, r6, r7.

    inline void FastRunCheck(u32 words, std::vector<u32*>& slow);

    // Address in r5 -> value in dst (default r8; width 4/2/1, zero-extended); clobbers r0, r3-r12
    // (a dst among the cached registers survives the slow path's call: they are callee-saved)
    // Page-table lookup + alignment check for an access at r5: r6 = page pointer, r7 = offset;
    // branches to the slow path returned in slow1/slow2 (slow2 only for width > 1)
    inline void LookupChecks(u32 width, u32*& slow1, u32*& slow2);

    // C4 fastmem (window on): one rlwinm. tests the alignment bits and the two top address bits
    // (rotated into the low bits; the window covers 0-0x3FFFFFFF), r6 = window base (128 KB-aligned:
    // one lis). The access is then base + address; an unmapped block faults (DSI -> slow stub).
    inline bool FastmemOn(u32 pc) const;
    // Returns the index register for the access. jitfmmask: r0 = address & 0x3FFFFFFF, no branch
    // (misaligned byte-reversed accesses are handled by Espresso, pa22; a page-crossing one into an
    // unmapped block faults like any other -> the slow stub redoes it whole). The slow stub stays
    // reachable through the fault site only.
    inline u32 FastmemCheck(u32 width, u32*& slow1, u32*& slow2);

    // jitfmchk: page-table access for r5 (r6 = page pointer, r7 = offset; clobbers r0, r6, r7, cr0), the
    // same checks as LookupChecks. Branches to to_slow1 (no host pointer) / to_slow2 (misaligned)
    inline void CheckedAccess(u32 width, bool write, u32 reg, u32*& to_slow1, u32*& to_slow2);
    // A fastmem site's stub entry (inline slow paths): registers the site; with jitfmchk a checked
    // access first, returning its branch past the slow path (bind it after the slow path)
    inline u32* SiteEntry(u32* site, u32 pc, u32 width, bool write, u32 reg);

    inline void EmitRead(u32 width, u32 pc, u32 dst = R8);

    // Address in r5, value in src (default r8)
    inline void EmitWrite(u32 width, u32 pc, u32 src = R8);

    // Base (r4) and offset (r10) -> address in r5, writeback done (dyncom's get_addr)
    inline void Address(u32 inst, u32 pc, bool have_offset_reg, u32 imm_offset);

    // C2a (battery key jitldcount): run-time count of single loads/stores by base register: SP,
    // PC (literal), another register first used as a base in this region, or one used before
    // (a page-pointer reuse candidate); x2 for loads/stores. Clobbers r11, r12.
    u32 base_seen = 0;
    inline void CountLdSt(u32 inst);

    inline void LoadStore(u32 inst, u32 pc);

    inline void ExtraLoadStore(u32 inst, u32 pc);

    // LDM/STM (dyncom: address and writeback first, then the transfers)
    inline void BlockTransfer(u32 inst, u32 pc);

    Emitter& e;
    const Offsets& o;
};

} // namespace

} // namespace ArmJitPPC
