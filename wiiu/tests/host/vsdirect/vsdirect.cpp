// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Shared pieces of the vsdirect tests (vsdirect.h): inputs, running microcode and the references, program data.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#include "pica_ref.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/pica/shader_unit.h"
#include "video_core/shader/shader_interpreter.h"
#include "vsdirect.h"

namespace AzaharVsDirect {

VarMap gVar;
int gMad;

namespace {

const int kVarComps[7] = {4, 2, 2, 2, 1, 4, 3};
const char *const kVarName[7] = {"primary_color", "texcoord0", "texcoord1", "texcoord2", "texcoord0_w", "normquat", "view"};

u32 Pick(Rng &r, u32 n) { return std::uniform_int_distribution<u32>(0, n - 1)(r); }

float Val(Rng &r, int kind) {  // kind 0 plain numbers, 1 small integers, 2 + specials
    static const u32 special[] = {0, 0x80000000, 0x7F800000, 0xFF800000, 0x7FC00000, 0x00000001, 0x80000001, 0x007FFFFF,
                                  0x00800000, 0x7F7FFFFF, 0xFF7FFFFF, 0x3F800000, 0xBF800000, 0x3F7FFFFF, 0x4B000000, 0xCF000000};
    if (kind >= 2 && Pick(r, 4) == 0) return i9::PicaRef::F(special[Pick(r, 16)]);
    if (kind == 1 || Pick(r, 3) == 0) return float(int(Pick(r, 60)) - (kind == 1 ? 0 : 20));
    return std::uniform_real_distribution<float>(-4.f, 4.f)(r);
}

struct Inputs {
    float f[96][4], v[16][4];
    u32 b;
    u8 i[4][4];
    bool flip;
    std::vector<u32> block0, block1;
};

void MakeInputs(Rng &r, Inputs &s, int kind) {
    for (auto &x : s.f) for (float &y : x) y = Val(r, kind);
    for (auto &x : s.v) for (float &y : x) y = Val(r, kind == 0 && Pick(r, 2) ? 1 : kind);
    s.b = r() & 0xFFFF;
    for (auto &x : s.i) { x[0] = u8(Pick(r, 5)); x[1] = u8(Pick(r, 8)); x[2] = u8(Pick(r, 4)); x[3] = 0; }
    s.flip = Pick(r, 2);
    if (Pick(r, 4) == 0) s.v[0][2] = s.v[0][3] * (Pick(r, 2) ? -1.000005f : 0.0000005f);  // the near plane and w = 0 windows
    s.block0.assign(101 * 4, 0);
    s.block0[0] = s.b;
    for (int k = 0; k < 4; k++) for (int c = 0; c < 4; c++) s.block0[4 + 4 * k + c] = s.i[k][c];
    std::memcpy(&s.block0[20], s.f, sizeof s.f);
    s.block1 = {0, s.flip, 0, 0, 0, 0, 0, 0};
}

int ParamOf(const i9::VsRegs &r, int id) {
    for (u32 k = 0; k < 40; k++) if (int(r.spi_vs_out_id[k / 4] >> (8 * (k % 4)) & 0xFF) == id) return int(k);
    return -1;
}

bool RunVm(r700::Vm &vm, const Shader &s, const Inputs &in, bool flush, const u8 *loadFlags) {
    vm = r700::Vm();
    vm.flush = flush;
    vm.mad = gMad;
    std::memset(vm.gpr, 0xCD, sizeof vm.gpr);
    for (u32 k = 0; k < s.regs->num_sq_vtx_semantic; k++) {
        const u32 loc = s.regs->sq_vtx_semantic[k];
        if (loc >= 16) continue;
        for (int c = 0; c < 4; c++)
            vm.gpr[k + 1][c] = loadFlags[loc] & (i9::LF_SINT | i9::LF_UINT) ? u32(int32_t(in.v[loc][c])) : i9::PicaRef::U(in.v[loc][c]);
    }
    vm.block[0] = in.block0.data(); vm.blockVec4[0] = 101;
    vm.block[1] = in.block1.data(); vm.blockVec4[1] = 2;
    return vm.Run(s.code, s.size);
}

bool Same(u32 a, float f, bool flush) {
    const u32 b = i9::PicaRef::U(f);
    if (a == b) return true;
    if ((a & 0x7FFFFFFF) > 0x7F800000 && (b & 0x7FFFFFFF) > 0x7F800000) return true;  // any NaN
    return flush && !(a & 0x7F800000) && !(b & 0x7F800000) && (a ^ b) >> 31 == 0;
}

// first difference as text, empty = equal
std::string Diff(const r700::Vm &vm, const i9::VsRegs &regs, const i9::PicaRef::Vtx &v, bool flush) {
    char t[128];
    const auto cmp = [&](const u32 *a, const float *b, int n, const char *what) {
        for (int k = 0; k < n; k++)
            if (!Same(a[k], b[k], flush)) {
                std::snprintf(t, sizeof t, "%s.%c %08x want %08x", what, "xyzw"[k], a[k], i9::PicaRef::U(b[k]));
                return true;
            }
        return false;
    };
    if (!vm.posDone) return "no position";
    if (cmp(vm.pos, v.pos, 4, "pos")) return t;
    const float *const val[7] = {v.color, v.tc0, v.tc1, v.tc2, &v.tc0w, v.quat, v.view};
    for (int k = 0; k < 7; k++) {
        const int p = ParamOf(regs, gVar.id[k]);
        if (p < 0 || !(vm.paramMask >> p & 1)) return std::string("missing ") + kVarName[k];
        if (cmp(vm.param[p], val[k], kVarComps[k], kVarName[k])) return t;
    }
    return "";
}

void SetRef(i9::PicaRef &ref, const Prog &p, const Inputs &in, bool azahar, bool flush) {
    ref.in = &p.in; ref.azahar = azahar; ref.flush = flush;
    std::memcpy(ref.input, in.v, sizeof in.v);
    for (int k = 0; k < 16; k++) {
        if (p.in.loadFlags[k] & (i9::LF_SINT | i9::LF_UINT))
            for (int c = 0; c < 4; c++) {
                const int32_t n = int32_t(in.v[k][c]);
                ref.input[k][c] = p.in.loadFlags[k] & i9::LF_UINT ? float(u32(n)) : float(n);
            }
        if (p.in.loadFlags[k] & i9::LF_ZEROW) ref.input[k][3] = 0;
        if (p.in.loadFlags[k] & i9::LF_ONEW) ref.input[k][3] = 1;
    }
    ref.f = in.f; ref.b = in.b;
    std::memcpy(ref.i, in.i, sizeof in.i);
}

std::unique_ptr<Pica::ShaderSetup> Setup(const Prog &p) {
    auto setup = std::make_unique<Pica::ShaderSetup>();
    Pica::ProgramCode c{};
    Pica::SwizzleData s{};
    std::copy(p.code.begin(), p.code.end(), c.begin());
    std::copy(p.swz.begin(), p.swz.end(), s.begin());
    setup->UpdateProgramCode(c);
    setup->UpdateSwizzleData(s);
    return setup;
}

// where the first difference is, with the known cause of the run if any
std::string Where(const std::string &d, const i9::PicaRef &ref) {
    const bool zeroSign = d.find("00000000") != std::string::npos && d.find("80000000") != std::string::npos;
    return d.substr(0, d.find_first_of(". ")) +
           (zeroSign ? ", sign of zero" : ref.nanCmp ? ", run compares a NaN" : ref.infZero ? ", run has inf * 0" : "");
}

// Azahar's interpreter on one input set; true if any of the 16 outputs differs from ref
bool AzaharDiffers(const Prog &p, Pica::ShaderSetup &setup, const Inputs &in, const i9::PicaRef &ref, const i9::PicaRef &now,
                   bool &differs) {
    static Pica::Shader::InterpreterEngine engine;
    auto unit = std::make_unique<Pica::ShaderUnit>();
    for (int i = 0; i < 96; i++) for (int c = 0; c < 4; c++) setup.uniforms.f[i][c] = Pica::f24::FromFloat32(in.f[i][c]);
    for (int i = 0; i < 16; i++) setup.uniforms.b[i] = in.b >> i & 1;
    for (int i = 0; i < 4; i++) setup.uniforms.i[i] = {in.i[i][0], in.i[i][1], in.i[i][2], in.i[i][3]};
    for (int i = 0; i < 16; i++) for (int c = 0; c < 4; c++) unit->input[i][c] = Pica::f24::FromFloat32(ref.input[i][c]);
    engine.SetupBatch(setup, p.in.mainOffset);
    engine.Run(setup, *unit);
    bool bad = false;
    differs = false;
    for (int i = 0; i < 16; i++)
        for (int c = 0; c < 4; c++) {
            const u32 got = i9::PicaRef::U(unit->output[0][i][c].ToFloat32());
            bad |= !Same(got, ref.out[i][c], false);
            if (p.in.outputMap[i] < p.in.numOutputs) differs |= !Same(got, now.out[i][c], false);
        }
    return bad;
}

}  // namespace

std::string Check(const Prog &p, const Shader &s, int sets, u32 seed, T2 &t) {
    Rng r(seed);
    auto in = std::make_unique<Inputs>();
    auto vm = std::make_unique<r700::Vm>();
    std::string first;
    for (int k = 0; k < sets; k++) {
        const int kind = k % 4 == 0 ? 0 : k % 4 == 1 ? 1 : 2;
        const bool flush = k % 8 >= 6;
        MakeInputs(r, *in, kind);
        i9::PicaRef ref;
        SetRef(ref, p, *in, false, flush);
        if (!ref.Run()) { t.refErr++; continue; }
        if (ref.quirk) t.quirks++;
        t.runs++;
        const std::string d = !RunVm(*vm, s, *in, flush, p.in.loadFlags) ? std::string(vm->err)
                                                                          : Diff(*vm, *s.regs, ref.Emit(in->flip), flush);
        if (d.empty()) continue;
        t.where[Where(d, ref)]++;
        if (first.empty()) first = "set " + std::to_string(k) + (flush ? " flush: " : ": ") + d;
        t.bad++;
    }
    return first;
}

void CheckRef(const Prog &p, int sets, u32 seed, T2 &t) {
    auto setup = Setup(p);
    Rng r(seed);
    auto in = std::make_unique<Inputs>();
    for (int k = 0; k < sets; k++) {
        MakeInputs(r, *in, k % 4 == 0 ? 0 : k % 4 == 1 ? 1 : 2);
        i9::PicaRef ref, now;
        SetRef(ref, p, *in, true, false);
        SetRef(now, p, *in, false, false);
        if (!ref.Run() || !now.Run()) { t.refErr++; continue; }
        t.refAz++;
        bool differs = false;
        t.refAzBad += AzaharDiffers(p, *setup, *in, ref, now, differs);
        t.azDiffers += differs;
    }
}

int ScanAll(const Shader &s, r700::ScanStats &st, const std::string &name, int &shown) {
    return r700::Scan(s.code, s.size, s.regs->sq_pgm_resources_vs & 0xFF, s.regs->sq_pgm_resources_vs >> 8 & 0xFF, st,
                      [&](const char *m) { if (shown++ < 10) std::printf("  T3 %s: %s\n", name.c_str(), m); });
}

// fields that must be equal; GPR / stack counts, program size and semantic order may differ
std::string RegDiff(const i9::VsRegs &a, const i9::VsRegs &b) {
    std::string d;
    char t[80];
    const auto cmp = [&](const char *n, u32 x, u32 y) {
        if (x != y) { std::snprintf(t, sizeof t, "%s %x / %x; ", n, x, y); d += t; }
    };
    cmp("res(no gprs, stack)", a.sq_pgm_resources_vs & ~0xFFFFu, b.sq_pgm_resources_vs & ~0xFFFFu);
    cmp("primid", a.vgt_primitiveid_en, b.vgt_primitiveid_en);
    cmp("outcfg", a.spi_vs_out_config, b.spi_vs_out_config);
    cmp("nid", a.num_spi_vs_out_id, b.num_spi_vs_out_id);
    for (int k = 0; k < 10; k++) cmp("id", a.spi_vs_out_id[k], b.spi_vs_out_id[k]);
    cmp("clvs", a.pa_cl_vs_out_cntl, b.pa_cl_vs_out_cntl);
    cmp("semclr", a.sq_vtx_semantic_clear, b.sq_vtx_semantic_clear);
    cmp("nsem", a.num_sq_vtx_semantic, b.num_sq_vtx_semantic);
    for (int k = 0; k < 32; k++) cmp("sem", a.sq_vtx_semantic[k], b.sq_vtx_semantic[k]);
    cmp("strm", a.vgt_strmout_buffer_en, b.vgt_strmout_buffer_en);
    cmp("reuse", a.vgt_vertex_reuse_block_cntl, b.vgt_vertex_reuse_block_cntl);
    cmp("hos", a.vgt_hos_reuse_depth, b.vgt_hos_reuse_depth);
    return d;
}

const char *Direct::Compile(const Prog &p) {
    out = i9::VsOutput();
    out.prog.code = buf.data();
    out.prog.cap = u32(buf.size());
    c->fused = true;
    c->loops = loops;
    return c->Compile(p.in, out);
}

void Finish(Prog &p) {
    p.swz.resize(128);
    i9::VsInput &in = p.in;
    const auto &s = p.cfg.state;
    in.code = p.code.data(); in.codeWords = u32(p.code.size());
    in.swizzle = p.swz.data(); in.swizzleWords = u32(p.swz.size());
    in.mainOffset = s.main_offset;
    in.numOutputs = u8(s.num_outputs);
    for (int i = 0; i < 16; i++) in.outputMap[i] = u8(s.output_map[i] < 16 ? s.output_map[i] : 16);
    const auto m = s.gs_state.GetSemanticMaps();
    for (int i = 0; i < 24; i++) {
        in.semAttr[i] = u8(m[i].attribute_index < s.gs_state.gs_output_attributes_count ? m[i].attribute_index : 255);
        in.semComp[i] = u8(m[i].component_index);
    }
    for (int i = 0; i < 16; i++) in.loadFlags[i] = u8(p.ex.load_flags[i]);
    in.sanitizeMul = p.ex.sanitize_mul; in.geometryShader = p.ex.use_geometry_shader; in.clipPlanes = p.ex.use_clip_planes;
}

std::string DataPath(const char *file) { return std::string(AZAHAR_HOST_TEST_DATA_VSDIRECT "/") + file; }

}  // namespace AzaharVsDirect
