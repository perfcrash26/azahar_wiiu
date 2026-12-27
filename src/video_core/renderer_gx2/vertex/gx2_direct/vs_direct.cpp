// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <coreinit/time.h>
#include <gx2/mem.h>
#include "common/hash.h"
#include "common/logging/log.h"
#include "common/wiiu_perf.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/renderer_gx2/pixel/shared_shaders.h"
#include "video_core/renderer_gx2/core/util.h"
#include "video_core/renderer_gx2/vertex/gx2_direct/vs_direct.h"
#include "video_core/renderer_gx2/vertex/vertex_path.h"
#include "video_core/renderer_gx2/vertex/gx2_direct/r700/picavs.h"
#include "video_core/shader/generator/shader_gen.h"
#include "video_core/shader/generator/shader_uniforms.h"

namespace GX2::VsDirect {

bool g_on = false;
u32 g_cap = 0;
u32 g_dump = 0;
bool g_loops = false;

namespace {

using Pica::Shader::Generator::AttribLoadFlags;
static_assert(sizeof(i9::VsRegs) == sizeof(GX2VertexShader::regs));
static_assert(static_cast<u32>(AttribLoadFlags::Float) == i9::LF_FLOAT &&
              static_cast<u32>(AttribLoadFlags::Sint) == i9::LF_SINT &&
              static_cast<u32>(AttribLoadFlags::Uint) == i9::LF_UINT &&
              static_cast<u32>(AttribLoadFlags::ZeroW) == i9::LF_ZEROW &&
              static_cast<u32>(AttribLoadFlags::OneW) == i9::LF_ONEW);

// Emulation thread only
std::unordered_map<u64, GX2VertexShader*> shaders; // by configuration; nullptr: not covered
std::unordered_map<u64, GX2VertexShader*> by_code; // configurations often give the same program
std::unordered_set<u32> sizes;
std::map<std::string, u32> fallbacks; // by reason
u32 compiles = 0;
u64 compile_us = 0, compile_max_us = 0;
// gsgpu: VS + GS pairs by key (nullptr: not covered), the not-covered reasons
std::unordered_map<u64, GsShader*> gs_pairs;
std::map<std::string, u32> gs_fallbacks;
u32 gs_compiles = 0;

i9::Compiler& SharedCompiler() {
    static const auto compiler = std::make_unique<i9::Compiler>(); // 1.5 MB
    return *compiler;
}

// vsdump (diag): the compiler's input of a configuration as VSDUMP lines (wiiu/tests/host/vsdirect
// reads them as test programs): what it does not cover (vsdump=1) or every one (vsdump=2)
[[maybe_unused]] void Dump(u64 hash, u64 program, const i9::VsInput& in, const char* reason) {
    const auto last = [](const u32* w, u32 n) {
        while (n && !w[n - 1])
            n--;
        return n;
    };
    const auto list = [](const u8* v, u32 n) {
        std::string s;
        for (u32 i = 0; i < n; i++)
            s += fmt::format(" {}", v[i]);
        return s;
    };
    const auto words = [&](const char* tag, const u32* w, u32 n) {
        LOG_INFO(Render, "VSDUMP {:016x} {} {}", hash, tag, n);
        for (u32 at = 0; at < n; at += 8) { // (the log cuts lines near 256 characters)
            std::string s;
            for (u32 i = at; i < std::min(n, at + 8); i++)
                s += fmt::format(" {:x}", w[i]);
            LOG_INFO(Render, "VSDUMP {:016x} {}at {}{}", hash, tag, at, s);
        }
    };
    LOG_INFO(Render, "VSDUMP {:016x} program {:016x} {}", hash, program, reason ? reason : "covered");
    LOG_INFO(Render, "VSDUMP {:016x} main {} outputs {} sanitize {} gs {} clip {}", hash,
             in.mainOffset, in.numOutputs, int{in.sanitizeMul}, int{in.geometryShader}, int{in.clipPlanes});
    LOG_INFO(Render, "VSDUMP {:016x} outmap{}", hash, list(in.outputMap, 16));
    LOG_INFO(Render, "VSDUMP {:016x} semattr{}", hash, list(in.semAttr, 24));
    LOG_INFO(Render, "VSDUMP {:016x} semcomp{}", hash, list(in.semComp, 24));
    LOG_INFO(Render, "VSDUMP {:016x} load{}", hash, list(in.loadFlags, 16));
    words("code", in.code, last(in.code, in.codeWords));
    words("swizzle", in.swizzle, last(in.swizzle, in.swizzleWords));
    LOG_INFO(Render, "VSDUMP {:016x} end", hash);
}

const char* Compile(const Pica::Shader::Generator::PicaVSConfigState& state,
                    const Pica::Shader::Generator::ExtraVSConfig& extra,
                    const Pica::ShaderSetup& setup, std::vector<u8>& code, i9::VsOutput& out,
                    i9::VsInput& in) {
    const auto& program = setup.GetProgramCode();
    const auto& swizzles = setup.GetSwizzleData();
    in.code = program.data();
    in.codeWords = static_cast<u32>(program.size());
    in.swizzle = swizzles.data();
    in.swizzleWords = static_cast<u32>(swizzles.size());
    in.mainOffset = state.main_offset;
    in.numOutputs = static_cast<u8>(state.num_outputs);
    for (u32 i = 0; i < 16; i++) {
        in.outputMap[i] = static_cast<u8>(std::min<u32>(state.output_map[i], 16));
        in.loadFlags[i] = static_cast<u8>(extra.load_flags[i]);
    }
    const auto semantics = state.gs_state.GetSemanticMaps();
    for (u32 i = 0; i < 24; i++) {
        const bool used =
            semantics[i].attribute_index < state.gs_state.gs_output_attributes_count;
        in.semAttr[i] = used ? static_cast<u8>(semantics[i].attribute_index) : 255;
        in.semComp[i] = static_cast<u8>(semantics[i].component_index);
    }
    in.sanitizeMul = extra.sanitize_mul != 0;
    in.geometryShader = extra.use_geometry_shader != 0;
    in.clipPlanes = extra.use_clip_planes != 0;

    out.prog.code = code.data();
    out.prog.cap = static_cast<u32>(code.size());
    SharedCompiler().loops = g_loops;
    return SharedCompiler().Compile(in, out);
}

// gs: the VS + GS program of gsgpu (a third uniform block, gs_pica_data)
GX2VertexShader* Create(const std::vector<u8>& code, const i9::VsOutput& out, bool gs = false) {
    u64 key = Common::HashCombine(Common::ComputeHash64(code.data(), out.prog.size),
                                  Common::ComputeHash64(&out.regs, sizeof(out.regs)),
                                  u64{out.inputs});
    if (gs)
        key = Common::HashCombine(key, u64{GsPicaBlock});
    if (const auto it = by_code.find(key); it != by_code.end())
        return it->second;

    // Cemu takes two programs of one size that differ in a single bit for the same one, and keeps
    // the old program when another of its size comes to its address (gxlab kit i9). So: every
    // program has its own size (zeros after its end) and is never freed
    u32 size = out.prog.size;
    while (!sizes.insert(size).second)
        size += 64;
    auto* const shader = new GX2VertexShader{};
    std::memcpy(&shader->regs, &out.regs, sizeof(shader->regs));
    shader->size = size;
    shader->program = AllocGPU(size, GX2_SHADER_PROGRAM_ALIGNMENT);
    std::memset(shader->program, 0, size);
    std::memcpy(shader->program, code.data(), out.prog.size);
    shader->mode = GX2_SHADER_MODE_UNIFORM_BLOCK;
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, shader->program, size);

