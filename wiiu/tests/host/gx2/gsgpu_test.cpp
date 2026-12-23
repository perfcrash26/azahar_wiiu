// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// gsgpu (B3): geometry-shader draws on the GPU, the pure parts (renderer_gx2/vertex/gx2_direct/gs_route.h).
// Route rule on the registers, the compiler's inputs from them (the MHST pair compiles, the compiler's
// refusals pass through), the program key, the per-instance vertex list, the gs_pica_data block and
// the GS state left as the CPU path leaves it. The compiler's GS execution tests are in gxlab
// (i9test G1-G5, branch citra-b2gs).
#include <algorithm>
#include <array>
#include <cmath>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include "video_core/pica/regs_internal.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/pica_types.h"
#include "video_core/renderer_gx2/vertex/gx2_direct/gs_route.h"
#include "video_core/shader/generator/shader_uniforms.h"
#include "video_core/pica/output_vertex.h"
#include "video_core/pica/shader_unit.h"
#include "video_core/shader/shader_interpreter.h"
#include "../vsdirect/r700_interp.h"

using GX2::GsGpu::Reason;
using Pica::PipelineRegs;
using Regs = Pica::RegsInternal;
using Pica::Shader::Generator::VSPicaUniformData;

namespace {

// The MHST pair (vsdirect/data/mhst-gs.txt): registers, programs, load flags as FillExtraConfig gives them
struct Pair {
    std::unique_ptr<Regs> regs = std::make_unique<Regs>();
    std::unique_ptr<Pica::ShaderSetup> vs = std::make_unique<Pica::ShaderSetup>();
    std::unique_ptr<Pica::ShaderSetup> gs = std::make_unique<Pica::ShaderSetup>();
    u8 flags[16] = {};
    bool ok = false;
};

std::unique_ptr<Pair> Load(const char* name) {
    auto p = std::make_unique<Pair>();
    std::memset(static_cast<void*>(p->regs.get()), 0, sizeof(Regs));
    std::ifstream f(std::string(AZAHAR_HOST_TEST_DATA_VSDIRECT "/") + name);
    if (!f)
        return p;
    Regs& r = *p->regs;
    u64 vs_map = 0;
    u32 fmt[16] = {}, cnt[16] = {}, nattr = 0;
    bool def[16] = {};
    bool code = false;
    for (std::string l; std::getline(f, l);) {
        std::istringstream s(l);
        std::string tag, a, b, x;
        s >> tag >> a;
        if (tag == "GD4PR" && a == "main") {
            u32 vm, gm;
            s >> x >> std::hex >> vm >> x >> gm;
            r.vs.main_offset.Assign(vm);
            r.gs.main_offset.Assign(gm);
        } else if (tag == "GD4PR" && (a == "vsregs" || a == "gsregs")) {
            u32 in, lo, hi, out;
            s >> x >> std::hex >> in >> x >> lo >> hi >> x >> out;
            auto& u = a == "vsregs" ? r.vs : r.gs;
            u.input_buffer_config = in;
            u.input_attribute_to_register_map_low = lo;
            u.input_attribute_to_register_map_high = hi;
            u.output_mask.Assign(out);
            if (a == "vsregs")
                vs_map = static_cast<u64>(hi) << 32 | lo;
        } else if (tag == "GD4PR" && a == "gsconf") {
            u32 mode, topo, total;
            s >> x >> mode >> x >> x >> x >> x >> x >> x >> x >> topo >> x >> total;
            r.pipeline.gs_config.mode.Assign(static_cast<PipelineRegs::GSMode>(mode));
            r.pipeline.triangle_topology.Assign(static_cast<PipelineRegs::TriangleTopology>(topo));
            r.pipeline.vs_outmap_total_minus_1_a.Assign(total - 1);
            r.pipeline.vs_outmap_total_minus_1_b.Assign(total - 1);
            r.pipeline.use_gs.Assign(PipelineRegs::UseGS::Yes);
        } else if (tag == "GD4PR" && a == "sem") {
            u32 n;
            s >> x >> n;
            r.rasterizer.vs_output_total.Assign(n);
            for (u32 k = 0; k < 7; k++) {
                u32 w = 0;
                s >> std::hex >> w;
                r.rasterizer.vs_output_attributes[k].raw = w;
            }
        } else if (tag == "GD4PR" && a == "attrs") {
            s >> nattr;
            for (u32 k = 0; k < nattr; k++) {
                std::string t;
                s >> t;
                unsigned i, fm, c;
                if (std::sscanf(t.c_str(), "%u:%ux%u", &i, &fm, &c) == 3 && i < 16)
                    fmt[i] = fm, cnt[i] = c, def[i] = t.back() == 'd'; // "d": a default attribute

            }
        } else if (tag == "GD4PU" && (a == "vs" || a == "gs")) {
            // uniforms: "f<n> x y z w" (hex floats), "b <bits> i x,y,z,w x4" (bits: 4 hex digits or 16 0/1)
            auto& u = (a == "vs" ? *p->vs : *p->gs).uniforms;
            s >> b;
            if (b.size() > 1 && b[0] == 'f') {
                const u32 j = static_cast<u32>(std::stoul(b.substr(1)));
                std::string v[4];
                s >> v[0] >> v[1] >> v[2] >> v[3];
                if (j < u.f.size())
                    u.f[j] = Common::MakeVec(Pica::f24::FromFloat32(std::strtof(v[0].c_str(), nullptr)),
                                             Pica::f24::FromFloat32(std::strtof(v[1].c_str(), nullptr)),
                                             Pica::f24::FromFloat32(std::strtof(v[2].c_str(), nullptr)),
                                             Pica::f24::FromFloat32(std::strtof(v[3].c_str(), nullptr)));
            } else if (b == "b") {
                std::string bits, it;
                s >> bits >> it;
                for (u32 j = 0; j < 16; j++)
                    u.b[j] = bits.size() == 16 ? bits[j] == '1' : (std::stoul(bits, nullptr, 16) >> j & 1) != 0;
                for (u32 j = 0; j < 4; j++) {
                    std::string q;
                    unsigned x0 = 0, x1 = 0, x2 = 0, x3 = 0;
                    if (s >> q && std::sscanf(q.c_str(), "%u,%u,%u,%u", &x0, &x1, &x2, &x3) == 4)
                        u.i[j] = Common::MakeVec<u8>(static_cast<u8>(x0), static_cast<u8>(x1), static_cast<u8>(x2),
                                                     static_cast<u8>(x3));
                }
            }
        } else if (tag == "GD4PC") {
            s >> b;
            u32 at;
            s >> std::hex >> at;
            auto& setup = a == "vs" ? *p->vs : *p->gs;
            for (u32 w; s >> std::hex >> w; at++) {
                if (b == "code")
                    setup.UpdateProgramCode(at, w), code = true;
                else
                    setup.UpdateSwizzleData(at, w);
            }
        }
    }
    // renderer_gx2 FillExtraConfig (intattr=1): float as it is, UBYTE unsigned, other integers signed,
    // fewer than 4 elements: w = 1; default attributes stay float (MHST: attributes 0-7 load registers 0-7)
    for (u32 a = 0; a < nattr && a < 16; a++) {
        const u32 reg = static_cast<u32>(vs_map >> (4 * a) & 15);
        if (def[a]) {
            p->flags[reg] = i9::LF_FLOAT;
            continue;
        }
        u8 lf = fmt[a] == 3 ? i9::LF_FLOAT : fmt[a] == 0 ? i9::LF_SINT : fmt[a] == 1 ? i9::LF_UINT : i9::LF_SINT;
        if (fmt[a] != 3 && cnt[a] < 4)
            lf |= i9::LF_ONEW;
        p->flags[reg] = lf;
    }
    for (u8& lf : p->flags)
        if (!lf)
            lf = i9::LF_FLOAT;
    p->ok = code && r.gs.main_offset != 0;
    return p;
}

struct Compiled {
    std::unique_ptr<i9::Compiler> c = std::make_unique<i9::Compiler>();
    std::vector<u8> buf = std::vector<u8>(1 << 18);
    i9::VsOutput out;
    i9::GsTopology topo;
    i9::VsInput vin;
    i9::GsInput gin;
    const char* Compile(const Pair& p) {
        GX2::GsGpu::FillInputs(*p.regs, *p.vs, *p.gs, p.flags, false, vin, gin);
        out = i9::VsOutput{};
        out.prog.code = buf.data();
        out.prog.cap = static_cast<u32>(buf.size());
        return c->CompileGs(vin, gin, out, topo);
    }
};

std::unique_ptr<Pair> LoadMhst() {
    return Load("mhst-gs.txt");
}

// One vertex of the compiled pair in the R700 interpreter: R0 = (corner, 0, 0, instance 0), the
// fetched inputs (sq_vtx_semantic) from `in`, every other GPR `fill` (a value no program writes
// on purpose); uniform blocks 0 / 2 from the pair's VS / GS uniforms, block 1 zero
struct Exec {
    std::unique_ptr<r700::Vm> vm = std::make_unique<r700::Vm>();
    bool ok = false;
};

Exec RunCorner(const Compiled& c, const Pair& p, u32 corner, u32 fill, const u32 (&in)[16][4]) {
    Exec e;
    r700::Vm& vm = *e.vm;
    for (auto& g : vm.gpr)
        for (u32& w : g)
            w = fill;
    vm.gpr[0][0] = corner;
    vm.gpr[0][1] = vm.gpr[0][2] = vm.gpr[0][3] = 0;
    const i9::VsRegs& r = c.out.regs;
    for (u32 k = 0; k < r.num_sq_vtx_semantic && k < 32; k++) {
        const u32 loc = r.sq_vtx_semantic[k];
        if (loc < 16)
            std::memcpy(vm.gpr[k + 1], in[loc], 16);
    }
    static VSPicaUniformData b0, b2;
    static std::array<u32, 8> b1{};
    b0.SetFromRegs(*p.vs);
    b2.SetFromRegs(*p.gs);
    vm.block[0] = reinterpret_cast<const u32*>(&b0);
    vm.blockVec4[0] = sizeof(b0) / 16;
    vm.block[1] = b1.data();
    vm.blockVec4[1] = 2;
    vm.block[2] = reinterpret_cast<const u32*>(&b2);
    vm.blockVec4[2] = sizeof(b2) / 16;
    e.ok = vm.Run(c.out.prog.code, c.out.prog.size);
    return e;
}

// Inputs as the fetch shader gives them: floats in [-2, 2], or small integers for integer loads
void MakeInputs(const Pair& p, u32 seed, u32 (&in)[16][4]) {
    for (u32 reg = 0; reg < 16; reg++)
        for (u32 c = 0; c < 4; c++) {
            seed = seed * 1664525u + 1013904223u;
            const float f = static_cast<float>(seed >> 8) / static_cast<float>(1u << 24) * 4.f - 2.f;
            const bool integer = (p.flags[reg] & (i9::LF_SINT | i9::LF_UINT)) != 0;
            in[reg][c] = integer ? (seed >> 24) : std::bit_cast<u32>(f);
        }
}

// The first export word that differs between two runs ("" = none)
std::string ExportDiff(const r700::Vm& a, const r700::Vm& b) {
    if (a.posDone != b.posDone || a.paramMask != b.paramMask)
        return "export set";
    for (u32 k = 0; k < 4; k++)
        if (a.pos[k] != b.pos[k])
            return "pos." + std::string(1, "xyzw"[k]);
    for (u32 n = 0; n < 32; n++)
        for (u32 k = 0; k < 4; k++)
            if ((a.paramMask >> n & 1) && a.param[n][k] != b.param[n][k])
                return "param" + std::to_string(n) + "." + std::string(1, "xyzw"[k]);
    return "";
}

// Every corner of every point: no export may depend on a GPR the program neither loads nor writes
// (on the GPU such a register holds what the last program left there: pictures that vary run to run)
// Azahar's CPU path for one point (as GeometryPipeline_Point): the VS on the interpreter, its
// outputs into the GS unit's inputs, the GS; each triangle's three vertices (winding applied as the
// rasterizer's assembler would see them: the GPU index list's order)
struct RefTri {
    Pica::AttributeBuffer v[3];
};
std::vector<RefTri> RunCpu(Pair& p, const u32 (&in)[16][4], Pica::ShaderUnit* keep_vs = nullptr,
                           Pica::GeometryShaderUnit* keep_gs = nullptr) {
    const Regs& r = *p.regs;
    Pica::AttributeBuffer input{};
    for (u32 a = 0; a <= r.vs.max_input_attribute_index; a++) {
        const u32 reg = r.vs.GetRegisterForAttribute(a);
        const bool integer = (p.flags[reg] & (i9::LF_SINT | i9::LF_UINT)) != 0;
        float f[4];
        for (u32 c = 0; c < 4; c++)
            f[c] = integer ? static_cast<float>(in[reg][c]) : std::bit_cast<float>(in[reg][c]);
        input[a] = Common::MakeVec(Pica::f24::FromFloat32(f[0]), Pica::f24::FromFloat32(f[1]),
                                   Pica::f24::FromFloat32(f[2]), Pica::f24::FromFloat32(f[3]));
    }
    Pica::Shader::InterpreterEngine engine;
    Pica::ShaderUnit fresh_vs;
    Pica::ShaderUnit& vsu = keep_vs ? *keep_vs : fresh_vs;
    vsu.LoadInput(r.vs, input);
    engine.SetupBatch(*p.vs, r.vs.main_offset);
    engine.Run(*p.vs, vsu);
    Pica::AttributeBuffer vs_out{};
    vsu.WriteOutput(r.vs, vs_out);

    std::vector<RefTri> tris;
    std::vector<Pica::AttributeBuffer> got;
    std::vector<bool> winds;
    bool wind = false;
    Pica::GeometryShaderUnit fresh_gs;
    Pica::GeometryShaderUnit& gsu = keep_gs ? *keep_gs : fresh_gs;
    // a prim emit: the winding setter (if set), then the slots 0 1 2 (PrimitiveAssembler: 1 0 2 after a winding)
    gsu.SetVertexHandlers(
        [&](const Pica::AttributeBuffer& v) {
            if (got.size() % 3 == 0)
                winds.push_back(std::exchange(wind, false));
            got.push_back(v);
        },
        [&] { wind = true; });
    gsu.ConfigOutput(r.gs);
    gsu.LoadInput(r.gs, vs_out);
    engine.SetupBatch(*p.gs, r.gs.main_offset);
    engine.Run(*p.gs, gsu);
    for (std::size_t k = 0; k + 2 < got.size(); k += 3) {
        const bool wd = winds[k / 3];
        tris.push_back(RefTri{{got[k + (wd ? 1 : 0)], got[k + (wd ? 0 : 1)], got[k + 2]}});
    }
    return tris;
}

// The value of semantic s (0-23) in an attribute buffer laid out as the rasterizer's attributes
float Semantic(const Regs& r, const Pica::AttributeBuffer& v, u32 s, bool& found) {
    found = false;
    for (u32 a = 0; a < std::min<u32>(r.rasterizer.vs_output_total, 7); a++)
        for (u32 c = 0; c < 4; c++)
            if ((r.rasterizer.vs_output_attributes[a].raw >> (8 * c) & 0x1F) == s) {
                found = true;
                return v[a][c].ToFloat32();
            }
    return 0.f;
}

bool Close(float a, float b) {
    if (std::isnan(a) || std::isnan(b))
        return std::isnan(a) && std::isnan(b);
    return std::fabs(a - b) <= 1e-3f * std::max(1.f, std::max(std::fabs(a), std::fabs(b)));
}

// The GPU pair against the CPU path, point by point: position x / y / w and colour of each corner
// of each triangle (as the GPU's index list orders them), for random inputs. gs_shift: added to every
// GS float uniform (both paths; the dumps' VS and GS uniforms are almost equal)
std::string CompareWithCpu(const char* name, u32 sets, float gs_shift = 0.f) {
    auto p = Load(name);
    if (!p->ok)
        return "not loaded";
    for (auto& f : p->gs->uniforms.f)
        f = Common::MakeVec(Pica::f24::FromFloat32(f.x.ToFloat32() + gs_shift),
                            Pica::f24::FromFloat32(f.y.ToFloat32() + gs_shift),
                            Pica::f24::FromFloat32(f.z.ToFloat32() + gs_shift),
                            Pica::f24::FromFloat32(f.w.ToFloat32() + gs_shift));
    Compiled c;
    if (const char* why = c.Compile(*p))
        return why;
    const Regs& r = *p->regs;
    for (u32 set = 0; set < sets; set++) {
        u32 in[16][4];
        MakeInputs(*p, 0x9E3779B9u + set * 104729u, in);
        const std::vector<RefTri> tris = RunCpu(*p, in);
        if (tris.size() * 3 != c.topo.numIndices)
            return "triangles: CPU " + std::to_string(tris.size()) + ", GPU " + std::to_string(c.topo.numIndices / 3);
        for (u32 t = 0; t < tris.size(); t++) {
            for (u32 k = 0; k < 3; k++) {
                const u32 corner = c.topo.index[3 * t + k];
                const Exec e = RunCorner(c, *p, corner, 0, in);
                if (!e.ok)
                    return std::string("vm: ") + e.vm->err;
                // the GPU's vertex k of triangle t against the CPU's (the order decides what culling keeps)
                bool any = false;
                std::string why;
                for (u32 j = k; j == k; j++) {
                    const auto& v = tris[t].v[j];
                    bool f;
                    const float x = Semantic(r, v, 0, f), y = Semantic(r, v, 1, f), w = Semantic(r, v, 3, f);
                    const float gx = std::bit_cast<float>(e.vm->pos[0]), gy = std::bit_cast<float>(e.vm->pos[1]),
                                gw = std::bit_cast<float>(e.vm->pos[3]);
                    bool ok = Close(gx, x) && Close(gy, y) && Close(gw, w);
                    for (u32 cc = 0; cc < 4 && ok; cc++) {
                        bool has;
                        const float col = Semantic(r, v, 8 + cc, has);
                        if (has)
                            ok = Close(std::bit_cast<float>(e.vm->param[1][cc]), std::min(std::fabs(col), 1.f));
                    }
                    for (u32 cc = 0; cc < 2 && ok; cc++) {
                        bool has;
                        const float tc = Semantic(r, v, 12 + cc, has);
                        if (has)
                            ok = Close(std::bit_cast<float>(e.vm->param[2][cc]), tc);
                    }
                    any = ok;
                    if (j == k)
                        why = "set " + std::to_string(set) + " tri " + std::to_string(t) + " vertex " +
                              std::to_string(k) + " (corner " + std::to_string(corner) + "): GPU pos " +
                              std::to_string(gx) + " " + std::to_string(gy) + " " + std::to_string(gw) +
                              " col " + std::to_string(std::bit_cast<float>(e.vm->param[1][3])) + " tc " +
                              std::to_string(std::bit_cast<float>(e.vm->param[2][0])) + " " +
                              std::to_string(std::bit_cast<float>(e.vm->param[2][1])) + "; CPU pos " +
                              std::to_string(x) + " " + std::to_string(y) + " " + std::to_string(w);
                }
                if (!any)
                    return why;
            }
        }
    }
    return "";
}

void CheckNoUnwrittenReads(const char* name) {
    auto p = Load(name);
    REQUIRE(p->ok);
    Compiled c;
    const char* why = c.Compile(*p);
    INFO(name << ": " << (why ? why : ""));
    REQUIRE(why == nullptr);
    for (u32 set = 0; set < 8; set++) {
        u32 in[16][4];
        MakeInputs(*p, 0x1234567u + set * 7919u, in);
        for (u32 corner = 0; corner < c.topo.corners; corner++) {
            const Exec a = RunCorner(c, *p, corner, 0x00000000u, in);
            const Exec b = RunCorner(c, *p, corner, 0x7F7FFFFFu, in); // largest finite float
            const Exec n = RunCorner(c, *p, corner, 0xBF800000u, in); // -1.0
            INFO(name << " set " << set << " corner " << corner << ": " << a.vm->err << b.vm->err);
            REQUIRE(a.ok);
            REQUIRE(b.ok);
            REQUIRE(n.ok);
            CHECK(ExportDiff(*a.vm, *b.vm) == "");
            CHECK(ExportDiff(*a.vm, *n.vm) == "");
        }
    }
}

// The dump's real points (GD4PL "v0v1": the first two vertices of each loader, float attributes) and
// default attributes (GD4PD), as the registers the VS loads (attribute -> register by the VS map)
bool RealInputs(const char* name, u32 point, u32 (&in)[16][4]) {
    std::ifstream f(std::string(AZAHAR_HOST_TEST_DATA_VSDIRECT "/") + name);
    u64 vs_map = 0;
    u32 cnt[16] = {};
    bool any = false;
    std::memset(in, 0, sizeof(in));
    for (std::string l; std::getline(f, l);) {
        std::istringstream s(l);
        std::string tag, a, x;
        s >> tag >> a;
        if (tag == "GD4PR" && a == "vsregs") {
            u32 inb, lo, hi;
            s >> x >> std::hex >> inb >> x >> lo >> hi;
            vs_map = static_cast<u64>(hi) << 32 | lo;
        } else if (tag == "GD4PR" && a == "attrs") {
            u32 n;
            s >> n;
            for (u32 k = 0; k < n; k++) {
                std::string t;
                unsigned i, fm, c;
                s >> t;
                if (std::sscanf(t.c_str(), "%u:%ux%u", &i, &fm, &c) == 3 && i < 16)
                    cnt[i] = c;
            }
        } else if (tag == "GD4PL") {
            // "loader <n> offset <hex> bytes <n> comps <a> [<a> ...] | v0v1 <hex>"
            u32 bytes = 0;
            std::vector<u32> comps;
            std::string hex;
            s >> x >> x >> x >> x >> std::dec >> bytes >> x;
            for (std::string t; s >> t && t != "|";)
                comps.push_back(static_cast<u32>(std::stoul(t)));
            s >> x >> hex;
            u32 off = 0;
            for (u32 attr : comps) {
                const u32 reg = static_cast<u32>(vs_map >> (4 * attr) & 15);
                for (u32 c = 0; c < 4; c++) {
                    float v = c == 3 ? 1.f : 0.f;
                    if (c < cnt[attr]) {
                        const std::size_t at = 2 * (point * bytes + off + 4 * c);
                        u32 w = 0;
                        for (u32 b = 0; b < 4 && at + 2 * b + 2 <= hex.size(); b++)
                            w |= static_cast<u32>(std::stoul(hex.substr(at + 2 * b, 2), nullptr, 16)) << (8 * b);
                        v = std::bit_cast<float>(w);
                    }
                    in[reg][c] = std::bit_cast<u32>(v);
                }
                off += 4 * cnt[attr];
                any = true;
            }
        } else if (tag == "GD4PD") {
            u32 attr;
            s >> std::dec >> attr;
            const u32 reg = static_cast<u32>(vs_map >> (4 * attr) & 15);
            for (u32 c = 0; c < 4; c++) {
                std::string v;
                s >> v;
                if (attr < 9)
                    in[reg][c] = std::bit_cast<u32>(std::strtof(v.c_str(), nullptr));
            }
        }
    }
    return any;
}

// Every semantic the rasterizer reads, GPU export against the CPU path's vertex (OutputVertex rules:
// colour min(|c|, 1)); "" = all equal
std::string CompareAllSemantics(const char* name, const u32 (&in)[16][4]) {
    auto p = Load(name);
    if (!p->ok)
        return "not loaded";
    Compiled c;
    if (const char* why = c.Compile(*p))
        return why;
    const Regs& r = *p->regs;
    const std::vector<RefTri> tris = RunCpu(*p, in);
    if (tris.size() * 3 != c.topo.numIndices)
        return "triangle count";
    std::string all;
    for (u32 t = 0; t < tris.size(); t++)
        for (u32 k = 0; k < 3; k++) {
            const Exec e = RunCorner(c, *p, c.topo.index[3 * t + k], 0, in);
            if (!e.ok)
                return std::string("vm: ") + e.vm->err;
            const auto gpu = [&](u32 s) -> float {
                const auto P = [&](u32 n, u32 cc) { return std::bit_cast<float>(e.vm->param[n][cc]); };
                switch (s) {
                case 0: return std::bit_cast<float>(e.vm->pos[0]);
                case 1: return std::bit_cast<float>(e.vm->pos[1]);
                case 2: return -std::bit_cast<float>(e.vm->pos[2]);
                case 3: return std::bit_cast<float>(e.vm->pos[3]);
                case 4: case 5: case 6: case 7: return P(0, s - 4);
                case 8: case 9: case 10: case 11: return P(1, s - 8);
                case 12: case 13: return P(2, s - 12);
                case 16: return P(3, 0);
                case 14: case 15: return P(4, s - 14);
                case 22: case 23: return P(5, s - 22);
                case 18: case 19: case 20: return P(6, s - 18);
                default: return 0.f;
                }
            };
            for (u32 s = 0; s < 24; s++) {
                bool has;
                float cpu = Semantic(r, tris[t].v[k], s, has);
                if (!has || s == 17 || s == 21)
                    continue;
                if (s >= 8 && s <= 11)
                    cpu = std::min(std::fabs(cpu), 1.f);
                if (!Close(gpu(s), cpu))
                    all += "tri " + std::to_string(t) + " v" + std::to_string(k) + " sem " + std::to_string(s) +
                           " gpu " + std::to_string(gpu(s)) + " cpu " + std::to_string(cpu) + "\n";
            }
        }
    return all;
}

void Copy(Regs& d, const Regs& s) {
    std::memcpy(static_cast<void*>(&d), &s, sizeof(Regs));
}

std::string Indices(const i9::GsTopology& t) {
    std::string s;
    for (u32 k = 0; k < t.numIndices; k++)
        s += (k ? " " : "") + std::to_string(t.index[k]);
    return s;
}

} // namespace

