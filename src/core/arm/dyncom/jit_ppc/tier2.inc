// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Tier-2 JIT (battery key tier2=1), milestone 2a: a PowerPC backend for dynarmic's A32 IR.
// Included by arm_jit.cpp inside its anonymous namespace, after class Compiler, whose region ABI,
// guest-state cache (ARM r0-r14 and N/Z/C/V in r14-r25), exits, links and memory paths it reuses.
// A block runs only when every IR op and its terminal are supported here; otherwise the tier-1
// compiler builds the region as before. dyncom stays the reference: same flags format (0/1 per
// flag), same BX rule (PC = target & ~1), same budget contract (a region accounts its instructions).

// (dynarmic's headers are included at the top of arm_jit.cpp, outside any namespace)

namespace Dyn = Dynarmic;
using DOp = Dynarmic::IR::Opcode;

struct Tier2Callbacks final : Dyn::A32::TranslateCallbacks {
    ARMul_State* cpu = nullptr;
    std::optional<std::uint32_t> MemoryReadCode(Dyn::A32::VAddr vaddr) override {
        return cpu->memory.Read32(vaddr);
    }
    bool PreCodeReadHook(bool, Dyn::A32::VAddr, Dyn::A32::IREmitter&) override {
        return true;
    }
    void PreCodeTranslationHook(bool, Dyn::A32::VAddr, Dyn::A32::IREmitter&) override {}
    std::uint64_t GetTicksForCode(bool, Dyn::A32::VAddr, std::uint32_t) override {
        return 1; // CycleCount() = guest instructions, dyncom's unit
    }
};

/// Tier 2's FP slow path: dyncom's own routine for a scalar VADD/VSUB/VMUL.F32 S0, S1, S2 on the
/// values a and b (S0-S2 and FPSCR's LEN/STRIDE saved and restored around it), so results and
/// FPSCR exception flags are dyncom's exactly
u32 Tier2VfpSlow(ARMul_State* cpu, u32 inst, u32 a, u32 b) {
    const u32 s0 = cpu->ExtReg[0], s1 = cpu->ExtReg[1], s2 = cpu->ExtReg[2];
    constexpr u32 vec = 0x00370000; // LEN, STRIDE: dynarmic already split vector ops
    const u32 fpscr = cpu->VFP[VFP_FPSCR];
    cpu->VFP[VFP_FPSCR] = fpscr & ~vec;
    cpu->ExtReg[1] = a;
    cpu->ExtReg[2] = b;
    JitVfpCdp(cpu, inst);
    const u32 r = cpu->ExtReg[0];
    cpu->ExtReg[0] = s0;
    cpu->ExtReg[1] = s1;
    cpu->ExtReg[2] = s2;
    cpu->VFP[VFP_FPSCR] = (cpu->VFP[VFP_FPSCR] & ~vec) | (fpscr & vec);
    return r;
}

/// Tier 2's VCMP(E).F32 slow path (NaNs, denormals): dyncom's routine on S1, S2; returns the
/// NZCV it put in FPSCR (exception flags stay set)
u32 Tier2VfpCmpSlow(ARMul_State* cpu, u32 inst, u32 a, u32 b) {
    Tier2VfpSlow(cpu, inst, a, b);
    return cpu->VFP[VFP_FPSCR] & 0xf0000000u;
}

class Tier2 {
public:
    Tier2(Compiler& c, Emitter& e, const Offsets& o) : c(c), e(e), o(o) {}

    // Value slots in the frame (spilled IR values); FrameSize leaves room for them
    static constexpr s32 SlotBase = 96;
    // the last 8 words: the pool registers around a cold call (6), the FP operands (2)
    static constexpr u32 SlotCount = (FrameSize - SlotBase) / 4 - 8;
    static constexpr s32 SaveBase = SlotBase + 4 * static_cast<s32>(SlotCount);
    static constexpr s32 FpA = SaveBase + 24, FpB = SaveBase + 28;

    /// A memory access's slow path, emitted after the region's last block (nullDC's cold paths)
    struct Cold {
        u32* from[4] = {};
        u32* done = nullptr;
        u32 pc = 0, width = 0, addr = 0, value = 0, dest = 0, live = 0; // live: PoolRegs bits
        bool write = false;
        u32 fp_inst = 0; // nonzero: an FP op's slow path (dyncom's routine on FpA/FpB)
        bool fp_cmp = false; // VCMP: the result is FPSCR's NZCV
    };
    std::vector<Cold>* colds = nullptr;
    void SetColds(std::vector<Cold>* v) {
        colds = v;
    }

    /// Every op and the terminal are supported (dry check, emits nothing). Misses are counted
    /// per first unsupported opcode (OpcodeCount = an unsupported terminal) for MissReport.
    static inline u32 misses[Dyn::IR::OpcodeCount + 1] = {};
    // Words emitted per category since the last report (code-quality breakdown)
    enum WordCat : u32 { WReg, WFlags, WAlu, WMem, WOther, WCond, WTerm, WCold, WCatCount };
    static inline u64 words[WCatCount] = {};
    static inline u64 words_instrs = 0;
    static WordCat CatOf(DOp op) {
        switch (op) {
        case DOp::A32GetRegister: case DOp::A32SetRegister:
        case DOp::A32GetExtendedRegister32: case DOp::A32SetExtendedRegister32: return WReg;
        case DOp::A32SetCpsrNZCV: case DOp::A32SetCpsrNZCVRaw: case DOp::A32SetCpsrNZ:
        case DOp::A32SetCpsrNZC: case DOp::A32GetCFlag: case DOp::GetNZCVFromOp:
        case DOp::GetNZFromOp: case DOp::GetCarryFromOp: case DOp::GetOverflowFromOp: return WFlags;
        case DOp::A32ReadMemory8: case DOp::A32ReadMemory16: case DOp::A32ReadMemory32:
        case DOp::A32WriteMemory8: case DOp::A32WriteMemory16: case DOp::A32WriteMemory32: return WMem;
        case DOp::A32BXWritePC: case DOp::Void: case DOp::Identity: case DOp::PushRSB: return WOther;
        default: return WAlu;
        }
    }
    static bool Supported(const Dyn::IR::Block& block) {
        for (const auto& inst : block)
            if (!OpSupported(inst)) {
                misses[static_cast<size_t>(inst.GetOpcode())]++;
                return false;
            }
        if (!TerminalSupported(block.GetTerminal())) {
            misses[Dyn::IR::OpcodeCount]++;
            return false;
        }
        return true;
    }

    /// Where a block hands over to the next block of the same region (the instruction after it)
    struct Flow {
        bool term = false; // the terminal continues (sequential link, or one side of an If)
        bool fail = false; // a failed block condition continues (skipped the whole block)
    };
    static Flow Continues(const Dyn::IR::Block& block) {
        Flow f;
        const u32 end = Dyn::A32::LocationDescriptor{block.EndLocation()}.PC();
        f.term = IsSeqLink(Unwrap(block.GetTerminal()), end);
        if (const auto* i = boost::get<Dyn::IR::Term::If>(&Unwrap(block.GetTerminal())))
            f.term = IsSeqLink(Unwrap(i->then_), end) || IsSeqLink(Unwrap(i->else_), end);
        if (block.GetCondition() != Dyn::IR::Cond::AL) {
            const Dyn::A32::LocationDescriptor fail{block.ConditionFailedLocation()};
            f.fail = !fail.TFlag() && fail.PC() == end &&
                     block.ConditionFailedCycleCount() == block.CycleCount();
        }
        return f;
    }

