// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <bit>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "common/wiiu_home.h"
#include "video_core/pica/regs_internal.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/renderer_gx2/diag/vertex_debug.h"
#include "video_core/renderer_gx2/vertex/hw_draw.h"
#include "video_core/renderer_gx2/vertex/program_scan.h"

namespace GX2::VertexDebug {

std::string GlslOverride(std::string source, Pica::ShaderSetup& setup, u64 vs_hash, bool lit) {
    const auto& opt = Vertex::g_opt;
    // Debug: a hand-edited replacement for this program, if there is one
    // (glslvar=<name>: from glsl/<name>/ instead, one variant per battery run)
    const std::string over = fmt::format(
        "{}glsl/{}override-{:016x}-{:016x}.vert", WiiUHomeDir(),
        opt.glsl_variant.empty() ? std::string{} : opt.glsl_variant + "/",
        setup.GetProgramCodeHash(), vs_hash);
    if (std::FILE* f = std::fopen(over.c_str(), "rb")) {
        std::string text;
        char buf[4096];
        for (size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;)
            text.append(buf, n);
        std::fclose(f);
        LOG_INFO(Render, "GLSL override for {:016x} ({} bytes)", setup.GetProgramCodeHash(),
                 text.size());
        source = std::move(text);
    }
    // Debug (glsldump=1): the GLSL of each hardware vertex shader, named by program
    // ("lit-": drawn with PICA lighting on)
    const std::string name = fmt::format("{}glsl/{}{:016x}-{:016x}.vert", WiiUHomeDir(),
                                         lit ? "lit-" : "", setup.GetProgramCodeHash(), vs_hash);
    if (!opt.dump_vertex_glsl) {
    } else if (std::FILE* f = std::fopen(name.c_str(), "wb")) {
        std::fwrite(source.data(), 1, source.size(), f);
        std::fclose(f);
    }
    return source;
}

void LogShaderResources(const GX2VertexShader* vs, Pica::ShaderSetup& setup) {
    static std::unordered_map<const void*, bool> seen;
    // try_emplace: emplace built (and freed) a node on every draw, D0c
    if (vs && seen.size() < 200 && seen.try_emplace(vs, true).second) {
        const u32 res = vs->regs.sq_pgm_resources_vs;
        LOG_INFO(Render, "HWVSRES prog={:016x} addr={} gprs={} stack={} size={}",
                 setup.GetProgramCodeHash(), Vertex::UsesAddressRegisters(setup), res & 0xFF, (res >> 8) & 0xFF, vs->size);
    }
}

void LogInputs(const Pica::RegsInternal& regs, Pica::ShaderSetup& setup,
               const std::array<s32, 16>& source_attr) {
    const auto& attributes = regs.pipeline.vertex_attributes;
    static std::unordered_map<u64, u32> logged;
    if (logged[setup.GetProgramCodeHash()]++ >= 6)
        return;
    std::string text;
    for (u32 reg = 0; reg < 16; ++reg) {
        const s32 a = source_attr[reg];
        if (a < 0)
            continue;
        text += fmt::format(" r{}=a{}:{}{}x{}", reg, a, attributes.IsDefaultAttribute(a) ? "def" : "",
                            static_cast<u32>(attributes.GetFormat(a)), attributes.GetNumElements(a));
    }
    const auto& f7 = setup.uniforms.f[7];
    LOG_INFO(Render, "HWVSIN prog={:016x} total={} maxin={}{} f7=({},{},{},{})",
             setup.GetProgramCodeHash(), attributes.GetNumTotalAttributes(),
             regs.vs.max_input_attribute_index.Value(), text, f7.x.ToFloat32(), f7.y.ToFloat32(),
             f7.z.ToFloat32(), f7.w.ToFloat32());
}

void LogRepack(u32 byte_count, u32 stride, bool gather, const GX2AttribStream* streams,
               const u32* source_offset, const u32* stream_bytes, u32 n) {
    static std::unordered_set<std::string> seen;
    std::string text = fmt::format("stride {}->{} g{}", byte_count, stride, gather);
    for (u32 i = 0; i < n; i++)
        if (source_offset[i] != streams[i].offset || (source_offset[i] & 3))
            text += fmt::format(" L{}:{}>{}:{}:{:x}", streams[i].location, source_offset[i],
                                streams[i].offset, stream_bytes[i], static_cast<u32>(streams[i].format));
        else
            text += fmt::format(" L{}:{}", streams[i].location, stream_bytes[i]);
    if (seen.insert(text).second)
        LOG_INFO(Render, "REPACK {}", text);
}

void LogProgramDraw(Pica::ShaderSetup& setup, u64 program, bool b0_only, const DrawInfo& draw) {
    static int left = 24;
    if (program != setup.GetProgramCodeHash() || left <= 0 || (b0_only && !setup.uniforms.b[0]))
        return;
    left--;
    u32 b = 0;
    for (u32 j = 0; j < setup.uniforms.b.size(); j++)
        b |= setup.uniforms.b[j] << j;
    LOG_INFO(Render, "VSDBG draw {} vertices {} indexed {} min {} max {} gather {} b {:04x}", 24 - left,
             draw.count, draw.is_indexed, draw.index_min, draw.index_max, draw.gather, b);
    for (u32 j = 0; j < 96; j += 4) {
        std::string text;
        for (u32 k = j; k < j + 4; k++) {
            const auto& f = setup.uniforms.f[k];
            text += fmt::format(" ({:g},{:g},{:g},{:g})", f.x.ToFloat32(), f.y.ToFloat32(),
                                f.z.ToFloat32(), f.w.ToFloat32());
        }
        LOG_INFO(Render, "VSDBG f{}{}", j, text);
    }
    const u8* const idx = draw.index_source;
    std::string text;
    for (u32 k = 0; k < std::min(draw.count, 130u); k++) {
        const u32 index = !draw.is_indexed ? draw.index_min + k
                          : draw.index_u16 ? static_cast<u32>(idx[2 * k] | (idx[2 * k + 1] << 8))
                                           : idx[k];
        const u8* v = draw.vertex(draw.ctx, index);
        text += fmt::format(" {}:", index);
        for (u32 c = 0; c < std::min<u32>(draw.byte_count / 4, 4); c++) {
            const u32 raw = v[4 * c] | (v[4 * c + 1] << 8) | (v[4 * c + 2] << 16) | (u32{v[4 * c + 3]} << 24);
            text += fmt::format("{}{:g}", c ? "," : "", std::bit_cast<float>(raw));
        }
    }
    LOG_INFO(Render, "VSDBG in{}", text);
}

} // namespace GX2::VertexDebug