TEST_CASE("gsgpu route: the MHST registers take the GPU path; each rule gives its reason", "[gx2][gsgpu]") {
    auto p = LoadMhst();
    REQUIRE(p->ok);
    Regs& r = *p->regs;
    using GX2::GsGpu::Route;
    CHECK(Route(r, true, true) == Reason::Gpu);
    CHECK(Route(r, false, true) == Reason::Off);
    CHECK(Route(r, true, false) == Reason::Assembler);

    Regs m;
    Copy(m, r);
    m.pipeline.gs_config.mode.Assign(PipelineRegs::GSMode::FixedPrimitive);
    CHECK(Route(m, true, true) == Reason::NotPoint);
    Copy(m, r);
    m.pipeline.variable_primitive.Assign(1);
    CHECK(Route(m, true, true) == Reason::NotPoint);
    Copy(m, r);
    m.gs.input_buffer_config = r.gs.input_buffer_config | (1u << 8); // inputs to uniforms
    CHECK(Route(m, true, true) == Reason::NotPoint);
    Copy(m, r);
    m.pipeline.triangle_topology.Assign(PipelineRegs::TriangleTopology::List);
    CHECK(Route(m, true, true) == Reason::Topology);
    // vs_outmap_total != popcount(VS output_mask), or a != b
    Copy(m, r);
    m.vs.output_mask.Assign(0x7F);
    CHECK(Route(m, true, true) == Reason::VsOutputs);
    Copy(m, r);
    m.pipeline.vs_outmap_total_minus_1_b.Assign(6);
    CHECK(Route(m, true, true) == Reason::VsOutputs);
    // two points per invocation (GS 16 inputs, VS 8 outputs)
    Copy(m, r);
    m.gs.input_buffer_config = (r.gs.input_buffer_config & ~0xFu) | 15;
    CHECK(Route(m, true, true) == Reason::GsInputs);
    // the rule order: off first, then the mode, the assembler last
    CHECK(Route(m, false, false) == Reason::Off);
    m.pipeline.gs_config.mode.Assign(PipelineRegs::GSMode::VariablePrimitive);
    CHECK(Route(m, true, false) == Reason::NotPoint);
    for (u32 k = 0; k < static_cast<u32>(Reason::Count); k++)
        CHECK(std::string(GX2::GsGpu::Name(static_cast<Reason>(k))) != "?");
}