    /// Emits one block of a region. prefix = instructions of the region before it, total = the
    /// region's instructions (charged at entry); every exit gives back what did not run.
    /// to_next collects jumps to the next block's start (the caller binds them); the guest
    /// cache is empty on every such path. False: give up (tier 1 builds the region).
    bool EmitBlock(Dyn::IR::Block& block, bool last, u32 prefix, u32 total,
                   std::vector<u32*>& to_next) {
        const u32 n = static_cast<u32>(block.CycleCount());
        const Flow flow = last ? Flow{} : Continues(block);
        const auto cond = static_cast<u32>(block.GetCondition());
        c.pinned = 0;
        FindFusedFlags(block);
        u32* mark = e.Ptr();
        u32* skip = nullptr;
        if (cond != static_cast<u32>(Dyn::IR::Cond::AL)) {
            u32 written = 0;
            const u32 need = CondNeed(block, cond, written);
            if ((g_tier2_opt & 0x800) && need && __builtin_popcount(need) <= 8) {
                // cached: what the block touches is loaded and pinned before the check, written
                // state marked dirty, so both paths leave the same cache (tier 1's CachedConditional)
                cond_cached = true;
                c.pinned = need;
                for (u32 g = 0; g < Compiler::GuestCount; g++)
                    if (need & (1u << g))
                        c.HostReg(g, true);
                for (u32 g = 0; g < Compiler::GuestCount; g++)
                    if (written & (1u << g))
                        c.dirty[g] = true;
                Snapshot(snap);
                skip = c.CondSkipCached(cond);
            } else {
                c.Flush();
                skip = c.CondSkip(cond);
            }
            if (!skip)
                return false;
        }
        words[WCond] += static_cast<u64>(e.Ptr() - mark);
        for (auto& inst : block) {
            mark = e.Ptr();
            if (!EmitInst(inst))
                return false;
            if (!FusedFlagsAfter(inst))
                return false;
            words[CatOf(inst.GetOpcode())] += static_cast<u64>(e.Ptr() - mark);
        }
        c.pinned = 0; // every alias is dead after the last op
        mark = e.Ptr();
        SpillAll();
        refund = total - prefix - n;
        const u32 end = Dyn::A32::LocationDescriptor{block.EndLocation()}.PC();
        const Dyn::IR::Terminal& term = Unwrap(block.GetTerminal());
        if (flow.term) {
            if (const auto* i = boost::get<Dyn::IR::Term::If>(&term)) {
                c.Flush();
                u32* other = c.CondSkip(static_cast<u32>(i->if_)); // taken when the If is false
                if (!other)
                    return false;
                if (IsSeqLink(Unwrap(i->then_), end)) {
                    to_next.push_back(e.B());
                    e.Bind(other);
                    c.Forget();
                    if (!EmitTerminal(i->else_))
                        return false;
                } else {
                    if (!EmitTerminal(i->then_))
                        return false;
                    e.Bind(other);
                    c.Forget();
                    to_next.push_back(e.B());
                }
            } else if (skip && cond_cached && flow.fail && SameCache(snap) && (g_tier2_opt & 0x1000)) {
                // both paths reach the next instruction with the same cache: the skip just
                // jumps past the body, nothing is flushed and the next block keeps the cache
                e.Bind(skip);
                skip = nullptr;
            } else if (skip) {
                // the skip path is emitted next: jump over it, with nothing cached (the paths
                // that join at the next block all have an empty cache)
                c.Flush();
                to_next.push_back(e.B());
            }
            // else: plain fall-through into the next block, cache kept
        } else {
            if (!EmitTerminal(term))
                return false;
        }
        if (skip) {
            e.Bind(skip);
            if (cond_cached)
                Restore(snap); // the cache as it was at the check
            else
                c.Forget();
            if (flow.fail) {
                if (cond_cached)
                    c.Flush();
                to_next.push_back(e.B());
            } else {
                // Condition failed: nothing of the body ran; only ConditionFailedCycleCount
                // instructions are accounted
                const Dyn::A32::LocationDescriptor fail{block.ConditionFailedLocation()};
                if (fail.TFlag())
                    return false;
                refund = total - prefix - static_cast<u32>(block.ConditionFailedCycleCount());
                Refund();
                c.ExitTo(fail.PC());
            }
        }
        words[WTerm] += static_cast<u64>(e.Ptr() - mark);
        words_instrs += n;
        return !failed;
    }

private:
    Compiler& c;
    Emitter& e;
    const Offsets& o;
    bool failed = false;
    u32 refund = 0; // instructions charged at the region entry that an exit here did not run

    void Refund() {
        if (refund)
            e.ADDI(BUDGET, BUDGET, static_cast<s16>(refund));
    }
    static const Dyn::IR::Terminal& Unwrap(const Dyn::IR::Terminal& t) {
        if (const auto* h = boost::get<Dyn::IR::Term::CheckHalt>(&t))
            return Unwrap(h->else_);
        return t;
    }
    static bool IsSeqLink(const Dyn::IR::Terminal& t, u32 end) {
        namespace Term = Dyn::IR::Term;
        const Dyn::IR::LocationDescriptor* next = nullptr;
        if (const auto* l = boost::get<Term::LinkBlock>(&t))
            next = &l->next;
        else if (const auto* l = boost::get<Term::LinkBlockFast>(&t))
            next = &l->next;
        if (!next)
            return false;
        const Dyn::A32::LocationDescriptor a{*next};
        return !a.TFlag() && a.PC() == end;
    }

    // --- value locations: a pool of volatile registers, spilled to frame slots around calls
    struct Loc {
        s8 reg = -1;
        s8 guest = -1; // A32GetRegister value read straight from guest g's cache register
        s16 slot = -1;
        u32 uses = 0;
        bool wide = false; // a 64-bit value: low word in slot, high word in slot + 1
    };
    std::unordered_map<const Dyn::IR::Inst*, Loc> vals;
    // Live aliases per guest register; an aliased guest stays pinned in the cache (at most
    // MaxAliasPins guests, so the flags and new loads always find a register)
    u8 alias_live[16] = {};
    u32 alias_pins = 0;
    static constexpr u32 MaxAliasPins = 6;
    static constexpr u32 PoolRegs[] = {R6, R7, R9, R10, R11, R12};
    const Dyn::IR::Inst* reg_owner[32] = {};
    u64 slot_used = 0;

    static bool OpSupported(const Dyn::IR::Inst& inst) {
        switch (inst.GetOpcode()) {
        case DOp::A32GetExtendedRegister32:
        case DOp::A32SetExtendedRegister32:
            return (g_tier2_opt & 0x20) && Dyn::A32::IsSingleExtReg(inst.GetArg(0).GetA32ExtRegRef());
        case DOp::FPAdd32:
        case DOp::FPSub32:
        case DOp::FPMul32:
        case DOp::FPNeg32:
        case DOp::FPAbs32:
            return (g_tier2_opt & 0x40) != 0;
        case DOp::FPCompare32:
        case DOp::A32SetFpscrNZCV:
        case DOp::A32GetFpscrNZCV:
            return (g_tier2_opt & 0x80) != 0;
        case DOp::FPDiv32:
        case DOp::FPSqrt32:
            return (g_tier2_opt & 0x400) != 0;
        case DOp::A32ReadMemory64:
        case DOp::A32WriteMemory64:
        case DOp::Pack2x32To1x64:
        case DOp::LeastSignificantWord:
        case DOp::MostSignificantWord:
            return (g_tier2_opt & 0x200) != 0;
        case DOp::A32GetExtendedRegister64:
        case DOp::A32SetExtendedRegister64:
            return (g_tier2_opt & 0x200) && Dyn::A32::IsDoubleExtReg(inst.GetArg(0).GetA32ExtRegRef());
        case DOp::Void:
        case DOp::Identity:
        case DOp::A32GetRegister:
        case DOp::A32SetRegister:
        case DOp::A32SetCpsrNZCV:
        case DOp::A32SetCpsrNZCVRaw:
        case DOp::A32SetCpsrNZ:
        case DOp::A32SetCpsrNZC:
        case DOp::A32GetCFlag:
        case DOp::A32BXWritePC:
        case DOp::GetNZCVFromOp:
        case DOp::GetNZFromOp:
        case DOp::GetCarryFromOp:
        case DOp::GetOverflowFromOp:
        case DOp::Add32:
        case DOp::Sub32:
        case DOp::And32:
        case DOp::AndNot32:
        case DOp::Or32:
        case DOp::Eor32:
        case DOp::Not32:
        case DOp::Mul32:
        case DOp::ZeroExtendByteToWord:
        case DOp::ZeroExtendHalfToWord:
        case DOp::SignExtendByteToWord:
        case DOp::SignExtendHalfToWord:
        case DOp::LeastSignificantByte:
        case DOp::LeastSignificantHalf:
        case DOp::MostSignificantBit:
        case DOp::IsZero32:
        case DOp::A32ReadMemory8:
        case DOp::A32ReadMemory16:
        case DOp::A32ReadMemory32:
        case DOp::A32WriteMemory8:
        case DOp::A32WriteMemory16:
        case DOp::A32WriteMemory32:
        case DOp::PushRSB:
            return true;
        case DOp::LogicalShiftLeft32:
        case DOp::LogicalShiftRight32:
        case DOp::ArithmeticShiftRight32:
        case DOp::RotateRight32:
            return true;
        default:
            return false;
        }
    }

    static bool TerminalSupported(const Dyn::IR::Terminal& t) {
        namespace Term = Dyn::IR::Term;
        if (const auto* l = boost::get<Term::LinkBlock>(&t))
            return !Dyn::A32::LocationDescriptor{l->next}.TFlag();
        if (const auto* l = boost::get<Term::LinkBlockFast>(&t))
            return !Dyn::A32::LocationDescriptor{l->next}.TFlag();
        if (boost::get<Term::ReturnToDispatch>(&t) || boost::get<Term::PopRSBHint>(&t) ||
            boost::get<Term::FastDispatchHint>(&t))
            return true;
        if (const auto* i = boost::get<Term::If>(&t))
            return TerminalSupported(i->then_) && TerminalSupported(i->else_);
        if (const auto* h = boost::get<Term::CheckHalt>(&t))
            return TerminalSupported(h->else_);
        return false;
    }

    bool EmitTerminal(const Dyn::IR::Terminal& t) {
        namespace Term = Dyn::IR::Term;
        if (const auto* l = boost::get<Term::LinkBlock>(&t)) {
            Refund();
            c.ExitTo(Dyn::A32::LocationDescriptor{l->next}.PC());
            return true;
        }
        if (const auto* l = boost::get<Term::LinkBlockFast>(&t)) {
            Refund();
            c.ExitTo(Dyn::A32::LocationDescriptor{l->next}.PC());
            return true;
        }
        if (boost::get<Term::ReturnToDispatch>(&t) || boost::get<Term::PopRSBHint>(&t) ||
            boost::get<Term::FastDispatchHint>(&t)) {
            Refund();
            c.ExitIndirect();
            return true;
        }
        if (const auto* i = boost::get<Term::If>(&t)) {
            c.Flush();
            u32* skip = c.CondSkip(static_cast<u32>(i->if_));
            if (!skip)
                return false;
            if (!EmitTerminal(i->then_))
                return false;
            e.Bind(skip);
            c.Forget();
            return EmitTerminal(i->else_);
        }
        if (const auto* h = boost::get<Term::CheckHalt>(&t))
            return EmitTerminal(h->else_);
        return false;
    }