    // What the renderer looks up by name in a CafeGLSL shader
    static constexpr const char* names[16] = {
        "vs_in_typed_reg0",  "vs_in_typed_reg1",  "vs_in_typed_reg2",  "vs_in_typed_reg3",
        "vs_in_typed_reg4",  "vs_in_typed_reg5",  "vs_in_typed_reg6",  "vs_in_typed_reg7",
        "vs_in_typed_reg8",  "vs_in_typed_reg9",  "vs_in_typed_reg10", "vs_in_typed_reg11",
        "vs_in_typed_reg12", "vs_in_typed_reg13", "vs_in_typed_reg14", "vs_in_typed_reg15"};
    shader->attribVars = new GX2AttribVar[16]{};
    for (u32 reg = 0; reg < 16; reg++) {
        if (out.inputs >> reg & 1)
            shader->attribVars[shader->attribVarCount++] = {names[reg], GX2_SHADER_VAR_TYPE_FLOAT4,
                                                            0, reg};
    }
    static GX2UniformBlock blocks[3] = {
        {"vs_pica_data", 0, sizeof(Pica::Shader::Generator::VSPicaUniformData)},
        {"vs_data", 1, sizeof(Pica::Shader::Generator::VSUniformData)},
        {"gs_pica_data", GsPicaBlock, sizeof(Pica::Shader::Generator::VSPicaUniformData)}};
    shader->uniformBlocks = blocks;
    shader->uniformBlockCount = gs ? 3 : 2;
    // What LOOP_START_DX10 counts with (CafeGLSL sets the same on every shader): without it the
    // console skips the loops, Cemu runs them
    static GX2LoopVar loop{0, 0x1000FFF};
    shader->loopVars = &loop;
    shader->loopVarCount = 1;
    SharedShaders::CountLoops(shader->program, shader->size, shader->loopVarCount);
    by_code.emplace(key, shader);
    return shader;
}

} // namespace