TEST_CASE("gsgpu reasons: the HWVS gs line's tail names each counted reason, in enum order", "[gx2][gsgpu]") {
    std::array<u64, 16> counts{};
    u64 total = 99;
    CHECK(GX2::GsGpu::CpuReasons(counts.data(), total).empty());
    CHECK(total == 0);
    counts[static_cast<u32>(Reason::NotCovered)] = 5;
    counts[static_cast<u32>(Reason::Topology)] = 2;
    counts[static_cast<u32>(Reason::Count)] = 7; // past Count: not a reason, not counted
    CHECK(GX2::GsGpu::CpuReasons(counts.data(), total) == ", topology 2, not covered 5");
    CHECK(total == 7);
}

TEST_CASE("gsgpu compile: the MHST pair from Azahar's registers is covered (4 corners, 0 1 2 1 3 2)", "[gx2][gsgpu]") {
    auto p = LoadMhst();
    REQUIRE(p->ok);
    Compiled c;
    const char* why = c.Compile(*p);
    INFO((why ? why : ""));
    REQUIRE(why == nullptr);
    CHECK(c.topo.corners == 4);
    CHECK(Indices(c.topo) == "0 1 2 1 3 2");
    // inputs as the CPU path loads them: VS outputs 0-7 in mask order, into GS registers 0-7
    CHECK(c.vin.numOutputs == 8);
    CHECK(c.gin.numInputs == 8);
    for (u32 a = 0; a < 8; a++)
        CHECK(c.gin.inputMap[a] == a);
    CHECK(c.gin.outputMask == 0xF);
    CHECK(c.gin.mainOffset == 0x8F);
    // semantics: position = attribute 0 xyzw, color = attribute 2 (0x0b0a0908)
    for (u32 s = 0; s < 4; s++)
        CHECK((c.gin.semAttr[s] == 0 && c.gin.semComp[s] == s));
    for (u32 s = 8; s < 12; s++)
        CHECK((c.gin.semAttr[s] == 1 && c.gin.semComp[s] == s - 8));
    CHECK(c.gin.semAttr[4] == 255); // quaternion: none
    CHECK(c.out.prog.size > 0);
    CHECK((c.out.regs.sq_pgm_resources_vs & 0xFF) <= 48);
}