    // --- values
    Loc& Info(const Dyn::IR::Inst* inst) {
        return vals[inst];
    }
    static const Dyn::IR::Inst* Of(const Dyn::IR::Value& v) {
        return v.GetInstRecursive();
    }
    s32 SlotOff(s16 slot) const {
        return SlotBase + 4 * slot;
    }
    /// Two consecutive slots (a 64-bit value)
    s16 NewSlot2() {
        for (s16 i = 0; i + 1 < static_cast<s16>(SlotCount); i++)
            if (!(slot_used & (3ull << i))) {
                slot_used |= 3ull << i;
                return i;
            }
        failed = true;
        return 0;
    }
    s16 NewSlot() {
        for (s16 i = 0; i < static_cast<s16>(SlotCount); i++)
            if (!(slot_used & (1ull << i))) {
                slot_used |= 1ull << i;
                return i;
            }
        failed = true;
        return 0;
    }
    void Spill(const Dyn::IR::Inst* v) {
        Loc& l = Info(v);
        if (l.reg < 0)
            return;
        if (l.slot < 0) {
            l.slot = NewSlot();
            e.STW(static_cast<u32>(l.reg), R1, SlotOff(l.slot));
        }
        reg_owner[l.reg] = nullptr;
        l.reg = -1;
    }
    void SpillAll() {
        for (u32 r : PoolRegs)
            if (reg_owner[r])
                Spill(reg_owner[r]);
    }
    /// A free pool register (spilling the oldest-looking one when none is free)
    u32 AllocReg() {
        for (u32 r : PoolRegs)
            if (!reg_owner[r])
                return r;
        Spill(reg_owner[PoolRegs[0]]);
        return PoolRegs[0];
    }
    /// Defines a 64-bit value in two new slots
    s16 DefWide(const Dyn::IR::Inst* inst) {
        Loc& l = Info(inst);
        l.wide = true;
        l.slot = NewSlot2();
        l.uses = static_cast<u32>(inst->UseCount());
        return l.slot;
    }
    /// Defines inst's value in a register (allocated, or `reg` when given)
    u32 Def(const Dyn::IR::Inst* inst, u32 reg = 0) {
        if (!reg)
            reg = AllocReg();
        else if (reg_owner[reg] && reg_owner[reg] != inst)
            Spill(reg_owner[reg]);
        Loc& l = Info(inst);
        l.reg = static_cast<s8>(reg);
        l.uses = static_cast<u32>(inst->UseCount());
        reg_owner[reg] = inst;
        return reg;
    }
    /// The register holding v (immediates and spilled values into tmp)
    u32 Use(const Dyn::IR::Value& v, u32 tmp) {
        if (v.IsImmediate()) {
            e.LoadImm(tmp, static_cast<u32>(v.GetImmediateAsU64()));
            return tmp;
        }
        const Loc& l = Info(Of(v));
        if (l.guest >= 0)
            return c.HostReg(static_cast<u32>(l.guest), true);
        if (l.reg >= 0)
            return static_cast<u32>(l.reg);
        if (l.slot >= 0) {
            e.LWZ(tmp, R1, SlotOff(l.slot));
            return tmp;
        }
        failed = true; // a value used before its definition: unsupported shape
        return tmp;
    }
    /// v in exactly `dst`
    void UseInto(const Dyn::IR::Value& v, u32 dst) {
        const u32 r = Use(v, dst);
        if (r != dst)
            e.MR(dst, r);
    }
    /// One use of v consumed: frees its register/slot after the last
    void Done(const Dyn::IR::Value& v) {
        if (v.IsImmediate())
            return;
        const Dyn::IR::Inst* inst = Of(v);
        Loc& l = Info(inst);
        if (l.uses && --l.uses)
            return;
        if (l.guest >= 0)
            Unalias(l);
        if (l.reg >= 0)
            reg_owner[l.reg] = nullptr;
        if (l.slot >= 0)
            slot_used &= ~((l.wide ? 3ull : 1ull) << l.slot);
        l.reg = -1;
        l.slot = -1;
    }
    void Unalias(Loc& l) {
        const u32 g = static_cast<u32>(l.guest);
        l.guest = -1;
        if (--alias_live[g] == 0) {
            c.pinned &= ~(1u << g);
            alias_pins--;
        }
    }
    /// Guest g is about to change: values still aliasing its old contents move to the pool
    void Materialize(u32 g) {
        if (!alias_live[g])
            return;
        const u32 h = c.HostReg(g, true);
        for (auto& [inst, l] : vals) {
            if (l.guest != static_cast<s8>(g))
                continue;
            const u32 r = AllocReg();
            e.MR(r, h);
            Unalias(l);
            l.reg = static_cast<s8>(r);
            reg_owner[r] = inst;
        }
    }
    /// Drops a value nobody uses (defined for its side outputs only)
    void DropIfUnused(const Dyn::IR::Inst* inst) {
        Loc& l = Info(inst);
        if (inst->UseCount() == 0 && l.reg >= 0) {
            reg_owner[l.reg] = nullptr;
            l.reg = -1;
        }
    }

    static u32 Pc(const Dyn::IR::Value& loc) {
        return static_cast<u32>(loc.GetImmediateAsU64() & 0xffffffff);
    }

    // --- flags of an arithmetic/logic op, kept for its pseudo-ops: carry and overflow as 0/1
    struct Side {
        u32 carry = 0, overflow = 0; // registers (0: none)
    };
    std::unordered_map<const Dyn::IR::Inst*, Side> sides;

    /// Packs ARM-format NZCV (bits 31..28) of result r plus side flags into dst
    void PackNZCV(u32 dst, u32 r, u32 carry, u32 overflow) {
        e.CNTLZW(R0, r);
        e.RLWINM(R0, R0, 25, 1, 1);        // (r == 0) << 30
        e.RLWINM(dst, r, 0, 0, 0);         // N
        e.OR(dst, dst, R0);
        if (carry) {
            e.RLWINM(R0, carry, 29, 2, 2); // C << 29
            e.OR(dst, dst, R0);
        }
        if (overflow) {
            e.RLWINM(R0, overflow, 28, 3, 3); // V << 28
            e.OR(dst, dst, R0);
        }
    }

    /// Stores 0/1 flags from packed NZCV p (which flags: mask of 8 N, 4 Z, 2 C, 1 V)
    void StoreFlags(u32 p, u32 which) {
        if (which & 8) {
            e.RLWINM(R3, p, 1, 31, 31);
            c.Store(R3, Compiler::F_N);
        }
        if (which & 4) {
            e.RLWINM(R3, p, 2, 31, 31);
            c.Store(R3, Compiler::F_Z);
        }
        if (which & 2) {
            e.RLWINM(R3, p, 3, 31, 31);
            c.Store(R3, Compiler::F_C);
        }
        if (which & 1) {
            e.RLWINM(R3, p, 4, 31, 31);
            c.Store(R3, Compiler::F_V);
        }
    }

    Dyn::IR::Inst* Pseudo(Dyn::IR::Inst& inst, DOp op) {
        return inst.GetAssociatedPseudoOperation(op);
    }

    // --- conditional blocks with the guest cache kept
    bool cond_cached = false;
    struct CacheState {
        s8 host[Compiler::GuestCount];
        bool dirty[Compiler::GuestCount];
        s8 owner[Compiler::PoolMax];
        u32 victim;
    } snap{};
    void Snapshot(CacheState& s) const {
        std::copy(std::begin(c.host), std::end(c.host), s.host);
        std::copy(std::begin(c.dirty), std::end(c.dirty), s.dirty);
        std::copy(std::begin(c.owner), std::end(c.owner), s.owner);
        s.victim = c.victim;
    }
    /// The cache maps the same guests to the same registers, with the same dirty state
    bool SameCache(const CacheState& s) const {
        return std::equal(std::begin(s.host), std::end(s.host), std::begin(c.host)) &&
               std::equal(std::begin(s.dirty), std::end(s.dirty), std::begin(c.dirty)) &&
               std::equal(std::begin(s.owner), std::end(s.owner), std::begin(c.owner));
    }
    void Restore(const CacheState& s) {
        std::copy(std::begin(s.host), std::end(s.host), c.host);
        std::copy(std::begin(s.dirty), std::end(s.dirty), c.dirty);
        std::copy(std::begin(s.owner), std::end(s.owner), c.owner);
        c.victim = s.victim;
    }
    /// Guest state a conditional block touches (registers, flags, its condition's flags);
    /// `written`: what it may change
    static u32 CondNeed(Dyn::IR::Block& block, u32 cond, u32& written) {
        constexpr u32 N = 1u << Compiler::F_N, Z = 1u << Compiler::F_Z, C = 1u << Compiler::F_C,
                      V = 1u << Compiler::F_V;
        u32 need = Compiler::CondFlags(cond);
        for (auto& inst : block) {
            switch (inst.GetOpcode()) {
            case DOp::A32GetRegister: {
                const u32 g = static_cast<u32>(inst.GetArg(0).GetA32RegRef());
                if (g < 15)
                    need |= 1u << g;
                break;
            }
            case DOp::A32SetRegister: {
                const u32 g = static_cast<u32>(inst.GetArg(0).GetA32RegRef());
                need |= 1u << g;
                written |= 1u << g;
                break;
            }
            case DOp::A32BXWritePC:
                need |= 1u << 15;
                written |= 1u << 15;
                break;
            case DOp::A32GetCFlag:
                need |= C;
                break;
            case DOp::A32SetCpsrNZCV:
            case DOp::A32SetCpsrNZCVRaw:
                need |= N | Z | C | V;
                written |= N | Z | C | V;
                break;
            case DOp::A32SetCpsrNZ:
                need |= N | Z;
                written |= N | Z;
                break;
            case DOp::A32SetCpsrNZC:
                need |= N | Z | C;
                written |= N | Z | C;
                break;
            default:
                break;
            }
        }
        return need;
    }

