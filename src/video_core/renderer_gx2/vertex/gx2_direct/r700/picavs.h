// Copy of gxlab guests/3ds/i9/picavs.h at d1f0b22 (branch citra-i9), tested there (guests/3ds/i9/i9test.cpp): change it there, then copy (tabs to 4 spaces).
// PICA200 vertex program -> GX2 vertex shader, without GLSL (design notes not included).
// Same semantics as Azahar's GLSL generator with gx2_vs_gsel + gx2_vs_nofma, same uniform blocks (0 = vs_pica_data:
// b, i[4], f[96]; 1 = vs_data), same varyings and attributes, so it links with CafeGLSL pixel shaders.
// Compile() returns nullptr, or the reason the program is not covered (the caller compiles GLSL then).
#pragma once
#include <cstring>

#include "backend.h"

namespace i9 {

using r700::u16;
using r700::u32;
using r700::u8;

enum LoadFlags : u8 { LF_FLOAT = 1, LF_SINT = 2, LF_UINT = 4, LF_ZEROW = 8, LF_ONEW = 16 };  // = Azahar's AttribLoadFlags

struct VsInput {
    const u32 *code = nullptr;     // host-order words
    u32 codeWords = 0;
    const u32 *swizzle = nullptr;
    u32 swizzleWords = 0;
    u32 mainOffset = 0;
    u8 numOutputs = 0;
    u8 outputMap[16];              // output register -> output attribute (>= numOutputs: not written)
    u8 semAttr[24], semComp[24];   // rasterizer semantic -> attribute, component (attribute >= numOutputs: 1.0)
    u8 loadFlags[16];
    bool sanitizeMul = false, geometryShader = false, clipPlanes = false;
};

struct VsRegs {  // the GX2VertexShader regs struct, field for field
    u32 sq_pgm_resources_vs, vgt_primitiveid_en, spi_vs_out_config, num_spi_vs_out_id, spi_vs_out_id[10], pa_cl_vs_out_cntl,
        sq_vtx_semantic_clear, num_sq_vtx_semantic, sq_vtx_semantic[32], vgt_strmout_buffer_en, vgt_vertex_reuse_block_cntl, vgt_hos_reuse_depth;
};

struct VsOutput {
    r700::Program prog;  // prog.code / cap set by the caller
    VsRegs regs;
    u16 inputs = 0;      // input registers read (attribute location = register)
    u32 picaOps = 0;     // PICA instructions translated, calls inlined
};

// planted bugs for the tests (r700::gMutant, builds with AZAHAR_R700_MUTANTS)
constexpr int kMutants[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30};

class Compiler {  // about 1.5 MB, reused between programs
public:
    const char *Compile(const VsInput &in, VsOutput &out);
    // MULADD_IEEE where CafeGLSL has it, so that positions are the same bits; false: MUL_IEEE + ADD, each rounded (PICA results, as Azahar on a PC)
    bool fused = true;

private:
    struct Val { r700::Src c[4]; u32 lit = 0; };
    struct Jump { u32 label, guardedTo; u8 gpr, chan; };
    struct Sub { Jump jumps[16]; u32 n = 0; u32 begin = 0, end = 0; };
    struct FetchSlot { int base = -1; u8 areg = 0, sel = 0; r700::Src cond; };

    void Scan();
    void Range(u32 begin, u32 end, Sub &sub, u32 depth, bool inLoop);
    void Instr(u32 w);
    void Arith(u32 w);
    void Mad(u32 w);
    void Emit();
    r700::Src Cond(u32 w, bool &invert);
    r700::Src UniBool(u32 id);
    void Source(u32 reg, u32 areg, u32 desc, int which, u32 comps, r700::Src v[4]);
    r700::Src Tmp();
    r700::Src Put(u16 op, r700::Src a, r700::Src b = {}, r700::Src c = {}, u32 lit = 0);
    void To(r700::Src d, u16 op, r700::Src a, r700::Src b = {}, r700::Src c = {}, u32 lit = 0);
    bool Dest(u32 dst, r700::Src d[4]);
    void PerComp(u32 mask, const r700::Src d[4], u16 op, const r700::Src *a, const r700::Src *b, const r700::Src *c);
    void Mark() { for (FetchSlot &f : fetch_) f.base = -1; }
    r700::Src NewFlag();
    r700::Src Kept(const r700::Src &v, const r700::Src d[4], u32 mask);
    u32 Desc(u32 i) const { return i < in_->swizzleWords ? in_->swizzle[i] : 0; }
    void Fail(const char *why) { b_.Fail(why); }

    r700::Builder b_;
    const VsInput *in_ = nullptr;
    VsOutput *out_ = nullptr;
    u16 inputs_ = 0, temps_ = 0, outs_ = 0;
    u8 inGpr_[16], tmpGpr_[16], outGpr_[16];
    u32 gpr_ = 0, flagNext_ = 0, flagBase_ = 0;
    u32 scratch_ = 0, scratchN_ = 0, scratchAt_ = 0, fetchGpr_ = 0, fetchN_ = 0, fetchAt_ = 0;
    FetchSlot fetch_[8];
    r700::Src cc_[2], addr_[3], loopCnt_, endFlag_;
    bool endPending_ = false, ended_ = false;
    u32 loops_ = 0, visits_ = 0, calls_ = 0, ends_ = 0;
    bool usesAddr_ = false;
    u32 color_ = 0, gather_ = 0, firstFree_ = 0;
    u32 forbid_[40], nf_ = 0;  // pcs a jump may not target: an IF side followed by its ELSE, a loop body's end
};

}  // namespace i9