TEST_CASE("gsgpu compile: the compiler's refusals pass through", "[gx2][gsgpu]") {
    auto p = LoadMhst();
    REQUIRE(p->ok);
    const u32 main = p->regs->gs.main_offset;
    const u32 first = p->gs->GetProgramCode()[main];
    {
        Compiled c;
        p->gs->UpdateProgramCode(main, 0x27u << 26 | 1u << 10); // IFU b0: flow control
        const char* why = c.Compile(*p);
        REQUIRE(why != nullptr);
        CHECK(std::string(why) == "GS flow control");
        p->gs->UpdateProgramCode(main, first);
    }
    {
        Compiled c;
        p->gs->UpdateProgramCode(main, 0x12u << 26); // MOVA
        const char* why = c.Compile(*p);
        REQUIRE(why != nullptr);
        CHECK(std::string(why) == "GS address register");
        p->gs->UpdateProgramCode(main, first);
    }
    {
        Compiled c;
        Regs saved;
        Copy(saved, *p->regs);
        p->regs->gs.input_buffer_config = (saved.gs.input_buffer_config & ~0xFu) | 15;
        const char* why = c.Compile(*p);
        REQUIRE(why != nullptr);
        CHECK(std::string(why) == "GS inputs per invocation != VS outputs");
        p->regs->pipeline.gs_config.mode.Assign(PipelineRegs::GSMode::FixedPrimitive);
        p->regs->gs.input_buffer_config = saved.gs.input_buffer_config;
        why = c.Compile(*p);
        REQUIRE(why != nullptr);
        CHECK(std::string(why) == "GS not Point mode");
        Copy(*p->regs, saved);
    }
    {
        Compiled c;
        const char* why = nullptr;
        GX2::GsGpu::FillInputs(*p->regs, *p->vs, *p->gs, p->flags, true, c.vin, c.gin);
        c.out.prog.code = c.buf.data();
        c.out.prog.cap = static_cast<u32>(c.buf.size());
        why = c.c->CompileGs(c.vin, c.gin, c.out, c.topo);
        REQUIRE(why != nullptr);
        CHECK(std::string(why) == "accurate multiply");
    }
    Compiled c; // restored: covered again
    CHECK(c.Compile(*p) == nullptr);
}