    // --- fused flags: GetNZCVFromOp / GetNZFromOp whose only use is the SetCpsrNZCV / NZ / NZC
    // that follows with no flag read in between: the op writes 0/1 flags straight into the guest
    // cache instead of packing ARM NZCV and unpacking it again
    std::unordered_set<const Dyn::IR::Inst*> fused;
    std::unordered_set<const Dyn::IR::Inst*> flags_written;
    std::unordered_map<const Dyn::IR::Inst*, const Dyn::IR::Inst*> fused_base; // base op -> its fused pseudo
    void FindFusedFlags(Dyn::IR::Block& block) {
        if (!(g_tier2_opt & 1))
            return;
        // Pairs found from the pseudo-op side: GetAssociatedPseudoOperation asserts on ops whose
        // pseudo link the passes left stale (it is only safe on the ops that define pseudos)
        std::unordered_set<const Dyn::IR::Inst*> bases;
        for (auto& inst : block) {
            const DOp op = inst.GetOpcode();
            if ((op == DOp::GetNZCVFromOp || op == DOp::GetNZFromOp) && !inst.GetArg(0).IsImmediate())
                bases.insert(Of(inst.GetArg(0)));
        }
        const Dyn::IR::Inst* base = nullptr; // the last op with an NZ/NZCV pseudo, no flag read since
        for (auto& inst : block) {
            const DOp op = inst.GetOpcode();
            if (op == DOp::A32GetCFlag) {
                base = nullptr;
            } else if (op == DOp::A32SetCpsrNZCV || op == DOp::A32SetCpsrNZ ||
                       op == DOp::A32SetCpsrNZC) {
                const Dyn::IR::Value v = inst.GetArg(0);
                if (!v.IsImmediate()) {
                    const Dyn::IR::Inst* p = v.GetInst();
                    const DOp want = op == DOp::A32SetCpsrNZCV ? DOp::GetNZCVFromOp : DOp::GetNZFromOp;
                    if (p->GetOpcode() == want && p->UseCount() == 1 && base &&
                        !p->GetArg(0).IsImmediate() && Of(p->GetArg(0)) == base) {
                        fused.insert(p);
                        fused_base[base] = p;
                    }
                }
                base = nullptr;
            } else if (bases.count(&inst)) {
                base = &inst;
            }
        }
    }
    /// After an op whose fused NZ the op's emitter did not write (MOVS, LSLS, ...: any value with
    /// an NZ pseudo): N and Z from its result now. A fused NZCV only comes from Add/Sub
    bool FusedFlagsAfter(Dyn::IR::Inst& inst) {
        const auto it = fused_base.find(&inst);
        if (it == fused_base.end() || flags_written.count(it->second))
            return !failed;
        if (it->second->GetOpcode() == DOp::GetNZCVFromOp)
            return false;
        WriteFlags(Use(Dyn::IR::Value(&inst), R3), false, 0, 0);
        flags_written.insert(it->second);
        return !failed;
    }
    bool IsFused(const Dyn::IR::Value& v) const {
        return !v.IsImmediate() && fused.count(v.GetInst()) != 0;
    }
    /// The cache register of guest flag/register g, to be written (marked dirty)
    u32 GuestReg(u32 g) {
        const u32 h = c.HostReg(g, false);
        c.dirty[g] = true;
        return h;
    }
    /// N, Z (and C, V: registers, 0 = clear) of result r straight into the flag cache. The four
    /// flags are pinned meanwhile: allocating one must not evict another just written
    void WriteFlags(u32 r, bool cv, u32 carry, u32 overflow) {
        const u32 saved = c.pinned;
        c.pinned |= (1u << Compiler::F_N) | (1u << Compiler::F_Z) | (1u << Compiler::F_C) |
                    (1u << Compiler::F_V);
        u32 h = GuestReg(Compiler::F_N);
        e.RLWINM(h, r, 1, 31, 31);
        h = GuestReg(Compiler::F_Z);
        e.CNTLZW(h, r);
        e.SRWI(h, h, 5);
        if (cv) {
            h = GuestReg(Compiler::F_C);
            if (!carry)
                e.LI(h, 0);
            else if (carry != h)
                e.MR(h, carry);
            h = GuestReg(Compiler::F_V);
            if (!overflow)
                e.LI(h, 0);
            else if (overflow != h)
                e.MR(h, overflow);
        }
        c.pinned = saved;
    }

    /// Defines the pseudo-op values of op `inst` (result in r, carry/overflow registers or 0)
    void DefinePseudos(Dyn::IR::Inst& inst, u32 r, u32 carry, u32 overflow) {
        if (Dyn::IR::Inst* p = Pseudo(inst, DOp::GetCarryFromOp)) {
            const u32 d = Def(p);
            if (carry)
                e.MR(d, carry);
            else
                e.LI(d, 0);
        }
        if (Dyn::IR::Inst* p = Pseudo(inst, DOp::GetOverflowFromOp)) {
            const u32 d = Def(p);
            if (overflow)
                e.MR(d, overflow);
            else
                e.LI(d, 0);
        }
        if (Dyn::IR::Inst* p = Pseudo(inst, DOp::GetNZCVFromOp)) {
            if (fused.count(p)) {
                WriteFlags(r, true, carry, overflow);
                flags_written.insert(p);
            } else {
                const u32 d = Def(p);
                PackNZCV(d, r, carry, overflow);
            }
        }
        if (Dyn::IR::Inst* p = Pseudo(inst, DOp::GetNZFromOp)) {
            if (fused.count(p)) {
                WriteFlags(r, false, 0, 0);
                flags_written.insert(p);
            } else {
                const u32 d = Def(p);
                PackNZCV(d, r, 0, 0);
            }
        }
    }
    static bool NeedsCarryOrFlags(Dyn::IR::Inst& inst) {
        return inst.GetAssociatedPseudoOperation(DOp::GetCarryFromOp) ||
               inst.GetAssociatedPseudoOperation(DOp::GetOverflowFromOp) ||
               inst.GetAssociatedPseudoOperation(DOp::GetNZCVFromOp);
    }

