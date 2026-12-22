// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// gsgpu (B3): geometry-shader draws on the GPU, the pure parts (renderer_gx2/vertex/gx2_direct/gs_route.h).
// Route rule on the registers, the compiler's inputs from them (the MHST pair compiles, the compiler's
// refusals pass through), the program key, the per-instance vertex list, the gs_pica_data block and
// the GS state left as the CPU path leaves it. The compiler's GS execution tests are in gxlab
// (i9test G1-G5, branch citra-b2gs).
#include <array>
#include <bit>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "video_core/pica/regs_internal.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/pica_types.h"
#include "video_core/renderer_gx2/vertex/gx2_direct/gs_route.h"
#include "video_core/shader/generator/shader_uniforms.h"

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

std::unique_ptr<Pair> LoadMhst() {
    auto p = std::make_unique<Pair>();
    std::memset(static_cast<void*>(p->regs.get()), 0, sizeof(Regs));
    std::ifstream f(std::string(AZAHAR_HOST_TEST_DATA_VSDIRECT "/") + "mhst-gs.txt");
    if (!f)
        return p;
    Regs& r = *p->regs;
    u32 vs_map = 0;
    u32 fmt[16] = {}, cnt[16] = {}, nattr = 0;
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
                vs_map = lo;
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
                    fmt[i] = fm, cnt[i] = c;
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
    // fewer than 4 elements: w = 1 (MHST: attributes 0-7 load registers 0-7)
    for (u32 a = 0; a < nattr && a < 8; a++) {
        const u32 reg = vs_map >> (4 * a) & 15;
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