TEST_CASE("gsgpu key: equal for equal inputs, different for each input", "[gx2][gsgpu]") {
    auto p = LoadMhst();
    REQUIRE(p->ok);
    using GX2::GsGpu::Key;
    const Regs& r = *p->regs;
    const u64 k = Key(r, 1, 2, 3, 4, p->flags, false);
    CHECK(Key(r, 1, 2, 3, 4, p->flags, false) == k);
    CHECK(Key(r, 9, 2, 3, 4, p->flags, false) != k);
    CHECK(Key(r, 1, 9, 3, 4, p->flags, false) != k);
    CHECK(Key(r, 1, 2, 9, 4, p->flags, false) != k);
    CHECK(Key(r, 1, 2, 3, 9, p->flags, false) != k);
    CHECK(Key(r, 1, 2, 3, 4, p->flags, true) != k);
    u8 flags[16];
    std::memcpy(flags, p->flags, 16);
    flags[3] ^= i9::LF_ONEW;
    CHECK(Key(r, 1, 2, 3, 4, flags, false) != k);
    const auto changed = [&](auto edit) {
        Regs m;
        Copy(m, r);
        edit(m);
        return Key(m, 1, 2, 3, 4, p->flags, false) != k;
    };
    CHECK(changed([](Regs& m) { m.vs.main_offset.Assign(1); }));
    CHECK(changed([](Regs& m) { m.vs.output_mask.Assign(0x7F); }));
    CHECK(changed([](Regs& m) { m.gs.main_offset.Assign(0x90); }));
    CHECK(changed([](Regs& m) { m.gs.output_mask.Assign(0x7); }));
    CHECK(changed([](Regs& m) { m.gs.input_attribute_to_register_map_low ^= 1; }));
    CHECK(changed([](Regs& m) { m.gs.input_attribute_to_register_map_high ^= 1; }));
    CHECK(changed([](Regs& m) { m.gs.input_buffer_config ^= 1; }));
    CHECK(changed([](Regs& m) { m.rasterizer.vs_output_attributes[3].raw ^= 1; }));
    CHECK(changed([](Regs& m) { m.rasterizer.vs_output_total.Assign(3); }));
    CHECK(changed([](Regs& m) { m.pipeline.vs_outmap_total_minus_1_a.Assign(6); }));
    // registers the pair does not read do not change it
    CHECK(!changed([](Regs& m) { m.rasterizer.vs_output_attributes[6].raw ^= 1; })); // past vs_output_total
    CHECK(!changed([](Regs& m) { m.pipeline.num_vertices = 77; }));
}