    bool EmitInst(Dyn::IR::Inst& inst) {
        const DOp op = inst.GetOpcode();
        switch (op) {
        case DOp::Void:
        case DOp::Identity:
        case DOp::PushRSB:
            return true;
        case DOp::GetNZCVFromOp:
        case DOp::GetNZFromOp:
        case DOp::GetCarryFromOp:
        case DOp::GetOverflowFromOp:
            // defined with their op; the op's own use of the arg is consumed here
            Done(inst.GetArg(0));
            return true;

        case DOp::A32GetRegister: {
            const u32 g = static_cast<u32>(inst.GetArg(0).GetA32RegRef());
            if (g >= 15)
                return false;
            if (!inst.UseCount())
                return true;
            if ((g_tier2_opt & 8) && !cond_cached && (alias_live[g] || alias_pins < MaxAliasPins)) {
                // no copy: uses read the guest's cache register until g changes
                Loc& l = Info(&inst);
                l.guest = static_cast<s8>(g);
                l.uses = static_cast<u32>(inst.UseCount());
                if (alias_live[g]++ == 0) {
                    c.pinned |= 1u << g;
                    alias_pins++;
                }
                return true;
            }
            const u32 d = Def(&inst);
            c.Load(g, d);
            return true;
        }
        case DOp::A32SetRegister: {
            const u32 g = static_cast<u32>(inst.GetArg(0).GetA32RegRef());
            if (g > 15)
                return false;
            if (g < 15)
                Materialize(g);
            const u32 v = Use(inst.GetArg(1), R3);
            c.Store(v, g);
            Done(inst.GetArg(1));
            return true;
        }
        case DOp::A32GetExtendedRegister32: {
            // VFP single register: dyncom's ExtReg[n] (as tier 1's VMOV)
            const auto n = static_cast<s32>(inst.GetArg(0).GetA32ExtRegRef()) - static_cast<s32>(Dyn::A32::ExtReg::S0);
            if (o.extreg < 0 || o.extreg + 4 * 64 >= 32760) // CPU-relative 16-bit displacement
                return false;
            if (!inst.UseCount())
                return true;
            const u32 d = Def(&inst);
            e.LWZ(d, CPU, o.extreg + 4 * n);
            return true;
        }
        case DOp::A32SetExtendedRegister32: {
            const auto n = static_cast<s32>(inst.GetArg(0).GetA32ExtRegRef()) - static_cast<s32>(Dyn::A32::ExtReg::S0);
            if (o.extreg < 0 || o.extreg + 4 * 64 >= 32760) // CPU-relative 16-bit displacement
                return false;
            const u32 v = Use(inst.GetArg(1), R3);
            e.STW(v, CPU, o.extreg + 4 * n);
            Done(inst.GetArg(1));
            return true;
        }
        case DOp::FPNeg32:
        case DOp::FPAbs32: {
            // sign bit only (dyncom's fneg/fabs: no exceptions, NaNs untouched)
            UseInto(inst.GetArg(0), R3);
            Done(inst.GetArg(0));
            const u32 d = Def(&inst);
            if (op == DOp::FPNeg32)
                e.XORIS(d, R3, 0x8000);
            else
                e.RLWINM(d, R3, 0, 1, 31);
            return true;
        }
        // --- 64-bit values: two consecutive frame slots (low word first), as dyncom's pairs
        case DOp::Pack2x32To1x64: {
            const s16 s = DefWide(&inst);
            const u32 lo = Use(inst.GetArg(0), R3);
            e.STW(lo, R1, SlotOff(s));
            const u32 hi = Use(inst.GetArg(1), R4);
            e.STW(hi, R1, SlotOff(s + 1));
            Done(inst.GetArg(0));
            Done(inst.GetArg(1));
            return true;
        }
        case DOp::LeastSignificantWord:
        case DOp::MostSignificantWord: {
            if (op == DOp::MostSignificantWord && inst.GetAssociatedPseudoOperation(DOp::GetCarryFromOp))
                return false;
            if (inst.GetArg(0).IsImmediate())
                return false;
            const Loc& w = Info(Of(inst.GetArg(0)));
            if (!w.wide || w.slot < 0)
                return false;
            const s16 s = static_cast<s16>(w.slot + (op == DOp::MostSignificantWord ? 1 : 0));
            const u32 d = Def(&inst);
            e.LWZ(d, R1, SlotOff(s));
            Done(inst.GetArg(0));
            return true;
        }
        case DOp::A32GetExtendedRegister64: {
            if (o.extreg < 0 || o.extreg + 4 * 64 >= 32760)
                return false;
            const auto n = static_cast<s32>(inst.GetArg(0).GetA32ExtRegRef()) - static_cast<s32>(Dyn::A32::ExtReg::D0);
            const s16 s = DefWide(&inst);
            e.LWZ(R3, CPU, o.extreg + 8 * n);
            e.STW(R3, R1, SlotOff(s));
            e.LWZ(R3, CPU, o.extreg + 8 * n + 4);
            e.STW(R3, R1, SlotOff(s + 1));
            return true;
        }
        case DOp::A32SetExtendedRegister64: {
            if (o.extreg < 0 || o.extreg + 4 * 64 >= 32760)
                return false;
            const auto n = static_cast<s32>(inst.GetArg(0).GetA32ExtRegRef()) - static_cast<s32>(Dyn::A32::ExtReg::D0);
            if (inst.GetArg(1).IsImmediate())
                return false;
            const Loc& w = Info(Of(inst.GetArg(1)));
            if (!w.wide || w.slot < 0)
                return false;
            e.LWZ(R3, R1, SlotOff(w.slot));
            e.STW(R3, CPU, o.extreg + 8 * n);
            e.LWZ(R3, R1, SlotOff(static_cast<s16>(w.slot + 1)));
            e.STW(R3, CPU, o.extreg + 8 * n + 4);
            Done(inst.GetArg(1));
            return true;
        }
        case DOp::A32ReadMemory64: {
            // dyncom's LDRD: two word reads, low address first
            if (!colds || !(g_tier2_opt & 0x10))
                return false;
            const u32 pc = Pc(inst.GetArg(0));
            const u32 addr = Use(inst.GetArg(1), R5);
            if (addr != R5)
                e.MR(R5, addr);
            Done(inst.GetArg(1));
            const s16 s = DefWide(&inst);
            e.STW(R5, R1, FpA); // a cold call clobbers r5
            EmitMemFast(false, 4, pc, R5, R8);
            e.STW(R8, R1, SlotOff(s));
            e.LWZ(R5, R1, FpA);
            e.ADDI(R5, R5, 4);
            EmitMemFast(false, 4, pc, R5, R8);
            e.STW(R8, R1, SlotOff(s + 1));
            return true;
        }
        case DOp::A32WriteMemory64: {
            if (!colds || !(g_tier2_opt & 0x10))
                return false;
            const u32 pc = Pc(inst.GetArg(0));
            if (inst.GetArg(2).IsImmediate())
                return false;
            const Loc& w = Info(Of(inst.GetArg(2)));
            if (!w.wide || w.slot < 0)
                return false;
            const s16 s = w.slot;
            const u32 addr = Use(inst.GetArg(1), R5);
            if (addr != R5)
                e.MR(R5, addr);
            Done(inst.GetArg(1));
            e.STW(R5, R1, FpA); // a cold call clobbers r5
            e.LWZ(R8, R1, SlotOff(s));
            EmitMemFast(true, 4, pc, R5, R8);
            e.LWZ(R5, R1, FpA);
            e.ADDI(R5, R5, 4);
            e.LWZ(R8, R1, SlotOff(static_cast<s16>(s + 1)));
            EmitMemFast(true, 4, pc, R5, R8);
            Done(inst.GetArg(2));
            return true;
        }
        case DOp::FPCompare32:
            return EmitFpCompare(inst);
        case DOp::A32SetFpscrNZCV: {
            if (o.fpscr < 0 || o.fpscr >= 32760)
                return false;
            const u32 v = Use(inst.GetArg(0), R3);
            e.LWZ(R4, CPU, o.fpscr);
            e.RLWIMI(R4, v, 0, 0, 3);
            e.STW(R4, CPU, o.fpscr);
            Done(inst.GetArg(0));
            return true;
        }
        case DOp::A32GetFpscrNZCV: {
            if (o.fpscr < 0 || o.fpscr >= 32760)
                return false;
            const u32 d = Def(&inst);
            e.LWZ(d, CPU, o.fpscr);
            e.RLWINM(d, d, 0, 0, 3);
            return true;
        }
        case DOp::FPAdd32:
        case DOp::FPDiv32:
        case DOp::FPSub32:
        case DOp::FPMul32:
            return EmitFpArith(inst, op);
        case DOp::FPSqrt32:
            return EmitFpSqrt(inst);
        case DOp::A32GetCFlag: {
            const u32 d = Def(&inst);
            c.Load(Compiler::F_C, d);
            return true;
        }
        case DOp::A32SetCpsrNZCV:
        case DOp::A32SetCpsrNZCVRaw:
        case DOp::A32SetCpsrNZ: {
            if (IsFused(inst.GetArg(0))) // written by the op already
                return true;
            const u32 p = Use(inst.GetArg(0), R4);
            if (p != R4)
                e.MR(R4, p);
            StoreFlags(R4, op == DOp::A32SetCpsrNZ ? 0xc : 0xf);
            Done(inst.GetArg(0));
            return true;
        }
        case DOp::A32SetCpsrNZC: {
            if (!IsFused(inst.GetArg(0))) {
                UseInto(inst.GetArg(0), R4);
                StoreFlags(R4, 0xc);
                Done(inst.GetArg(0));
            }
            const u32 cf = Use(inst.GetArg(1), R3);
            c.Store(cf, Compiler::F_C);
            Done(inst.GetArg(1));
            return true;
        }
        case DOp::A32BXWritePC: {
            // dyncom's BX: T = bit 0, PC = target & ~1
            UseInto(inst.GetArg(0), R4);
            Done(inst.GetArg(0));
            e.ANDI_(R5, R4, 1);
            e.STW(R5, CPU, o.t);
            e.RLWINM(R4, R4, 0, 0, 30);
            c.Store(R4, 15);
            return true;
        }

        case DOp::Add32:
        case DOp::Sub32:
            return EmitAddSub(inst, op == DOp::Sub32);

        case DOp::And32:
        case DOp::AndNot32:
        case DOp::Or32:
        case DOp::Eor32:
        case DOp::Mul32: {
            // one instruction: the result may take an operand's freed register
            const Dyn::IR::Value a = inst.GetArg(0), b = inst.GetArg(1);
            const bool direct = (g_tier2_opt & 2) != 0;
            if (!direct)
                UseInto(a, R3);
            const u32 ra = direct ? Use(a, R3) : R3;
            if (direct && b.IsImmediate() && (op == DOp::And32 || op == DOp::Or32 || op == DOp::Eor32)) {
                const u32 imm = static_cast<u32>(b.GetImmediateAsU64());
                const u32 lo = imm & 0xffff, hi = imm >> 16;
                if (op != DOp::And32 || !hi || !lo) {
                    Done(a);
                    const u32 d = Def(&inst);
                    if (op == DOp::And32) {
                        if (!hi)
                            e.ANDI_(d, ra, lo);
                        else
                            e.ANDIS_(d, ra, hi);
                    } else {
                        u32 src = ra;
                        if (hi) {
                            if (op == DOp::Or32)
                                e.ORIS(d, src, hi);
                            else
                                e.XORIS(d, src, hi);
                            src = d;
                        }
                        if (lo || !hi) {
                            if (op == DOp::Or32)
                                e.ORI(d, src, lo);
                            else
                                e.XORI(d, src, lo);
                        }
                    }
                    DefinePseudos(inst, d, 0, 0);
                    DropIfUnused(&inst);
                    return true;
                }
            }
            if (!direct)
                UseInto(b, R4);
            const u32 rb = direct ? Use(b, R4) : R4;
            Done(a);
            Done(b);
            const u32 d = Def(&inst);
            switch (op) {
            case DOp::And32: e.AND(d, ra, rb); break;
            case DOp::AndNot32: e.ANDC(d, ra, rb); break;
            case DOp::Or32: e.OR(d, ra, rb); break;
            case DOp::Eor32: e.XOR(d, ra, rb); break;
            default: e.MULLW(d, ra, rb); break;
            }
            DefinePseudos(inst, d, 0, 0);
            DropIfUnused(&inst);
            return true;
        }
        case DOp::Not32: {
            UseInto(inst.GetArg(0), R3);
            Done(inst.GetArg(0));
            const u32 d = Def(&inst);
            e.NOR(d, R3, R3);
            return true;
        }
        case DOp::ZeroExtendByteToWord:
        case DOp::LeastSignificantByte:
        case DOp::ZeroExtendHalfToWord:
        case DOp::LeastSignificantHalf:
        case DOp::SignExtendByteToWord:
        case DOp::SignExtendHalfToWord:
        case DOp::MostSignificantBit:
        case DOp::IsZero32: {
            UseInto(inst.GetArg(0), R3);
            Done(inst.GetArg(0));
            const u32 d = Def(&inst);
            switch (op) {
            case DOp::ZeroExtendByteToWord:
            case DOp::LeastSignificantByte: e.RLWINM(d, R3, 0, 24, 31); break;
            case DOp::ZeroExtendHalfToWord:
            case DOp::LeastSignificantHalf: e.RLWINM(d, R3, 0, 16, 31); break;
            case DOp::SignExtendByteToWord: e.EXTSB(d, R3); break;
            case DOp::SignExtendHalfToWord: e.EXTSH(d, R3); break;
            case DOp::MostSignificantBit: e.SRWI(d, R3, 31); break;
            default: // IsZero32
                e.CNTLZW(d, R3);
                e.SRWI(d, d, 5);
                break;
            }
            return true;
        }

        case DOp::LogicalShiftLeft32:
        case DOp::LogicalShiftRight32:
        case DOp::ArithmeticShiftRight32:
        case DOp::RotateRight32:
            return inst.GetArg(1).IsImmediate() ? EmitShiftImm(inst) : EmitShiftReg(inst);

        case DOp::A32ReadMemory8:
        case DOp::A32ReadMemory16:
        case DOp::A32ReadMemory32: {
            const u32 width = op == DOp::A32ReadMemory8 ? 1 : op == DOp::A32ReadMemory16 ? 2 : 4;
            if (colds && (g_tier2_opt & 0x10)) {
                const u32 addr = Use(inst.GetArg(1), R5);
                Done(inst.GetArg(1));
                const u32 d = Def(&inst);
                EmitMemFast(false, width, Pc(inst.GetArg(0)), addr, d);
                return true;
            }
            SpillAll();
            UseInto(inst.GetArg(1), R5);
            Done(inst.GetArg(1));
            c.EmitRead(width, Pc(inst.GetArg(0)));
            const u32 d = Def(&inst); // r8 is a temp elsewhere: keep the value in the pool
            e.MR(d, R8);
            return true;
        }
        case DOp::A32WriteMemory8:
        case DOp::A32WriteMemory16:
        case DOp::A32WriteMemory32: {
            const u32 width = op == DOp::A32WriteMemory8 ? 1 : op == DOp::A32WriteMemory16 ? 2 : 4;
            if (colds && (g_tier2_opt & 0x10)) {
                const u32 addr = Use(inst.GetArg(1), R5);
                const u32 value = Use(inst.GetArg(2), R8);
                Done(inst.GetArg(1));
                Done(inst.GetArg(2));
                EmitMemFast(true, width, Pc(inst.GetArg(0)), addr, value);
                return true;
            }
            SpillAll();
            UseInto(inst.GetArg(1), R5);
            UseInto(inst.GetArg(2), R8);
            Done(inst.GetArg(1));
            Done(inst.GetArg(2));
            c.EmitWrite(width, Pc(inst.GetArg(0)));
            return true;
        }
        default:
            return false;
        }
    }

