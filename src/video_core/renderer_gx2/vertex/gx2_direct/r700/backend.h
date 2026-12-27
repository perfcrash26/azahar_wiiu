// Copy of gxlab core/r700/backend.h at d2f6961 (branch citra-b2gs), tested there (guests/3ds/i9/i9test.cpp): change it there, then copy (tabs to 4 spaces).
// R700 vertex program back end: a structured list of scalar operations (GPR channels, IF / ELSE / LOOP markers, uniform
// fetches) -> scheduled microcode. Guest front ends (guests/*) fill the list through Builder.
//   dead code removal -> per straight-line block: fetch levels, earliest-group packing under the slot, read-port,
//   literal and constant-window rules -> clauses, PV / PS forwarding, CF words.
// No allocation: everything lives in the Builder (about 1 MB; keep one per compile thread). Rules: docs/gx2-facts.md.
#pragma once
#include "isa.h"

namespace r700 {

// ---- IR
// Uniform operands before clause windows exist: kUni + block * 256 + vec4 index (block 0-2)
constexpr u16 kUni = 0x400;
enum IrOp : u16 { IR_IF = 0x1000, IR_ELSE, IR_ENDIF, IR_LOOP, IR_BREAK_IF, IR_ENDLOOP, IR_FETCH };
enum SlotKind : u8 { SK_ANY, SK_VEC, SK_TRANS };

struct Op {
    u16 op = NOP;
    u8 dst = 0, dchan = 0;
    u8 write = 0;   // ALU: 1 = writes dst.dchan; FETCH: channel mask
    u8 clamp = 0;
    u8 invert = 0;  // IR_IF / IR_BREAK_IF: taken when the int operand is 0
    u8 dead = 0;
    Src src[3];
    u32 lit = 0;    // value of SEL_LIT operands (one per op)
    // scheduler
    u16 next = 0, level = 0;
};

struct Export { u8 type, base, gpr; u8 sel[4]; };  // sel: 0-3 xyzw, 4 = 0.0, 5 = 1.0, 7 = masked

struct Stats {
    u32 ops, groups, aluClauses, fetchClauses, fetches, cf, literals, pvReads;
};

struct Program {
    u8 *code = nullptr;  // caller's buffer, little-endian words, 256-byte aligned for the GPU
    u32 cap = 0, size = 0;
    u32 gprs = 0, stack = 0;
    Stats stats{};
};

// Planted bugs for the tests' own check (T4, wiiu/tests/host/vsdirect): only in builds that define
// AZAHAR_R700_MUTANTS (the host tests); elsewhere R700_MUT(n) is false and gMutant does not exist.
// (Azahar addition to the gxlab copy: keep it when copying a new version over.)
#ifdef AZAHAR_R700_MUTANTS
extern int gMutant;
#define R700_MUT(n) (::r700::gMutant == (n))
#else
#define R700_MUT(n) false
#endif

class Builder {
public:
    // array sizes; the limits of a compile are half of them (the sizes before Azahar vsloop) unless Reset(.., big)
    static constexpr u32 kMaxOps = 16384, kMaxGroups = 8192, kMaxClauses = 2048, kMaxCf = 2048, kMaxDepth = 48;
    static constexpr u32 kGprLimit = 48;

    // fuse: ADD of a MUL_IEEE result becomes MULADD_IEEE, first operand first, as Mesa does (CafeGLSL; gx2_vs_nofma does not stop it)
    // big (Azahar vsloop: dispatch-loop programs): the whole arrays; else half of each, as before
    void Reset(bool fuse = false, bool big = false);
    void IsProduct(const Src &dst, const Src &a, const Src &b);  // dst now holds a * b (for fuse)
    // returns the op (valid until Reset); on overflow a scratch op, and Fail() is set
    Op &Add(u16 op, int dst, int dchan, Src a = {}, Src b = {}, Src c = {}, u32 lit = 0);
    void If(Src cond, bool invert);
    void Else();
    void EndIf();
    void Loop();
    void BreakIf(Src cond, bool invert);
    void EndLoop();
    // dst.mask = the vec4 at index idx.chan of the uniform block with this fetch buffer id
    void Fetch(int dst, u8 mask, int idxGpr, int idxChan, u32 buffer);
    void Fail(const char *why) { if (!fail_) fail_ = why; }
    const char *Failed() const { return fail_; }

    // registers below fixedGprs hold the attributes and keep their numbers; the others are renumbered (live ranges). nullptr on success, else the reason (program not usable)
    const char *Assemble(const Export *exports, u32 numExports, u32 fixedGprs, Program &out);