TEST_CASE("gsgpu exec: the MHST pair's exports read no GPR it does not load or write", "[gx2][gsgpu]") {
    CheckNoUnwrittenReads("mhst-gs.txt");
}

TEST_CASE("gsgpu exec: the Pokemon OR title pair's exports read no GPR it does not load or write", "[gx2][gsgpu]") {
    CheckNoUnwrittenReads("pokeor-gs.txt");
}

TEST_CASE("gsgpu exec: the MHST pair draws what the CPU path draws", "[gx2][gsgpu]") {
    CHECK(CompareWithCpu("mhst-gs.txt", 16) == "");
}

TEST_CASE("gsgpu exec: the Pokemon OR title pair draws what the CPU path draws", "[gx2][gsgpu]") {
    CHECK(CompareWithCpu("pokeor-gs.txt", 16) == "");
}

TEST_CASE("gsgpu exec: the Pokemon OR title pair, real points: every semantic as the CPU path", "[gx2][gsgpu]") {
    for (u32 point = 0; point < 2; point++) {
        u32 in[16][4];
        REQUIRE(RealInputs("pokeor-gs.txt", point, in));
        // loader 0 (position, register 0), loader 2 (colour, register 3), default attribute 5 (register 1)
        CHECK(std::fabs(std::bit_cast<float>(in[0][0]) - (point ? 1.0f : 168.9f)) < (point ? 1e9f : 0.1f));
        CHECK(std::bit_cast<float>(in[3][0]) == 1.0f);
        CHECK(std::bit_cast<float>(in[1][0]) == 150.0f);
        for (u32 reg = 0; reg < 16; reg++)
            UNSCOPED_INFO("in r" << reg << " " << std::bit_cast<float>(in[reg][0]) << " " << std::bit_cast<float>(in[reg][1])
                                 << " " << std::bit_cast<float>(in[reg][2]) << " " << std::bit_cast<float>(in[reg][3]));
        INFO("point " << point);
        CHECK(CompareAllSemantics("pokeor-gs.txt", in) == "");
    }
}