GX2VertexShader* Get(u64 hash, const Pica::Shader::Generator::PicaVSConfigState& state,
                     const Pica::Shader::Generator::ExtraVSConfig& extra,
                     const Pica::ShaderSetup& setup) {
    if (const auto it = shaders.find(hash); it != shaders.end())
        return it->second;
    // vsloop: dispatch-loop programs reach ~67 KB (Luigi's Mansion DM); 64 KB as before without it
    static std::vector<u8> code((g_loops ? 128 : 64) * 1024);
    if (g_cap)
        code.resize(g_cap);
    const u64 start = WiiUPerf::Now();
    i9::VsOutput out;
    i9::VsInput in;
    const char* const reason = Compile(state, extra, setup, code, out, in);
    if constexpr (Vertex::kLogCounts)
        if (g_dump > (reason ? 0u : 1u))
            Dump(hash, state.program_hash, in, reason);
    GX2VertexShader* const shader = reason ? nullptr : Create(code, out);
    shaders.emplace(hash, shader);
    const u64 now = WiiUPerf::Now(); // (Cemu: the time base sometimes steps back a few ticks)
    const u64 us = now > start ? OSTicksToMicroseconds(now - start) : 0;
    if (!shader) {
        fallbacks[reason]++;
        LOG_INFO(Render, "VSDIRECT vs {:016x} program {:016x} not covered: {} ({:.1f} ms)", hash,
                 state.program_hash, reason, us / 1000.0);
        return nullptr;
    }
    compiles++;
    compile_us += us;
    compile_max_us = std::max(compile_max_us, us);
    Vertex::g_stats.last_vs_ms = OSTicksToMilliseconds(OSGetSystemTime());
    LOG_INFO(Render, "VSDIRECT vs {:016x} program {:016x} in {:.1f} ms: {} bytes, {} gprs, stack {}",
             hash, state.program_hash, us / 1000.0, out.prog.size, out.prog.gprs, out.prog.stack);
    return shader;
}

const GsShader* FindGs(u64 key, bool& known) {
    const auto it = gs_pairs.find(key);
    known = it != gs_pairs.end();
    return known ? it->second : nullptr;
}