    /// VCMP(E).F32 -> ARM NZCV (bits 31..28): native when both operands are normal or zero (no
    /// exception possible: N less, ZC equal, C greater), dyncom's routine otherwise
    bool EmitFpCompare(Dyn::IR::Inst& inst) {
        if (!colds || o.fpscr < 0 || o.fpscr >= 32760 || !inst.GetArg(2).IsImmediate())
            return false;
        const u32 ra = Use(inst.GetArg(0), R3);
        e.STW(ra, R1, FpA);
        const u32 rb = Use(inst.GetArg(1), R4);
        e.STW(rb, R1, FpB);
        Done(inst.GetArg(0));
        Done(inst.GetArg(1));
        const u32 d = Def(&inst);
        Cold k;
        k.fp_inst = inst.GetArg(2).GetU1() ? 0xEEF40AC1u : 0xEEF40A41u; // VCMPE / VCMP S1, S2
        k.fp_cmp = true;
        k.dest = d;
        for (u32 i = 0; i < std::size(PoolRegs); i++)
            if (reg_owner[PoolRegs[i]] && PoolRegs[i] != d)
                k.live |= 1u << i;
        u32 n = 0;
        const auto ordinary = [&](s32 off) { // exponent 1..254, or +-0
            e.LWZ(R3, R1, off);
            e.RLWINM(R5, R3, 9, 24, 31);
            e.ADDI(R5, R5, -1);
            e.CMPLWI(0, R5, 253);
            u32* ok = e.BC(GT, false);
            e.RLWINM(R5, R3, 0, 1, 31, true); // zero?
            k.from[n++] = e.BC(EQ, false);
            e.Bind(ok);
        };
        ordinary(FpA);
        ordinary(FpB);
        e.LFS(1, R1, FpA);
        e.LFS(2, R1, FpB);
        e.FCMPU(0, 1, 2);
        e.LoadImm(d, 0x20000000);       // greater: C
        u32* gt = e.BC(GT, true);
        e.LoadImm(d, 0x60000000);       // equal: Z C
        u32* eq = e.BC(EQ, true);
        e.LoadImm(d, 0x80000000);       // less: N
        e.Bind(gt);
        e.Bind(eq);
        k.done = e.Ptr();
        colds->push_back(k);
        return true;
    }

    /// VSQRT.F32: always dyncom's routine (Espresso has no fsqrts), via the FP cold path
    bool EmitFpSqrt(Dyn::IR::Inst& inst) {
        if (!colds || o.fpscr < 0 || o.fpscr >= 32760)
            return false;
        const u32 ra = Use(inst.GetArg(0), R3);
        e.STW(ra, R1, FpA);
        Done(inst.GetArg(0));
        const u32 d = Def(&inst);
        Cold k;
        k.fp_inst = 0xEEB10AE0u; // VSQRT.F32 S0, S1
        k.dest = d;
        for (u32 i = 0; i < std::size(PoolRegs); i++)
            if (reg_owner[PoolRegs[i]] && PoolRegs[i] != d)
                k.live |= 1u << i;
        k.from[0] = e.B();
        k.done = e.Ptr();
        colds->push_back(k);
        return true;
    }

    /// FP add/sub/mul/div: native on tier 1's jitvfast path (plain FPSCR, normal operands and result;
    /// IXC when rounded), otherwise dyncom's routine in a cold path
    bool EmitFpArith(Dyn::IR::Inst& inst, DOp op) {
        if (!colds || o.fpscr < 0 || o.fpscr >= 32760)
            return false;
        const u32 ra = Use(inst.GetArg(0), R3);
        e.STW(ra, R1, FpA);
        const u32 rb = Use(inst.GetArg(1), R4);
        e.STW(rb, R1, FpB);
        Done(inst.GetArg(0));
        Done(inst.GetArg(1));
        const u32 d = Def(&inst);
        Cold k;
        k.fp_inst = op == DOp::FPMul32   ? 0xEE200A81u  // VMUL.F32 S0, S1, S2
                    : op == DOp::FPSub32 ? 0xEE300AC1u  // VSUB
                    : op == DOp::FPDiv32 ? 0xEE800A81u  // VDIV
                                         : 0xEE300A81u; // VADD
        k.dest = d;
        for (u32 i = 0; i < std::size(PoolRegs); i++)
            if (reg_owner[PoolRegs[i]] && PoolRegs[i] != d)
                k.live |= 1u << i;
        u32* slow[4] = {};
        u32 n = 0;
        e.LWZ(R5, CPU, o.fpscr);
        e.ANDIS_(R0, R5, 0x00f7); // LEN, STRIDE, RMode
        slow[n++] = e.BC(EQ, false);
        const auto normal = [this](u32 reg) { // exponent 1..254: no zero/denormal/inf/NaN
            e.RLWINM(R5, reg, 9, 24, 31);
            e.ADDI(R5, R5, -1);
            e.CMPLWI(0, R5, 253);
            return e.BC(GT, true);
        };
        e.LWZ(R3, R1, FpA);
        slow[n++] = normal(R3);
        e.LWZ(R3, R1, FpB);
        slow[n++] = normal(R3);
        e.LFS(1, R1, FpA);
        e.LFS(2, R1, FpB);
        if (op == DOp::FPMul32)
            e.FMULS(3, 1, 2);
        else if (op == DOp::FPDiv32)
            e.FDIVS(3, 1, 2);
        else if (op == DOp::FPSub32)
            e.FSUBS(3, 1, 2);
        else
            e.FADDS(3, 1, 2);
        e.MFFS(4);
        e.STFD(4, R1, 80);
        e.STFS(3, R1, 88);
        e.LWZ(d, R1, 88);
        slow[n++] = normal(d);
        e.LWZ(R3, R1, 84);
        e.RLWINM(R3, R3, 0, 14, 14, true); // PPC FPSCR[FI]: the result was rounded
        u32* exact = e.BC(EQ, true);
        e.LWZ(R5, CPU, o.fpscr);
        e.ORI(R5, R5, 0x10); // FPSCR_IXC
        e.STW(R5, CPU, o.fpscr);
        e.Bind(exact);
        for (u32 i = 0; i < n; i++)
            k.from[i] = slow[i];
        k.done = e.Ptr();
        colds->push_back(k);
        return true;
    }