TEST_CASE("gsgpu exec: the Pokemon OR title pair, CPU path: a point after another as a point alone", "[gx2][gsgpu]") {
    auto p = Load("pokeor-gs.txt");
    REQUIRE(p->ok);
    u32 a[16][4], b[16][4];
    REQUIRE(RealInputs("pokeor-gs.txt", 0, a));
    REQUIRE(RealInputs("pokeor-gs.txt", 1, b));
    Pica::ShaderUnit vsu;
    Pica::GeometryShaderUnit gsu;
    RunCpu(*p, a, &vsu, &gsu);
    const auto chained = RunCpu(*p, b, &vsu, &gsu);
    const auto alone = RunCpu(*p, b);
    REQUIRE(chained.size() == alone.size());
    std::string diff;
    for (u32 t = 0; t < alone.size(); t++)
        for (u32 k = 0; k < 3; k++)
            for (u32 s = 0; s < 24; s++) {
                bool h1, h2;
                const float x = Semantic(*p->regs, chained[t].v[k], s, h1), y = Semantic(*p->regs, alone[t].v[k], s, h2);
                if (h1 && !Close(x, y))
                    diff += "tri " + std::to_string(t) + " v" + std::to_string(k) + " sem " + std::to_string(s) +
                            " chained " + std::to_string(x) + " alone " + std::to_string(y) + "\n";
            }
    CHECK(diff == "");
}

TEST_CASE("gsgpu exec: the comparison catches the GS path's planted bugs (r700 mutants 31-37)", "[gx2][gsgpu]") {
    // 32 (banks never swap) and 34 (input map ignored) change nothing in these pairs: both write their
    // outputs before every EMIT and load the GS inputs in order (identity map)
    std::string missed;
    for (int m = 31; m <= 37; m++) {
        r700::gMutant = m;
        const bool caught = CompareWithCpu("mhst-gs.txt", 4, 0.25f) != "" || CompareWithCpu("pokeor-gs.txt", 4, 0.25f) != "";
        r700::gMutant = 0;
        if (!caught)
            missed += " " + std::to_string(m);
    }
    CHECK(missed == " 32 34");
}