namespace {

// The pair's per-instance index list, once, in GPU memory (GX2_INDEX_TYPE_U16: host order)
u16* UploadGsIndices(const i9::GsTopology& topo) {
    auto* const indices =
        static_cast<u16*>(AllocGPU(GX2_VERTEX_BUFFER_ALIGNMENT, GX2_VERTEX_BUFFER_ALIGNMENT));
    std::memset(indices, 0, GX2_VERTEX_BUFFER_ALIGNMENT);
    for (u32 k = 0; k < topo.numIndices; k++)
        indices[k] = topo.index[k];
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, indices, GX2_VERTEX_BUFFER_ALIGNMENT);
    return indices;
}

// VSDIRECT gs lines and the VSPATH line's gs counts (diag builds only: kLogCounts)
[[maybe_unused]] void CountGsCompile(u64 key, u64 vs_program, u64 gs_program, u64 start, const char* reason,
                    const i9::VsOutput& out, const i9::GsTopology& topo) {
    const u64 now = WiiUPerf::Now(); // (Cemu: the time base sometimes steps back a few ticks)
    [[maybe_unused]] const u64 us = now > start ? OSTicksToMicroseconds(now - start) : 0;
    if (reason) {
        gs_fallbacks[reason]++;
        LOG_INFO(Render, "VSDIRECT gs {:016x} vs program {:016x} gs program {:016x} not covered: {} ({:.1f} ms)",
                 key, vs_program, gs_program, reason, us / 1000.0);
        return;
    }
    gs_compiles++;
    LOG_INFO(Render,
             "VSDIRECT gs {:016x} vs program {:016x} gs program {:016x} in {:.1f} ms: {} bytes, {} gprs, "
             "{} corners, {} indices",
             key, vs_program, gs_program, us / 1000.0, out.prog.size, out.prog.gprs, topo.corners,
             topo.numIndices);
}

} // namespace

const GsShader* AddGs(u64 key, const i9::VsInput& vs, const i9::GsInput& gs,
                      [[maybe_unused]] u64 vs_program, [[maybe_unused]] u64 gs_program) {
    static std::vector<u8> code(64 * 1024);
    const u64 start = Vertex::kLogCounts ? WiiUPerf::Now() : 0;
    i9::VsOutput out;
    out.prog.code = code.data();
    out.prog.cap = static_cast<u32>(code.size());
    i9::GsTopology topo;
    SharedCompiler().loops = g_loops;
    const char* const reason = SharedCompiler().CompileGs(vs, gs, out, topo);
    if constexpr (Vertex::kLogCounts)
        CountGsCompile(key, vs_program, gs_program, start, reason, out, topo);
    if (reason) {
        gs_pairs.emplace(key, nullptr);
        return nullptr;
    }
    auto* const pair = new GsShader{Create(code, out, true), nullptr, topo.numIndices, topo.corners};
    pair->indices = UploadGsIndices(topo);
    gs_pairs.emplace(key, pair);
    shaders.emplace(key, pair->shader); // the vertex stage of this key's pipelines (Get)
    return pair;
}

CompileStats GetCompileStats() {
    CompileStats stats{compiles, static_cast<u32>(by_code.size()), compile_us, compile_max_us, 0, {},
                       gs_compiles, 0, {}};
    for (const auto& [reason, n] : fallbacks) {
        stats.reasons += fmt::format("{}{} {}", stats.reasons.empty() ? ": " : ", ", reason, n);
        stats.fallbacks += n;
    }
    if constexpr (Vertex::kLogCounts) {
        for (const auto& [reason, n] : gs_fallbacks) {
            stats.gs_reasons += fmt::format("{}{} {}", stats.gs_reasons.empty() ? ": " : ", ", reason, n);
            stats.gs_fallbacks += n;
        }
    }
    return stats;
}

} // namespace GX2::VsDirect