    // --- memory: inline fast path through the page table, slow call in a cold path
    /// Fast path on r0/r3/r4 only (no pool register changes, so nothing is spilled); the value
    /// is loaded into / stored from `reg`. The cold path saves the live pool registers itself.
    void EmitMemFast(bool write, u32 width, u32 pc, u32 addr, u32 reg) {
        Cold k;
        k.pc = pc;
        k.width = width;
        k.write = write;
        k.addr = addr;
        k.value = write ? reg : 0;
        k.dest = write ? 0 : reg;
        for (u32 i = 0; i < std::size(PoolRegs); i++)
            if (reg_owner[PoolRegs[i]] && PoolRegs[i] != k.dest)
                k.live |= 1u << i;
        e.RLWINM(R3, addr, 22, 10, 29);
        e.LWZX(R3, PAGES, R3);
        e.CMPWI(0, R3, 0);
        k.from[0] = e.BC(EQ, true);
        if (width > 1) {
            e.ANDI_(R0, addr, width - 1);
            k.from[1] = e.BC(EQ, false);
        }
        e.RLWINM(R4, addr, 0, 20, 31);
        if (write) {
            if (width == 4)
                e.STWBRX(reg, R3, R4);
            else if (width == 2)
                e.STHBRX(reg, R3, R4);
            else
                e.STBX(reg, R3, R4);
        } else {
            if (width == 4)
                e.LWBRX(reg, R3, R4);
            else if (width == 2)
                e.LHBRX(reg, R3, R4);
            else
                e.LBZX(reg, R3, R4);
        }
        k.done = e.Ptr();
        colds->push_back(k);
    }

public:
    /// The cold paths of a region, after its last block (each returns to its access)
    static void EmitColds(Compiler& c, Emitter& e, const Offsets& o, std::vector<Cold>& colds) {
        for (const Cold& k : colds) {
            for (u32* b : k.from)
                if (b)
                    e.Bind(b);
            for (u32 i = 0; i < std::size(PoolRegs); i++)
                if (k.live & (1u << i))
                    e.STW(PoolRegs[i], R1, SaveBase + 4 * static_cast<s32>(i));
            if (k.fp_inst) {
                e.MR(R3, CPU);
                e.LoadImm(R4, k.fp_inst);
                e.LWZ(R5, R1, FpA);
                e.LWZ(R6, R1, FpB); // r6 (pool) is saved above when live
                e.CallAbs(k.fp_cmp ? reinterpret_cast<const void*>(&Tier2VfpCmpSlow)
                                   : reinterpret_cast<const void*>(&Tier2VfpSlow));
                e.MR(k.dest, R3);
                for (u32 i = 0; i < std::size(PoolRegs); i++)
                    if (k.live & (1u << i))
                        e.LWZ(PoolRegs[i], R1, SaveBase + 4 * static_cast<s32>(i));
                Emitter::Bind(e.B(), k.done);
                continue;
            }
            c.SetPC(k.pc);           // r4
            e.MR(R4, k.addr);        // never r4 (tmp r5, a pool or a cache register)
            if (k.write)
                e.MR(R5, k.value);   // never r4
            e.MR(R3, CPU);
            const void* fn = k.write ? (k.width == 4   ? reinterpret_cast<const void*>(&Write32)
                                        : k.width == 2 ? reinterpret_cast<const void*>(&Write16)
                                                       : reinterpret_cast<const void*>(&Write8))
                                     : (k.width == 4   ? reinterpret_cast<const void*>(&Read32)
                                        : k.width == 2 ? reinterpret_cast<const void*>(&Read16)
                                                       : reinterpret_cast<const void*>(&Read8));
            e.CallAbs(fn);
            if (!k.write)
                e.MR(k.dest, R3);
            for (u32 i = 0; i < std::size(PoolRegs); i++)
                if (k.live & (1u << i))
                    e.LWZ(PoolRegs[i], R1, SaveBase + 4 * static_cast<s32>(i));
            u32* back = e.B();
            Emitter::Bind(back, k.done);
        }
        (void)o;
    }
private:

    // Add32(a, b, carry_in) = a + b + cin; Sub32(a, b, carry_in) = a + ~b + cin (ARM's C = no borrow)
    bool EmitAddSub(Dyn::IR::Inst& inst, bool sub) {
        const Dyn::IR::Value a = inst.GetArg(0), b = inst.GetArg(1), cin = inst.GetArg(2);
        const bool flags = NeedsCarryOrFlags(inst);
        // plain a + b / a - b (carry-in 0 / 1): one instruction on the operands' registers
        const bool plain = cin.IsImmediate() && cin.GetU1() == sub;
        if (plain && !flags && (g_tier2_opt & 2)) {
            const u32 ra = Use(a, R3);
            if (b.IsImmediate()) {
                s64 imm = static_cast<s32>(static_cast<u32>(b.GetImmediateAsU64()));
                if (sub)
                    imm = -imm;
                if (imm >= -32768 && imm <= 32767) {
                    Done(a);
                    const u32 d = Def(&inst);
                    e.ADDI(d, ra, static_cast<s32>(imm));
                    DefinePseudos(inst, d, 0, 0);
                    DropIfUnused(&inst);
                    return true;
                }
            }
            const u32 rb = Use(b, R4);
            Done(a);
            Done(b);
            const u32 d = Def(&inst);
            if (sub)
                e.SUBF(d, rb, ra);
            else
                e.ADD(d, ra, rb);
            DefinePseudos(inst, d, 0, 0);
            DropIfUnused(&inst);
            return true;
        }
        UseInto(a, R3);
        UseInto(b, R4);
        Done(a);
        Done(b);
        if (plain && (g_tier2_opt & 4)) {
            const u32 d = Def(&inst);
            if (sub)
                e.SUBFC(d, R4, R3); // a - b, CA = no borrow
            else
                e.ADDC(d, R3, R4);
            // carry -> r5, overflow -> r8 (0/1; neither is a pool register)
            e.MFXER(R5);
            e.RLWINM(R5, R5, 3, 31, 31);
            // V: add ((a ^ r) & (b ^ r)) >> 31; sub ((a ^ b) & (a ^ r)) >> 31
            if (sub) {
                e.XOR(R8, R3, R4);
                e.XOR(R0, R3, d);
            } else {
                e.XOR(R8, R3, d);
                e.XOR(R0, R4, d);
            }
            e.AND(R8, R8, R0);
            e.SRWI(R8, R8, 31);
            DefinePseudos(inst, d, R5, R8);
            DropIfUnused(&inst);
            return true;
        }
        if (sub)
            e.NOR(R4, R4, R4);
        if (cin.IsImmediate()) {
            if (cin.GetU1())
                e.LoadImm(R0, 0x20000000);
            else
                e.LI(R0, 0);
        } else {
            const u32 cr = Use(cin, R0);
            e.RLWINM(R0, cr, 29, 2, 2); // CA position (XER bit 29 from the right)
        }
        e.MTXER(R0);
        Done(cin);
        const u32 d = Def(&inst);
        e.ADDE(d, R3, R4);
        if (flags) {
            e.MFXER(R5);
            e.RLWINM(R5, R5, 3, 31, 31);
            // V = ((a ^ r) & (b' ^ r)) >> 31, b' = the added operand (inverted for Sub)
            e.XOR(R8, R3, d);
            e.XOR(R0, R4, d);
            e.AND(R8, R8, R0);
            e.SRWI(R8, R8, 31);
            DefinePseudos(inst, d, R5, R8);
        } else {
            DefinePseudos(inst, d, 0, 0);
        }
        DropIfUnused(&inst);
        return true;
    }

    // Shifts by a register amount (its low byte, 0-255), with ARM's carry-out (dyncom's rules:
    // 0 keeps value and carry; 32 and over: LSL/LSR give 0, ASR the sign; ROR rotates by amount & 31)
    bool EmitShiftReg(Dyn::IR::Inst& inst) {
        const DOp op = inst.GetOpcode();
        UseInto(inst.GetArg(0), R3);
        UseInto(inst.GetArg(1), R4);
        const Dyn::IR::Value cin = inst.GetArg(2);
        Dyn::IR::Inst* carry_op = inst.GetAssociatedPseudoOperation(DOp::GetCarryFromOp);
        const bool want_carry = carry_op != nullptr;
        if (want_carry) {
            if (cin.IsImmediate())
                e.LI(R5, cin.GetU1() ? 1 : 0);
            else
                UseInto(cin, R5);
        }
        Done(inst.GetArg(0));
        Done(inst.GetArg(1));
        Done(cin);
        const u32 d = Def(&inst);
        e.RLWINM(R4, R4, 0, 24, 31);
        e.CMPLWI(0, R4, 0);
        u32* zero = e.BC(EQ, true);
        std::vector<u32*> done;
        if (op == DOp::RotateRight32) {
            e.RLWINM(R8, R4, 0, 27, 31); // r = amount & 31
            e.LI(R0, 32);
            e.SUBF(R0, R8, R0);          // 32 - r (rotating by 32 = by 0)
            e.RLWNM(d, R3, R0, 0, 31);
            if (want_carry)
                e.SRWI(R5, d, 31);
        } else {
            e.CMPLWI(0, R4, 32);
            u32* big = e.BC(LT, false); // amount >= 32
            // 1..31
            if (op == DOp::LogicalShiftLeft32) {
                e.SLW(d, R3, R4);
                if (want_carry) {
                    e.LI(R8, 32);
                    e.SUBF(R8, R4, R8); // 32 - amount: carry = bit (32 - amount)
                    e.SRW(R5, R3, R8);
                    e.RLWINM(R5, R5, 0, 31, 31);
                }
            } else {
                if (op == DOp::LogicalShiftRight32)
                    e.SRW(d, R3, R4);
                else
                    e.SRAW(d, R3, R4);
                if (want_carry) {
                    e.ADDI(R8, R4, -1); // carry = bit (amount - 1)
                    e.SRW(R5, R3, R8);
                    e.RLWINM(R5, R5, 0, 31, 31);
                }
            }
            done.push_back(e.B());
            e.Bind(big);
            // >= 32 (cr0 still holds the compare with 32)
            if (op == DOp::ArithmeticShiftRight32) {
                e.SRAWI(d, R3, 31);
                if (want_carry)
                    e.SRWI(R5, R3, 31);
            } else {
                e.LI(d, 0);
                if (want_carry) {
                    u32* over = e.BC(GT, true);
                    if (op == DOp::LogicalShiftLeft32)
                        e.RLWINM(R5, R3, 0, 31, 31); // LSL #32: bit 0
                    else
                        e.SRWI(R5, R3, 31);          // LSR #32: bit 31
                    done.push_back(e.B());
                    e.Bind(over);
                    e.LI(R5, 0);
                }
            }
        }
        done.push_back(e.B());
        e.Bind(zero);
        e.MR(d, R3); // amount 0: value and carry-in unchanged
        for (u32* b : done)
            e.Bind(b);
        if (want_carry) {
            const u32 cd = Def(carry_op);
            e.MR(cd, R5);
        }
        DropIfUnused(&inst);
        return true;
    }

