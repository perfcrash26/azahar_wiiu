// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// gsgpu: the pure parts of geometry-shader draws on the GPU (see gs_route.h)

#include <algorithm>
#include <bit>
#include <cstring>
#include <fmt/format.h>
#include "common/hash.h"
#include "video_core/pica/regs_internal.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/renderer_gx2/vertex/gx2_direct/gs_route.h"
#include "video_core/shader/generator/shader_uniforms.h"

namespace GX2::GsGpu {

using Pica::PipelineRegs;

#ifndef CITRA_WIIU_RELEASE // log lines only (compiled out of the Exp release build)
const char* Name(Reason why) {
    static constexpr const char* names[] = {
        "gpu",        "off",      "not point mode", "topology",   "vs outputs",
        "gs inputs",  "assembler", "not covered",   "path",       "lighting",
        "shadow",     "vs on cpu", "pending",       "no data"};
    static_assert(std::size(names) == static_cast<std::size_t>(Reason::Count));
    const auto i = static_cast<std::size_t>(why);
    return i < std::size(names) ? names[i] : "?";
}

std::string CpuReasons(const u64* counts, u64& total) {
    std::string why;
    total = 0;
    for (u32 k = 0; k < static_cast<u32>(Reason::Count); k++) {
        if (counts[k])
            why += fmt::format(", {} {}", Name(static_cast<Reason>(k)), counts[k]);
        total += counts[k];
    }
    return why;
}
#endif

Reason Route(const Pica::RegsInternal& regs, bool on, bool assembler_empty) {
    if (!on)
        return Reason::Off;
    const auto& p = regs.pipeline;
    if (p.gs_config.mode != PipelineRegs::GSMode::Point || p.variable_primitive != 0 ||
        regs.gs.input_to_uniform != 0)
        return Reason::NotPoint;
    if (p.triangle_topology != PipelineRegs::TriangleTopology::Shader)
        return Reason::Topology;
    const u32 vs_outputs = p.vs_outmap_total_minus_1_a + 1;
    if (p.vs_outmap_total_minus_1_a != p.vs_outmap_total_minus_1_b ||
        vs_outputs != static_cast<u32>(std::popcount(regs.vs.output_mask.Value())))
        return Reason::VsOutputs;
    if (regs.gs.max_input_attribute_index + 1 != vs_outputs)
        return Reason::GsInputs;
    if (!assembler_empty)
        return Reason::Assembler;
    return Reason::Gpu;
}

namespace {

// The VS as VsDirect compiles it, outputs in output-mask order (ShaderUnit::WriteOutput)
void FillVsInput(const Pica::RegsInternal& regs, const Pica::ShaderSetup& vs, const u8 load_flags[16],
                 bool sanitize_mul, i9::VsInput& vin) {
    vin = i9::VsInput{};
    vin.code = vs.GetProgramCode().data();
    vin.codeWords = static_cast<u32>(vs.GetProgramCode().size());
    vin.swizzle = vs.GetSwizzleData().data();
    vin.swizzleWords = static_cast<u32>(vs.GetSwizzleData().size());
    vin.mainOffset = regs.vs.main_offset;
    vin.numOutputs = 0;
    const u32 vs_mask = regs.vs.output_mask;
    for (u32 r = 0; r < 16; r++) {
        vin.outputMap[r] = (vs_mask >> r & 1) ? vin.numOutputs++ : 16;
        vin.loadFlags[r] = load_flags[r];
    }
    std::memset(vin.semAttr, 255, sizeof(vin.semAttr)); // the GS's are used
    std::memset(vin.semComp, 0, sizeof(vin.semComp));
    vin.sanitizeMul = sanitize_mul;
}

// The rasterizer's attribute semantics (vs_output_attributes: 4 per output, up to 7 outputs)
void FillGsSemantics(const Pica::RegsInternal& regs, i9::GsInput& gin) {
    std::memset(gin.semAttr, 255, sizeof(gin.semAttr));
    std::memset(gin.semComp, 0, sizeof(gin.semComp));
    const u32 total = std::min<u32>(regs.rasterizer.vs_output_total, 7);
    for (u32 a = 0; a < total; a++) {
        const u32 raw = regs.rasterizer.vs_output_attributes[a].raw;
        for (u32 c = 0; c < 4; c++) {
            const u32 semantic = raw >> (8 * c) & 0x1F;
            if (semantic < 24) {
                gin.semAttr[semantic] = static_cast<u8>(a);
                gin.semComp[semantic] = static_cast<u8>(c);
            }
        }
    }
}

// The GS: inputs by the GS unit's attribute map (GeometryPipeline_Point -> ShaderUnit::LoadInput),
// outputs by its output mask (GeometryEmitter::Emit), semantics of the rasterizer's attributes
void FillGsInput(const Pica::RegsInternal& regs, const Pica::ShaderSetup& gs, i9::GsInput& gin) {
    gin = i9::GsInput{};
    gin.code = gs.GetProgramCode().data();
    gin.codeWords = static_cast<u32>(gs.GetProgramCode().size());
    gin.swizzle = gs.GetSwizzleData().data();
    gin.swizzleWords = static_cast<u32>(gs.GetSwizzleData().size());
    gin.mainOffset = regs.gs.main_offset;
    gin.numInputs = static_cast<u8>(regs.gs.max_input_attribute_index + 1);
    for (u32 a = 0; a < 16; a++)
        gin.inputMap[a] = static_cast<u8>(regs.gs.GetRegisterForAttribute(a));
    gin.outputMask = static_cast<u16>(regs.gs.output_mask);
    FillGsSemantics(regs, gin);
    gin.pointMode = regs.pipeline.gs_config.mode == PipelineRegs::GSMode::Point;
}

} // namespace

void FillInputs(const Pica::RegsInternal& regs, const Pica::ShaderSetup& vs,
                const Pica::ShaderSetup& gs, const u8 load_flags[16], bool sanitize_mul,
                i9::VsInput& vin, i9::GsInput& gin) {
    FillVsInput(regs, vs, load_flags, sanitize_mul, vin);
    FillGsInput(regs, gs, gin);
}

u64 Key(const Pica::RegsInternal& regs, u64 vs_code, u64 vs_swizzle, u64 gs_code, u64 gs_swizzle,
        const u8 load_flags[16], bool sanitize_mul) {
    struct Bytes {
        u64 hashes[4];
        u32 vs_main, vs_mask, gs_main, gs_mask, gs_input, gs_map_lo, gs_map_hi, gs_config;
        u32 outmap, total;
        u32 semantics[7];
        u8 flags[16];
        u32 sanitize;
    } b;
    std::memset(&b, 0, sizeof(b));
    b.hashes[0] = vs_code;
    b.hashes[1] = vs_swizzle;
    b.hashes[2] = gs_code;
    b.hashes[3] = gs_swizzle;
    b.vs_main = regs.vs.main_offset;
    b.vs_mask = regs.vs.output_mask;
    b.gs_main = regs.gs.main_offset;
    b.gs_mask = regs.gs.output_mask;
    b.gs_input = regs.gs.input_buffer_config;
    b.gs_map_lo = regs.gs.input_attribute_to_register_map_low;
    b.gs_map_hi = regs.gs.input_attribute_to_register_map_high;
    b.gs_config = regs.pipeline.gs_config.mode == PipelineRegs::GSMode::Point ? 0 : 1;
    b.outmap = regs.pipeline.vs_outmap_total_minus_1_a;
    b.total = std::min<u32>(regs.rasterizer.vs_output_total, 7);
    for (u32 a = 0; a < b.total; a++)
        b.semantics[a] = regs.rasterizer.vs_output_attributes[a].raw;
    std::memcpy(b.flags, load_flags, sizeof(b.flags));
    b.sanitize = sanitize_mul ? 1 : 0;
    // salt: never equal to a vertex-shader configuration hash by construction of the inputs
    return Common::HashCombine(0x67737270756b6579ULL, Common::ComputeHash64(&b, sizeof(b)));
}

u32 InstanceSources(bool indexed, u32 count, u32 vertex_offset, const u8* indices, bool index_u16,
                    std::vector<u32>& out) {
    out.resize(count);
    for (u32 n = 0; n < count; n++) {
        if (!indexed)
            out[n] = vertex_offset + n;
        else if (index_u16)
            out[n] = static_cast<u32>(indices[2 * n] | (indices[2 * n + 1] << 8));
        else
            out[n] = indices[n];
    }
    return count;
}

void PackUniforms(const Pica::ShaderSetup& gs, Pica::Shader::Generator::VSPicaUniformData& out) {
    out.SetFromRegs(gs);
}

void AfterDraw(Pica::ShaderSetup& gs, u32 invocations) {
    // GeometryPipeline::SubmitVertex: "The uniform b15 is set to true after every geometry shader
    // invocation"
    if (invocations)
        gs.uniforms.b[15] = true;
}

} // namespace GX2::GsGpu