TEST_CASE("gsgpu instances: one per point; indexed draws read the point's index", "[gx2][gsgpu]") {
    using GX2::GsGpu::InstanceSources;
    std::vector<u32> v;
    CHECK(InstanceSources(false, 5, 10, nullptr, false, v) == 5);
    CHECK(v == std::vector<u32>{10, 11, 12, 13, 14});
    const u8 i8[] = {3, 1, 3, 200};
    CHECK(InstanceSources(true, 4, 99, i8, false, v) == 4);
    CHECK(v == std::vector<u32>{3, 1, 3, 200}); // the vertex offset does not apply to indexed draws
    const u8 i16[] = {0x34, 0x12, 0x01, 0x00, 0xFF, 0xFF}; // little-endian, any host
    CHECK(InstanceSources(true, 3, 0, i16, true, v) == 3);
    CHECK(v == std::vector<u32>{0x1234, 1, 0xFFFF});
    CHECK(InstanceSources(true, 0, 0, i16, true, v) == 0);
    CHECK(v.empty());
}

TEST_CASE("gsgpu streams: 32-bit float streams fetched 8IN32 from word-swapped copies (Pokemon OR smoke)", "[gx2][gsgpu]") {
    using namespace GX2::GsGpu;
    // the Pokemon OR title pair's loaders (pokeor-gs.txt): four FLOAT_32_32_32 and one FLOAT_32; the
    // FLOAT_32 one fetched per instance with swap NONE drew thick orange smoke (console and Cemu)
    for (const u32 format : {0x806u, 0x80du, 0x811u, 0x813u}) {
        INFO("format " << std::hex << format);
        CHECK(IsFloat32Format(format));
        CHECK(InstanceStreamSwap(format, 0) == kSwap8In32);
    }
    // other formats keep the swap the per-vertex path gives them
    CHECK(!IsFloat32Format(0x00a)); // UNORM_8_8_8_8
    CHECK(InstanceStreamSwap(0x00a, 0) == 0);
    CHECK(InstanceStreamSwap(0x00a, 1) == 1);
    // loader 3's first two points (little-endian guest words): the swapped copy read 8IN32 is the
    // value the CPU path loads
    const u8 guest[8] = {0x80, 0x00, 0x80, 0x3e, 0xf4, 0x38, 0x74, 0x3e};
    u8 copy[8];
    std::memcpy(copy, guest, 8);
    SwapWords(copy, 8);
    const u32 expect[2] = {0x3e800080, 0x3e7438f4};
    for (u32 k = 0; k < 2; k++) {
        const u8* w = copy + 4 * k;
        CHECK((u32{w[0]} << 24 | u32{w[1]} << 16 | u32{w[2]} << 8 | u32{w[3]}) == expect[k]);
    }
    u8 tail[3] = {1, 2, 3}; // less than a word: left as it is
    SwapWords(tail, 3);
    CHECK((tail[0] == 1 && tail[1] == 2 && tail[2] == 3));
}

TEST_CASE("gsgpu uniforms: gs_pica_data packs the GS unit's uniforms as vs_pica_data", "[gx2][gsgpu]") {
    // the compiler reads block 2 at the vs_pica_data offsets: b at vec4 0, i at 1-4, f at 5-100
    static_assert(offsetof(VSPicaUniformData, b) == 0);
    static_assert(offsetof(VSPicaUniformData, i) == 16);
    static_assert(offsetof(VSPicaUniformData, f) == 80);
    auto vs = std::make_unique<Pica::ShaderSetup>();
    auto gs = std::make_unique<Pica::ShaderSetup>();
    for (u32 j = 0; j < 96; j++)
        for (u32 c = 0; c < 4; c++) {
            gs->uniforms.f[j][c] = Pica::f24::FromFloat32(static_cast<float>(j) + c * 0.25f);
            vs->uniforms.f[j][c] = Pica::f24::FromFloat32(-1.0f);
        }
    gs->uniforms.b.fill(false);
    gs->uniforms.b[0] = gs->uniforms.b[15] = true;
    vs->uniforms.b.fill(true);
    for (u32 j = 0; j < 4; j++)
        gs->uniforms.i[j] = Common::MakeVec<u8>(u8(j), u8(j + 10), u8(j + 20), u8(255 - j));
    VSPicaUniformData got{}, want{};
    GX2::GsGpu::PackUniforms(*gs, got);
    want.SetFromRegs(*gs);
    CHECK(std::memcmp(&got, &want, sizeof(got)) == 0);
    CHECK(got.b == 0x8001u);
    CHECK((got.i[2].x == 2 && got.i[2].y == 12 && got.i[2].z == 22 && got.i[2].w == 253));
    CHECK(got.f[90][0] == 90.0f);
    CHECK(got.f[90][3] == 90.75f);
    CHECK(got.f[0][1] == 0.25f);
}

TEST_CASE("gsgpu state: b15 after a GPU GS draw as after the CPU path's invocations", "[gx2][gsgpu]") {
    auto gs = std::make_unique<Pica::ShaderSetup>();
    gs->uniforms.b.fill(false);
    gs->uniforms.b[3] = true;
    for (u32 j = 0; j < 96; j++)
        gs->uniforms.f[j] = Common::MakeVec(Pica::f24::FromFloat32(1.0f * j), Pica::f24::FromFloat32(2.0f),
                                            Pica::f24::FromFloat32(3.0f), Pica::f24::FromFloat32(4.0f));
    Pica::Uniforms before;
    std::memcpy(&before, &gs->uniforms, sizeof(before));
    GX2::GsGpu::AfterDraw(*gs, 0); // no invocation: nothing changes
    CHECK(std::memcmp(&before, &gs->uniforms, sizeof(before)) == 0);
    GX2::GsGpu::AfterDraw(*gs, 5);
    CHECK(gs->uniforms.b[15]);
    before.b[15] = true; // and only b15
    CHECK(std::memcmp(&before, &gs->uniforms, sizeof(before)) == 0);
    GX2::GsGpu::AfterDraw(*gs, 1);
    CHECK(gs->uniforms.b[15]);
}