    // Shifts by an immediate amount (0-255), with ARM's carry-out
    bool EmitShiftImm(Dyn::IR::Inst& inst) {
        const DOp op = inst.GetOpcode();
        const u32 amount = inst.GetArg(1).GetU8();
        UseInto(inst.GetArg(0), R3);
        const Dyn::IR::Value cin = inst.GetArg(2);
        const bool want_carry = inst.GetAssociatedPseudoOperation(DOp::GetCarryFromOp) != nullptr;
        if (want_carry) {
            if (cin.IsImmediate())
                e.LI(R5, cin.GetU1() ? 1 : 0);
            else
                UseInto(cin, R5);
        }
        Done(inst.GetArg(0));
        Done(cin);
        const u32 d = Def(&inst);
        // carry-out into R5 (unchanged when amount == 0)
        switch (op) {
        case DOp::LogicalShiftLeft32:
            if (amount == 0) {
                e.MR(d, R3);
            } else if (amount < 32) {
                if (want_carry)
                    e.RLWINM(R5, R3, amount, 31, 31); // bit 32 - amount
                e.SLWI(d, R3, amount);
            } else {
                if (want_carry) {
                    if (amount == 32)
                        e.RLWINM(R5, R3, 0, 31, 31);
                    else
                        e.LI(R5, 0);
                }
                e.LI(d, 0);
            }
            break;
        case DOp::LogicalShiftRight32:
            if (amount == 0) {
                e.MR(d, R3);
            } else if (amount < 32) {
                if (want_carry)
                    e.RLWINM(R5, R3, (33 - amount) & 31, 31, 31); // bit amount - 1
                e.SRWI(d, R3, amount);
            } else {
                if (want_carry) {
                    if (amount == 32)
                        e.SRWI(R5, R3, 31);
                    else
                        e.LI(R5, 0);
                }
                e.LI(d, 0);
            }
            break;
        case DOp::ArithmeticShiftRight32:
            if (amount == 0) {
                e.MR(d, R3);
            } else if (amount < 32) {
                if (want_carry)
                    e.RLWINM(R5, R3, (33 - amount) & 31, 31, 31);
                e.SRAWI(d, R3, amount);
            } else {
                if (want_carry)
                    e.SRWI(R5, R3, 31);
                e.SRAWI(d, R3, 31);
            }
            break;
        default: { // RotateRight32
            if (amount == 0) {
                e.MR(d, R3);
            } else {
                const u32 r = amount & 31;
                if (r == 0)
                    e.MR(d, R3);
                else
                    e.ROTRWI(d, R3, r);
                if (want_carry)
                    e.SRWI(R5, d, 31);
            }
            break;
        }
        }
        if (want_carry) {
            Dyn::IR::Inst* p = inst.GetAssociatedPseudoOperation(DOp::GetCarryFromOp);
            const u32 cd = Def(p);
            e.MR(cd, R5);
        }
        DropIfUnused(&inst);
        return true;
    }
};

/// The commonest reasons blocks stayed with tier 1 since the last call (then reset)
std::string Tier2MissReport() {
    std::vector<std::pair<u32, size_t>> order;
    for (size_t i = 0; i <= Dyn::IR::OpcodeCount; i++)
        if (Tier2::misses[i])
            order.emplace_back(Tier2::misses[i], i);
    std::sort(order.begin(), order.end(), std::greater<>());
    std::string out = "TIER2 misses:";
    for (size_t k = 0; k < order.size() && k < 12; k++) {
        const auto [count, i] = order[k];
        out += fmt::format(" {}={}",
                           i == Dyn::IR::OpcodeCount ? std::string("terminal")
                                                     : Dyn::IR::GetNameOf(static_cast<DOp>(i)),
                           count);
    }
    std::fill(std::begin(Tier2::misses), std::end(Tier2::misses), 0u);
    if (Tier2::words_instrs) {
        static const char* const names[] = {"reg", "flags", "alu", "mem", "other", "cond", "term", "cold"};
        out += "; words/instr x10:";
        for (u32 k = 0; k < Tier2::WCatCount; k++)
            out += fmt::format(" {}={}", names[k], Tier2::words[k] * 10 / Tier2::words_instrs);
        std::fill(std::begin(Tier2::words), std::end(Tier2::words), 0ull);
        Tier2::words_instrs = 0;
    }
    return out;
}

/// A VFP multiply-accumulate (VMLA/VMLS/VNMLA/VNMLS) in [pc, pc + 4n): dynarmic lowers it to a
/// multiply and an add (two roundings, as ARM11 hardware); dyncom, the reference, rounds once.
/// Such blocks stay with tier 1 so results match dyncom.
bool Tier2HasMulAcc(ARMul_State& cpu, u32 pc, u32 n) {
    for (u32 i = 0; i < n; i++) {
        const u32 w = cpu.memory.Read32(pc + 4 * i);
        if ((w & 0x0f000e10) == 0x0e000a00 && !(w & (1u << 23)) && !(w & (1u << 21)))
            return true;
    }
    return false;
}

/// Translates dynarmic blocks from pc while each continues into the next (sequential fall-through,
/// a not-taken conditional branch, a failed block condition) and emits them as one region with
/// Tier2. Returns the region's instruction count, or 0 (the caller resets the emitter and uses
/// tier 1). Same limits as tier 1: at most max_instrs, within one 4 KB page.
u32 Tier2Compile(ARMul_State& cpu, Compiler& compiler, Emitter& e, const Offsets& o, u32 pc,
                 u32 max_instrs) {
    static Tier2Callbacks callbacks;
    callbacks.cpu = &cpu;
    const u32 cpsr = cpu.Cpsr & ~(1u << 5); // ARM state only here
    Dyn::A32::LocationDescriptor loc{pc, Dyn::A32::PSR{cpsr}, Dyn::A32::FPSCR{cpu.VFP[VFP_FPSCR]}};
    std::vector<Dyn::IR::Block> blocks;
    u32 total = 0;
    for (;;) {
        Dyn::IR::Block block =
            Dyn::A32::Translate(loc, &callbacks, {Dyn::A32::ArchVersion::v6K, true, false});
        Dyn::Optimization::PolyfillPass(block, {});
        Dyn::Optimization::A32GetSetElimination(block, {.convert_nz_to_nzc = true});
        Dyn::Optimization::DeadCodeElimination(block);
        Dyn::Optimization::ConstantPropagation(block);
        Dyn::Optimization::DeadCodeElimination(block);
        Dyn::Optimization::IdentityRemovalPass(block);
        const u32 n = static_cast<u32>(block.CycleCount());
        const u32 last_pc = pc + 4 * (total + n - 1);
        if (n == 0 || total + n > max_instrs || ((pc ^ last_pc) & ~0xfffu) ||
            !Tier2::Supported(block) ||
            ((g_tier2_opt & 0x40) && Tier2HasMulAcc(cpu, last_pc - 4 * (n - 1), n)))
            break;
        total += n;
        const auto flow = Tier2::Continues(block);
        const Dyn::A32::LocationDescriptor end{block.EndLocation()};
        blocks.push_back(std::move(block));
        if (!flow.term && !flow.fail)
            break;
        loc = end;
    }
    if (blocks.empty())
        return 0;
    std::vector<u32*> to_next;
    u32 prefix = 0;
    std::vector<Tier2::Cold> colds;
    for (std::size_t k = 0; k < blocks.size(); k++) {
        if (!to_next.empty()) {
            for (u32* b : to_next)
                e.Bind(b);
            to_next.clear();
            compiler.Forget(); // every path that jumps here has an empty guest cache
        }
        Tier2 t2(compiler, e, o);
        t2.SetColds(&colds);
        if (!t2.EmitBlock(blocks[k], k + 1 == blocks.size(), prefix, total, to_next))
            return 0;
        prefix += static_cast<u32>(blocks[k].CycleCount());
    }
    if (!to_next.empty())
        return 0;
    u32* const cold_start = e.Ptr();
    Tier2::EmitColds(compiler, e, o, colds);
    Tier2::words[Tier2::WCold] += static_cast<u64>(e.Ptr() - cold_start);
    return total;
}