    u32 NumOps() const { return n_; }

private:
    struct Group {
        u16 op[5];       // op index per slot x y z w t, kNone
        u8 bank[5];
        u8 nlit;
        u16 cfile[2];    // uniform (sel << 1 | half) read ports taken
        u8 ncf;
        u16 clause;
        u32 lit[4];
        u8 port[3][4];   // GPR per cycle, channel; 0xFF free
    };
    struct Clause {
        u16 first, count;      // groups
        u16 slots;             // qwords with literals
        uint64_t lines;        // uniform lines used: bit (block * 16 + line)
        u8 cfop;
    };
    static constexpr u16 kNone = 0xFFFF;

    void Dce(const Export *exports, u32 numExports);
    u32 Allocate(Export *exports, u32 numExports, u32 fixedGprs);
    struct Range { int first, last; u16 reg, tie, next, start; u8 gpr, pick[2], use; };  // reg = vreg * 4 + channel; pick per pass
    static constexpr u32 kMaxRanges = 24000, kSpread = 24;
    u32 maxOps_ = kMaxOps / 2, maxGroups_ = kMaxGroups / 2, maxClauses_ = kMaxClauses / 2, maxCf_ = kMaxCf / 2;
    u32 maxRanges_ = kMaxRanges / 2, maxBody_ = kMaxGroups * 4;  // dwords
    u16 NewRange(u32 reg, int last);
    u16 Tied(u16 a) const;
    u32 Levels(u32 begin, u32 end);
    void LevelOrder();
    void ScheduleBlock(u32 begin, u32 end);
    void PlaceLevel(u16 head, u32 levelStart);
    bool TryGroup(u32 g, Op &op, u16 idx);
    bool Ports(Group &g, const u16 ops[5], u8 bank[5]);
    u32 NewGroup(bool newClause);
    void EmitClauses(u32 firstClause);
    u32 AddCf(u32 w0, u32 w1);
    void Push(bool loop);
    void Pop(bool loop);
    void PopStack();
    static bool Windows(uint64_t lines, KcLock kc[2]);

    struct Product { Src a, b; u32 va, vb, vd; u16 depth, region; };
    bool Holds(const Src &s, Product &p) const;
    void Defined(int dst, u32 mask);
    bool fuse_ = false;
    static constexpr u32 kMaxSums = 2048;
    struct Sum { u16 op, mul[2]; Src a[2], b[2]; };  // an ADD of one or two products
    void Fuse(const Export *exports, u32 numExports);
    Sum sum_[kMaxSums];
    u32 sums_ = 0;
    u16 value_[128 * 4], srcValue_[kMaxOps + 1][3];  // a value is named by its operation + 1; a MOV keeps the name
    u8 uses_[kMaxOps + 2];
    u32 version_[128 * 4];          // counts writes, 0 = none
    Product product_[128 * 4];      // valid while the versions and the region match
    u16 region_[kMaxDepth], regions_ = 0, regionDepth_ = 0, loopFrom_ = 0, loopSave_[kMaxDepth];

    Op ops_[kMaxOps + 1];
    Op sorted_[kMaxOps];
    u32 n_ = 0;
    const char *fail_ = nullptr;

    Range range_[kMaxRanges];
    u32 ranges_ = 0;
    u16 opRange_[kMaxOps + 1][4], startHead_[kMaxOps + 2];  // ranges of the sources and of the result

    Group groups_[kMaxGroups];
    u32 ng_ = 0;
    Clause clauses_[kMaxClauses];
    u32 nc_ = 0;
    u16 levelHead_[kMaxOps], levelTail_[kMaxOps];
    u16 lastWrite_[128 * 4], lastRead_[128 * 4];     // group + 1
    u16 lvRead_[128 * 4], lvWriteA_[128 * 4], lvWriteF_[128 * 4], lvStamp_[128 * 4];
    u16 stamp_ = 0;

    struct CfWord { u32 w0, w1; u8 kind; };  // kind: 0 plain, 1 = w0 is a body offset (ALU), 2 = fetch body offset
    CfWord cf_[kMaxCf];
    u32 ncf_ = 0;
    u32 body_[kMaxGroups * 8];  // clause bodies, qword units from the body start
    u32 nb_ = 0;           // dwords
    bool labelAtEnd_ = false;
    u32 push_ = 0, loop_ = 0, maxStack_ = 0;
    Stats st_{};
};

}  // namespace r700
