// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// PICA vertex shaders on the Wii U GPU. Instead of PicaCore
// loading every vertex and running the PICA shader interpreter on the CPU (13-53% of a game's
// time on the console), the draw's vertex arrays go to GX2 as they are and Citra's GLSL
// translation of the PICA shader runs there (CafeGLSL compiles it with the fragment shader).
// Like the OpenGL backend without its geometry shader, so lit draws (whose quaternions the GS
// fixes up) stay on the CPU path unless gx2dbg 0x80000 forces them.

#include <cstring>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <coreinit/time.h>
#include <nihstro/shader_bytecode.h>
#include <gx2/draw.h>
#include <gx2/mem.h>
#include <gx2/shaders.h>
#include <fmt/format.h>
#include "common/alignment.h"
#include "common/hash.h"
#include "common/logging/log.h"
#include "common/wiiu_perf.h"
#include "common/wiiu_home.h"
#include <sys/stat.h>
#include "core/memory.h"
#include "video_core/gpu_thread.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_gx2/gx2_rasterizer.h"
#include "video_core/wiiu_meas.h"
#include "video_core/shader/generator/glsl_shader_gen.h"
#include "video_core/shader/generator/shader_gen.h"
#include "video_core/shader/generator/shader_uniforms.h"

namespace Pica {
extern bool g_d0;
}

namespace GX2 {

// D0e (d0=1, 2026-11-28): hardware draws whose PICA register groups / VS uniforms equal the
// previous draw's (how often a repeat-draw shortcut could skip the per-draw lookups). Groups:
// rasterizer, texture units, combiners, framebuffer + output merger, lighting, vertex attributes,
// shader setup, VS float uniforms; then all 7 register groups, and those + uniforms
u32 d0_rep_draws = 0;
u32 d0_rep_same[10] = {};
// D0g (d0=1, week checklist C2): hardware-draw vertex arrays by how they reach GX2: in place,
// copied because the draw gathers, because the CPU wrote / overlaid the range (vtxguard), or
// because in-place arrays are off
u32 d0_arrays[4] = {};
u64 d0_array_bytes[4] = {};

namespace {

bool hardware_shaders = false;
u64 hw_draws = 0, hw_vertices = 0, hw_fallbacks = 0, hw_too_large = 0, hw_gathered = 0;
// Why draws stay on the CPU (HWVS line)
u64 cpu_gs = 0, cpu_lighting = 0, cpu_shadow = 0;
// Vertex shaders CafeGLSL compiles with a control-flow stack of DeepStack or more (MK7's and
// NSMB2's skinned models: 6) once came out garbled on GX2; since p108 they render right on the
// console and in Cemu, so they run on GX2 by default (hwaddr=0 keeps them on the CPU, A/B)
bool address_programs_on_gpu = true;
bool address_programs_cpu = false; // addrcpu=1
std::vector<u64> cpu_vs_hashes;    // cpuvs=
std::vector<u64> cpu_programs;     // cpuprog= (PICA program hashes, as in HWVSRES/HWNEST lines)
bool dump_vertex_glsl = false;
bool int_attributes = false;
bool hw_accurate_mul = true;
bool uniform_reuse = true;
bool uniform_delta = true; // unidelta=0: convert all 96 float uniforms per block (A/B)
bool hardware_lit = true; // lit draws on GX2 too (hwlit=0: on the CPU, as before p17b)
bool vertices_in_place = false; // vtxinplace=1
// vtxalign (default 1): Latte (R7xx) fetches vertex data only at 4-byte aligned offsets and
// strides (Mesa's r600 repacks for the same reason; Cemu has no such limit). 3DS layouts pack
// bytes and shorts tightly (NSMB2's bone indices and weights: the intro's Koopalings fell apart
// on the console), so such loaders get a repacked copy with every attribute 4-byte aligned
bool vertex_align = true;
u64 hw_repacked_arrays = 0, hw_repacked_bytes = 0;
u64 hw_inplace_arrays = 0;
constexpr u32 DeepStack = 5;
u64 hw_addr_cpu = 0;
// depthpair (pokegfx): geometry (vertex base, index offset, count, first vertex) drawn on the CPU path
// with depth writes keeps later draws of the same geometry on the CPU path too. Pokemon OR draws
// its models twice (a black pass with a nested-index program, CPU under hwnest, then the
// textured pass, LEQUAL): CPU and GPU positions differ by an ulp, so the textured pass lost the
// depth test in blocks (black patches on near leaves, black birds). Same path = same depth.
bool depth_pair = true;
std::array<u64, 128> cpu_geometry{};
u32 cpu_geometry_next = 0;
u64 hw_pair_cpu = 0;

bool UsesAddressRegisters(Pica::ShaderSetup& setup) {
    static std::unordered_map<u64, bool> cache;
    const u64 hash = setup.GetProgramCodeHash();
    if (const auto it = cache.find(hash); it != cache.end())
        return it->second;
    bool uses = false;
    for (const u32 word : setup.GetProgramCode()) {
        const nihstro::Instruction instr{word};
        const auto op = instr.opcode.Value().EffectiveOpCode();
        if (op == nihstro::OpCode::Id::MOVA || op == nihstro::OpCode::Id::LOOP) {
            uses = true;
            break;
        }
    }
    cache.emplace(hash, uses);
    return uses;
}

// Nested indexed uniform reads: a MOVA whose value came (through temporaries) from a uniform read
// with an address register, so one indexed read picks the index of the next. SM3DL's and NSMB2's
// text shaders pick each glyph's uniforms this way; on the console GX2 (CafeGLSL / R700) draws
// some glyphs wrong or not at all, while the CPU path and Cemu are right. In program order (two
// passes for loops): a temporary is marked when written from such a read or a marked temporary,
// and cleared when written from anything else.
bool nested_index_cpu = false; // hwnest (default 1 in main.cpp): these programs draw on the CPU
u64 hw_nest_cpu = 0;
bool UsesNestedIndexing(Pica::ShaderSetup& setup) {
    static std::unordered_map<u64, bool> cache;
    const u64 hash = setup.GetProgramCodeHash();
    if (const auto it = cache.find(hash); it != cache.end())
        return it->second;
    using nihstro::Instruction;
    using nihstro::OpCode;
    using nihstro::RegisterType;
    const auto& code = setup.GetProgramCode();
    const u32 size = std::min<u32>(setup.GetBiggestProgramSize(), static_cast<u32>(code.size()));
    u32 tainted = 0; // temporaries 0-15
    const auto src_tainted = [&](nihstro::SourceRegister src, u32 address_index) {
        if (src.GetRegisterType() == RegisterType::FloatUniform)
            return address_index != 0;
        return src.GetRegisterType() == RegisterType::Temporary &&
               (tainted >> (src.GetIndex() & 15)) & 1;
    };
    bool nested = false;
    for (int pass = 0; pass < 2 && !nested; pass++) {
        for (u32 pc = 0; pc < size; pc++) {
            const Instruction instr{code[pc]};
            const auto info = instr.opcode.Value().GetInfo();
            const auto op = instr.opcode.Value().EffectiveOpCode();
            bool from = false;
            nihstro::DestRegister dest;
            if (info.type == OpCode::Type::Arithmetic) {
                const bool inv = 0 != (info.subtype & OpCode::Info::SrcInversed);
                from = src_tainted(instr.common.GetSrc1(inv), !inv * instr.common.address_register_index) ||
                       ((info.subtype & OpCode::Info::Src2) &&
                        src_tainted(instr.common.GetSrc2(inv), inv * instr.common.address_register_index));
                if (op == OpCode::Id::MOVA) {
                    nested |= from;
                    continue;
                }
                dest = instr.common.dest.Value();
            } else if (info.type == OpCode::Type::MultiplyAdd &&
                       (op == OpCode::Id::MAD || op == OpCode::Id::MADI)) {
                const bool inv = op == OpCode::Id::MADI;
                from = src_tainted(instr.mad.GetSrc1(inv), 0) ||
                       src_tainted(instr.mad.GetSrc2(inv), !inv * instr.mad.address_register_index) ||
                       src_tainted(instr.mad.GetSrc3(inv), inv * instr.mad.address_register_index);
                dest = instr.mad.dest.Value();
            } else {
                continue;
            }
            if (dest.GetRegisterType() == RegisterType::Temporary) {
                const u32 bit = 1u << (dest.GetIndex() & 15);
                tainted = from ? (tainted | bit) : (tainted & ~bit);
            }
        }
    }
    cache.emplace(hash, nested);
    LOG_INFO(Render, "HWNEST prog={:016x} nested indexing {}", hash, nested ? "yes" : "no");
    return nested;
}

using Pica::PipelineRegs;

// fetch8888=1 (A/B): 2-element byte attributes fetched as 8_8_8_8 (the extra two components
// masked off). NSMB2's two-bone skinning (bone index / weight pairs, UINT_8_8) drew wrong on the
// console GPU while single bytes (UINT_8) and colours (8_8_8_8) were right; Cemu draws all of them
bool fetch_8_8_as_8888 = false;

GX2AttribFormat AttribFormat(PipelineRegs::VertexAttributeFormat format, u32 elements) {
    using F = PipelineRegs::VertexAttributeFormat;
    u32 type;
    u32 flags = GX2_ATTRIB_FLAG_SCALED; // integers convert to float without normalizing
    switch (format) {
    case F::BYTE:
    case F::UBYTE:
        type = elements == 1                         ? GX2_ATTRIB_TYPE_8
               : elements == 2 && !fetch_8_8_as_8888 ? GX2_ATTRIB_TYPE_8_8
                                                     : GX2_ATTRIB_TYPE_8_8_8_8;
        if (format == F::BYTE)
            flags |= GX2_ATTRIB_FLAG_SIGNED;
        break;
    case F::SHORT:
        type = elements == 1   ? GX2_ATTRIB_TYPE_16
               : elements == 2 ? GX2_ATTRIB_TYPE_16_16
                               : GX2_ATTRIB_TYPE_16_16_16_16;
        flags |= GX2_ATTRIB_FLAG_SIGNED;
        break;
    case F::FLOAT:
    default:
        type = elements == 1   ? GX2_ATTRIB_TYPE_32_FLOAT
               : elements == 2 ? GX2_ATTRIB_TYPE_32_32_FLOAT
               : elements == 3 ? GX2_ATTRIB_TYPE_32_32_32_FLOAT
                               : GX2_ATTRIB_TYPE_32_32_32_32_FLOAT;
        break;
    }
    return static_cast<GX2AttribFormat>(flags | type);
}

// 8/16-bit integers as integers (int_attributes): the shader converts them to float
GX2AttribFormat AttribFormatInt(PipelineRegs::VertexAttributeFormat format, u32 elements) {
    using F = PipelineRegs::VertexAttributeFormat;
    const bool byte = format == F::BYTE || format == F::UBYTE;
    const u32 type = byte ? (elements == 1                         ? GX2_ATTRIB_TYPE_8
                             : elements == 2 && !fetch_8_8_as_8888 ? GX2_ATTRIB_TYPE_8_8
                                                                   : GX2_ATTRIB_TYPE_8_8_8_8)
                          : (elements == 1   ? GX2_ATTRIB_TYPE_16
                             : elements == 2 ? GX2_ATTRIB_TYPE_16_16
                                             : GX2_ATTRIB_TYPE_16_16_16_16);
    u32 flags = GX2_ATTRIB_FLAG_INTEGER;
    if (format != F::UBYTE)
        flags |= GX2_ATTRIB_FLAG_SIGNED;
    return static_cast<GX2AttribFormat>(flags | type);
}

// Emulated memory is little-endian like the GPU, so no swap (GX2's DEFAULT swaps the
// big-endian data the CPU writes)
constexpr GX2EndianSwapMode GuestSwap = GX2_ENDIAN_SWAP_NONE;

// Destination selects: unused components read as 0, w as 1 (PICA's default fill)
constexpr u32 AttribMasks[] = {0, 0x00040405, 0x00010405, 0x00010205, 0x00010203};
// Integer fetches: missing components 0 (the shader sets w = 1, AttribLoadFlags::OneW)
constexpr u32 AttribMasksInt[] = {0, 0x00040404, 0x00010404, 0x00010204, 0x00010203};

GX2PrimitiveMode PrimitiveMode(PipelineRegs::TriangleTopology topology) {
    switch (topology) {
    case PipelineRegs::TriangleTopology::Strip:
        return GX2_PRIMITIVE_MODE_TRIANGLE_STRIP;
    case PipelineRegs::TriangleTopology::Fan:
        return GX2_PRIMITIVE_MODE_TRIANGLE_FAN;
    default:
        return GX2_PRIMITIVE_MODE_TRIANGLES;
    }
}

} // namespace

void SetHardwareVertexShaders(bool on) {
    RasterizerGX2::SetHardwareShaders(on);
}

void SetVerticesInPlace(bool on) {
    vertices_in_place = on;
}

void SetHardwareLit(bool on) {
    hardware_lit = on;
}

bool uniform_flags = false;
void SetUniformFlags(bool on) {
    uniform_flags = on;
}
bool UniformFlags() {
    return uniform_flags;
}

void SetUniformReuse(bool on) {
    uniform_reuse = on;
}

void SetUniformDelta(bool on) {
    uniform_delta = on;
}

void SetHwAccurateMul(bool on) {
    hw_accurate_mul = on;
}

void SetIntAttributes(bool on) {
    int_attributes = on;
}

void SetCpuVertexShaders(const std::string& list) {
    cpu_vs_hashes.clear();
    for (std::size_t pos = 0; pos < list.size();) {
        const std::size_t end = std::min(list.find(',', pos), list.size());
        cpu_vs_hashes.push_back(std::strtoull(list.substr(pos, end - pos).c_str(), nullptr, 16));
        pos = end + 1;
    }
    if (!cpu_vs_hashes.empty())
        LOG_INFO(Render, "GX2 cpuvs: {} shader configurations on the CPU", cpu_vs_hashes.size());
}

void SetCpuPrograms(const std::string& list) {
    // cpuprog=<hex>[,<hex>...] (debug): these PICA programs (any configuration) draw on the CPU
    cpu_programs.clear();
    for (std::size_t pos = 0; pos < list.size();) {
        const std::size_t end = std::min(list.find(',', pos), list.size());
        if (const u64 h = std::strtoull(list.substr(pos, end - pos).c_str(), nullptr, 16))
            cpu_programs.push_back(h);
        pos = end + 1;
    }
}

void SetFetch8888(bool on) {
    fetch_8_8_as_8888 = on;
    LOG_INFO(Render, "GX2 2-byte attributes fetched as 8_8_8_8 {}", on ? "on" : "off");
}

void SetAddressProgramsOnCpu(bool on) {
    address_programs_cpu = on;
    LOG_INFO(Render, "GX2 all address-register programs on the CPU {}", on ? "on" : "off");
}

void SetVertexAlign(bool on) {
    vertex_align = on;
    LOG_INFO(Render, "GX2 vertex repack for unaligned layouts {}", on ? "on" : "off");
}

void SetDumpVertexGlsl(bool on) {
    dump_vertex_glsl = on;
    if (on)
        mkdir(Common::WiiUHome("glsl").c_str(), 0777);
}

std::string glsl_variant;

void SetGlslVariant(const std::string& name) {
    glsl_variant = name;
    if (!name.empty())
        LOG_INFO(Render, "GLSL overrides from glsl/{}/", name);
}

void SetAddressProgramsOnGpu(bool on) {
    address_programs_on_gpu = on;
    LOG_INFO(Render, "GX2 hw VS for address-register programs {}", on ? "on" : "off");
}

void SetNestedIndexOnCpu(bool on) {
    nested_index_cpu = on;
    LOG_INFO(Render, "GX2 nested-index vertex shaders on the CPU {}", on ? "on" : "off");
}

void RasterizerGX2::SetHardwareShaders(bool on) {
    hardware_shaders = on;
    LOG_INFO(Render, "GX2 hardware vertex shaders {}", on ? "on" : "off");
}

void SetDepthPair(bool on) {
    depth_pair = on;
    cpu_geometry.fill(0);
    cpu_geometry_next = 0;
}

bool RasterizerGX2::AccelerateDrawBatch(bool is_indexed) {
    // depthpair: the geometry this draw reads (see depth_pair)
    u64 geometry = 0;
    if (depth_pair) {
        const auto& p = regs.pipeline;
        geometry = (u64{p.vertex_attributes.base_address.Value()} << 36) ^
                   (u64{p.index_array.offset.Value()} << 8) ^ (u64{p.num_vertices} << 40) ^
                   (u64{p.vertex_offset} << 20) ^ (is_indexed ? 1u : 2u);
    }
    const auto to_cpu = [&] {
        // A depth-writing CPU draw: later draws of this geometry follow it to the CPU path
        const auto& om = regs.framebuffer.output_merger;
        if (depth_pair && om.depth_test_enable && om.depth_write_enable &&
            regs.framebuffer.framebuffer.allow_depth_stencil_write != 0 &&
            std::find(cpu_geometry.begin(), cpu_geometry.end(), geometry) == cpu_geometry.end()) {
            cpu_geometry[cpu_geometry_next++ % cpu_geometry.size()] = geometry;
        }
        return g_exp_cpuvsskip; // (cpuvsskip: dropped)
    };
    if (!hardware_shaders || regs.pipeline.use_gs != PipelineRegs::UseGS::No) {
        cpu_gs++;
        return to_cpu();
    }
    if (!regs.lighting.disable && !hardware_lit && !(DebugMask() & 0x80000)) {
        cpu_lighting++;
        return to_cpu();
    }
    if (regs.framebuffer.IsShadowRendering()) {
        cpu_shadow++;
        return to_cpu();
    }
    if (depth_pair && cpu_geometry_next &&
        std::find(cpu_geometry.begin(), cpu_geometry.end(), geometry) != cpu_geometry.end()) {
        hw_pair_cpu++;
        return g_exp_cpuvsskip;
    }
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Gx2Submit);
    if (!DrawHardwareVertices(is_indexed)) {
        hw_fallbacks++;
        return to_cpu();
    }
    return true;
}

s32 RasterizerGX2::Pipeline::RegLocation(u32 reg) const {
    s8& cached = reg_locations[reg & 15];
    if (cached == -2) {
        cached = static_cast<s8>(
            AttribLocation(program.vertex, fmt::format("vs_in_typed_reg{}", reg).c_str()));
    }
    return cached;
}

bool RasterizerGX2::DrawHardwareVertices(bool is_indexed) {
    using namespace Pica::Shader::Generator;
    auto& setup = pica.vs_setup;
    std::optional<WiiUPerf::Scope> pipe_scope;
    pipe_scope.emplace(WiiUPerf::Sub::Gx2Pipe);
    const auto& regs = pica.regs.internal;
    const auto& attributes = regs.pipeline.vertex_attributes;
    // As ShaderUnit::LoadInput: attributes 0..max_input_attribute_index each feed one register (a
    // later attribute overwrites an earlier one on the same register), and a default attribute
    // wins over loader data (VertexLoader::LoadVertex). source_attr[reg] = the attribute that ends
    // up in reg, -1 if none.
    std::array<s32, 16> source_attr;
    source_attr.fill(-1);
    for (u32 attr = 0; attr <= regs.vs.max_input_attribute_index; ++attr) {
        source_attr[regs.vs.GetRegisterForAttribute(attr)] = static_cast<s32>(attr);
    }
    const PicaVSConfig config{pica.regs.internal, setup};
    ExtraVSConfig extra{};
    extra.use_clip_planes = false;
    extra.use_geometry_shader = false;
    extra.sanitize_mul = accurate_mul && hw_accurate_mul; // hwmul=0: plain (A/B)
    extra.separable_shader = false;
    extra.load_flags.fill(AttribLoadFlags::Float);
    if (int_attributes) {
        // 8/16-bit inputs fetched as integers and converted in the shader (GX2's scaled fetch
        // came out normalized: MK7's vertex colours, x/255 in the shader, were black)
        for (u32 reg = 0; reg < 16; ++reg) {
            const s32 a = source_attr[reg];
            if (a < 0 || attributes.IsDefaultAttribute(a) || attributes.GetNumElements(a) == 0)
                continue;
            const auto format = attributes.GetFormat(a);
            if (format == PipelineRegs::VertexAttributeFormat::FLOAT)
                continue;
            extra.load_flags[reg] = format == PipelineRegs::VertexAttributeFormat::UBYTE
                                        ? AttribLoadFlags::Uint
                                        : AttribLoadFlags::Sint;
            if (attributes.GetNumElements(a) < 4)
                extra.load_flags[reg] |= AttribLoadFlags::OneW;
        }
    }
    // Named, so the reference in hw stays valid (std::function heap-allocated these captures on
    // every draw, D0c)
    const auto generate_vs = [&] {
            std::string source = GLSL::GenerateVertexShader(setup, config, extra);
            if ((dump_vertex_glsl || !glsl_variant.empty()) && !source.empty()) {
                // Debug: a hand-edited replacement for this program, if there is one
                // (glslvar=<name>: from glsl/<name>/ instead, one variant per battery run)
                const std::string over = fmt::format(
                    "{}glsl/{}override-{:016x}-{:016x}.vert", WiiUHomeDir(),
                    glsl_variant.empty() ? std::string{} : glsl_variant + "/",
                    setup.GetProgramCodeHash(),
                    Common::HashCombine(config.Hash(), Common::ComputeHash64(&extra, sizeof(extra))));
                if (std::FILE* f = std::fopen(over.c_str(), "rb")) {
                    std::string text;
                    char buf[4096];
                    for (size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;)
                        text.append(buf, n);
                    std::fclose(f);
                    LOG_INFO(Render, "GLSL override for {:016x} ({} bytes)",
                             setup.GetProgramCodeHash(), text.size());
                    source = std::move(text);
                }
                // Debug (glsldump=1): the GLSL of each hardware vertex shader, named by program
                // ("lit-": drawn with PICA lighting on)
                const std::string name = fmt::format("{}glsl/{}{:016x}-{:016x}.vert", WiiUHomeDir(),
                                                     regs.lighting.disable ? "" : "lit-",
                                                     setup.GetProgramCodeHash(),
                    Common::HashCombine(config.Hash(), Common::ComputeHash64(&extra, sizeof(extra))));
                if (!dump_vertex_glsl) {
                } else if (std::FILE* f = std::fopen(name.c_str(), "wb")) {
                    std::fwrite(source.data(), 1, source.size(), f);
                    std::fclose(f);
                }
            }
            return source.empty() ? source : std::string{GLSL_PREAMBLE} + source;
        };
    // vsmemo: same config and extra bytes as the previous draw: the same hash
    static PicaVSConfig memo_config;
    static ExtraVSConfig memo_extra{};
    static u64 memo_vs_hash = 0;
    static bool memo_vs_valid = false;
    u64 vs_hash;
    if (g_vs_memo && memo_vs_valid &&
        std::memcmp(&memo_config.state, &config.state, sizeof(config.state)) == 0 &&
        std::memcmp(&memo_extra, &extra, sizeof(extra)) == 0) {
        vs_hash = memo_vs_hash;
    } else {
        vs_hash = Common::HashCombine(config.Hash(), Common::ComputeHash64(&extra, sizeof(extra)));
        if (g_vs_memo) {
            memo_config = config;
            memo_extra = extra;
            memo_vs_hash = vs_hash;
            memo_vs_valid = true;
        }
    }
    // cpuvs=<hash>[,<hash>...] (debug): these shader configurations (the hash in glsldump's file
    // names, after the program) draw on the CPU, to find which one draws wrong on the console
    if (!cpu_vs_hashes.empty() &&
        std::find(cpu_vs_hashes.begin(), cpu_vs_hashes.end(), vs_hash) != cpu_vs_hashes.end()) {
        hw_addr_cpu++;
        return false;
    }
    const HwVertexShader hw{
        vs_hash,
        &generate_vs,
        [](const void* f) { return (*static_cast<decltype(&generate_vs)>(f))(); }};
    // No pipeline yet (compiling in the background, or no GLSL): the CPU path draws this one
    const Pipeline* compiled = GetPipeline(&hw);
    if (!compiled) {
        return false;
    }
    // addrcpu=1 (A/B): every program with address-register (MOVA/LOOP) uniform reads draws on the
    // CPU (the intro Koopalings were wrong on the console GPU while flatjmp was on; see hwaddr)
    if (address_programs_cpu && UsesAddressRegisters(setup)) {
        hw_addr_cpu++;
        return false;
    }
    // hwnest=1: text shaders with nested indexed uniform reads draw on the CPU (console glyphs)
    if (!cpu_programs.empty() &&
        std::find(cpu_programs.begin(), cpu_programs.end(), setup.GetProgramCodeHash()) != cpu_programs.end()) {
        hw_addr_cpu++;
        return false;
    }
    if (nested_index_cpu && UsesNestedIndexing(setup)) {
        hw_nest_cpu++;
        return false;
    }
    // Vertex shaders CafeGLSL compiled with a deep control-flow stack (6: MK7's and NSMB2's
    // skinned models; the rest is at most 4) stay on the CPU only with hwaddr=0 (A/B)
    if (!address_programs_on_gpu && compiled->program.vertex &&
        ((compiled->program.vertex->regs.sq_pgm_resources_vs >> 8) & 0xFF) >= DeepStack) {
        hw_addr_cpu++;
        return false;
    }
    pipe_scope.reset();

    const auto info = AnalyzeVertexArray(is_indexed);
    if (info.Invalid()) {
        return true; // nothing to draw
    }
    const u32 vertex_count = info.vs_input_index_max - info.vs_input_index_min + 1;
    const u32 count = regs.pipeline.num_vertices;
    const bool index_u16 = regs.pipeline.index_array.format != 0;
    const u8* index_source =
        is_indexed ? memory.GetPhysicalPointer(regs.pipeline.vertex_attributes.GetPhysicalBaseAddress() +
                                               regs.pipeline.index_array.offset)
                   : nullptr;
    // Indexed draws whose indices span much more than they use copy only the used vertices (MK7:
    // ~23-vertex draws spanning up to 1.5 MB of vertex data; copying the span was 54% of a hwlit
    // frame on the console, p11). gather = used source vertices in first-use order, compact = the
    // new index of each index. Tags avoid clearing the 64K-entry tables per draw.
    static std::vector<u32> gather, compact;
    static std::array<u32, 65536> remap_tag{}, remap_slot{};
    static u32 remap_gen = 0;
    bool use_gather = false;
    if (is_indexed && count < vertex_count / 2) {
        if (++remap_gen == 0) {
            remap_tag.fill(0);
            remap_gen = 1;
        }
        gather.clear();
        compact.resize(count);
        for (u32 k = 0; k < count; k++) {
            const u32 index = index_u16 ? static_cast<u32>(index_source[2 * k] |
                                                           (index_source[2 * k + 1] << 8))
                                        : index_source[k];
            if (remap_tag[index] != remap_gen) {
                remap_tag[index] = remap_gen;
                remap_slot[index] = static_cast<u32>(gather.size());
                gather.push_back(index);
            }
            compact[k] = remap_slot[index];
        }
        use_gather = gather.size() < vertex_count / 2;
    }
    const u32 copied = use_gather ? static_cast<u32>(gather.size()) : vertex_count;
    const u64 input_size = static_cast<u64>(info.vs_input_size) * copied / vertex_count;
    // Draws spanning over 1 MB stay on the CPU. (Before the big-endian index fix in
    // AnalyzeVertexArray, MK7's and NSMB2's skinned models looked like this; their real spans are
    // small.) Counted, not logged per draw
    if (input_size > STREAM_BUFFER_SIZE / 8 || info.vs_input_size > STREAM_BUFFER_SIZE / 8) {
        hw_too_large++;
        return false;
    }

    const Pipeline* pipeline = BeginDraw(&hw);
    if (!pipeline) {
        return false;
    }
    // Diagnostic (skinning garble): GPRs and stack CafeGLSL gave each hardware vertex shader
    {
        static std::unordered_map<const void*, bool> seen;
        const GX2VertexShader* vs = pipeline->program.vertex;
        // try_emplace: emplace built (and freed) a node on every draw, D0c
        if (vs && seen.size() < 200 && seen.try_emplace(vs, true).second) {
            const u32 res = vs->regs.sq_pgm_resources_vs;
            LOG_INFO(Render, "HWVSRES prog={:016x} addr={} gprs={} stack={} size={}",
                     setup.GetProgramCodeHash(), UsesAddressRegisters(setup), res & 0xFF,
                     (res >> 8) & 0xFF, vs->size);
        }
    }
    debug_draws++;
    hw_draws++;
    hw_vertices += regs.pipeline.num_vertices;
    hw_gathered += use_gather ? 1 : 0;
    WiiUPerf::Scope vtx_scope(WiiUPerf::Sub::Gx2Vtx);

    // Vertex arrays: one GX2 attribute buffer per PICA loader, copied from emulated memory
    const PAddr base_address = attributes.GetPhysicalBaseAddress();
    std::array<GX2AttribStream, 32> streams{};
    u32 stream_count = 0;
    if (dump_vertex_glsl) {
        // Debug (glsldump=1): how each input register is fed, a few times per program
        static std::unordered_map<u64, u32> logged;
        if (logged[setup.GetProgramCodeHash()]++ < 6) {
            std::string text;
            for (u32 reg = 0; reg < 16; ++reg) {
                const s32 a = source_attr[reg];
                if (a < 0)
                    continue;
                text += fmt::format(" r{}=a{}:{}{}x{}", reg, a,
                                    attributes.IsDefaultAttribute(a) ? "def" : "",
                                    static_cast<u32>(attributes.GetFormat(a)),
                                    attributes.GetNumElements(a));
            }
            const auto& f7 = setup.uniforms.f[7];
            LOG_INFO(Render, "HWVSIN prog={:016x} total={} maxin={}{} f7=({},{},{},{})",
                     setup.GetProgramCodeHash(), attributes.GetNumTotalAttributes(),
                     regs.vs.max_input_attribute_index.Value(), text, f7.x.ToFloat32(),
                     f7.y.ToFloat32(), f7.z.ToFloat32(), f7.w.ToFloat32());
        }
    }
    std::optional<WiiUPerf::Scope> copy_scope;
    copy_scope.emplace(WiiUPerf::Sub::Gx2VtxCopy);

    u64 rep_data = 0; // measrep=1
    u32 buffer_index = 0;
    // Whether the GPU may read this guest memory after the GPU thread is done with the draw (not a
    // copy, not written by the CPU since)
    const auto gpu_may_read_late = [&](PAddr addr, u32 size) {
        return !(VideoCore::GpuThread::g_guard_on &&
                 (VideoCore::GpuThread::OverlayPointer(addr) != nullptr ||
                  memory.GuardWritten(addr, size)));
    };
    // D0f: whether the CPU wrote none of this draw's vertex / index data (replay candidate)
    bool d0f_static = !is_indexed || gpu_may_read_late(regs.pipeline.vertex_attributes.GetPhysicalBaseAddress() +
                                                           regs.pipeline.index_array.offset,
                                                       count * (index_u16 ? 2 : 1));
    for (const auto& loader : attributes.attribute_loaders) {
        if (loader.component_count == 0 || loader.byte_count == 0) {
            continue;
        }
        const u32 first_stream = stream_count;
        std::array<u32, 12> stream_bytes{}; // bytes each stream of this loader fetches
        u32 offset = 0;
        for (u32 comp = 0; comp < loader.component_count && comp < 12; ++comp) {
            const u32 attribute = loader.GetComponent(comp);
            if (attribute >= 12) {
                // 12-15: 4, 8, 12 or 16 bytes of padding
                offset = Common::AlignUp(offset, 4u);
                offset += (attribute - 11) * 4;
                continue;
            }
            const u32 elements = attributes.GetNumElements(attribute);
            if (elements == 0) {
                continue;
            }
            offset = Common::AlignUp(offset, attributes.GetElementSizeInBytes(attribute));
            const u32 reg = regs.vs.GetRegisterForAttribute(attribute);
            const bool feeds_reg = source_attr[reg] == static_cast<s32>(attribute) &&
                                   !attributes.IsDefaultAttribute(attribute);
            const s32 location = feeds_reg ? pipeline->RegLocation(reg) : -1;
            if (location >= 0 && stream_count < streams.size()) {
                const auto format = attributes.GetFormat(attribute);
                GX2AttribStream& stream = streams[stream_count++];
                stream.location = static_cast<u32>(location);
                stream.buffer = buffer_index;
                stream.offset = offset;
                const bool as_int =
                    int_attributes && format != PipelineRegs::VertexAttributeFormat::FLOAT;
                stream.format = as_int ? AttribFormatInt(format, elements)
                                       : AttribFormat(format, elements);
                stream.type = GX2_ATTRIB_INDEX_PER_VERTEX;
                stream.aluDivisor = 0;
                stream.mask = as_int ? AttribMasksInt[elements] : AttribMasks[elements];
                stream.endianSwap = GuestSwap;
                stream_bytes[stream_count - 1 - first_stream] =
                    elements * attributes.GetElementSizeInBytes(attribute);
            }
            offset += attributes.GetStride(attribute);
        }

        const PAddr data_addr =
            base_address + loader.data_offset + info.vs_input_index_min * loader.byte_count;
        {
            WiiUPerf::Scope flush_scope(WiiUPerf::Sub::Gx2VtxFlush);
            res_cache.FlushRegion(data_addr, loader.byte_count * vertex_count);
        }
        // vtxalign: an unaligned stride or attribute offset gets a repacked copy (never in place)
        bool repack = false;
        u32 stride = loader.byte_count;
        std::array<u32, 12> source_offset{};
        if (vertex_align) {
            // (an in-place array also moves its streams by the base address modulo the buffer alignment)
            repack = (loader.byte_count & 3) != 0 || (vertices_in_place && (data_addr & 3) != 0);
            for (u32 s = first_stream; s < stream_count; s++)
                repack |= (streams[s].offset & 3) != 0;
        }
        if (repack) {
            u32 packed = 0;
            for (u32 s = first_stream; s < stream_count; s++) {
                source_offset[s - first_stream] = streams[s].offset;
                streams[s].offset = packed;
                packed += Common::AlignUp(stream_bytes[s - first_stream], 4u);
            }
            stride = std::max(packed, 4u);
            hw_repacked_arrays++;
            hw_repacked_bytes += u64{stride} * copied;
            if (dump_vertex_glsl) {
                static std::unordered_set<std::string> seen;
                std::string text = fmt::format("stride {}->{} g{}", static_cast<u32>(loader.byte_count), stride, use_gather);
                for (u32 s2 = first_stream; s2 < stream_count; s2++)
                    if (source_offset[s2 - first_stream] != streams[s2].offset || (source_offset[s2 - first_stream] & 3))
                        text += fmt::format(" L{}:{}>{}:{}:{:x}", streams[s2].location, source_offset[s2 - first_stream],
                                            streams[s2].offset, stream_bytes[s2 - first_stream], static_cast<u32>(streams[s2].format));
                    else
                        text += fmt::format(" L{}:{}", streams[s2].location, stream_bytes[s2 - first_stream]);
                if (seen.insert(text).second)
                    LOG_INFO(Render, "REPACK {}", text);
            }
        }
        const u32 data_size = loader.byte_count * copied;
        if (WiiUMeas::g_repeat && !use_gather)
            rep_data = Common::HashCombine(
                rep_data, Common::ComputeHash64(memory.GetPhysicalPointer(data_addr), data_size));
        const PAddr array_addr = data_addr;
        const u32 array_size = data_size;
        // vtxguard: never in place from a copy (freed after the item) or from pages the CPU
        // writes (GX2 reads in-place arrays after the GPU thread is done with them)
        const bool guarded_dynamic =
            VideoCore::GpuThread::g_guard_on &&
            (VideoCore::GpuThread::OverlayPointer(array_addr) != nullptr ||
             memory.GuardWritten(array_addr, array_size));
        d0f_static &= !guarded_dynamic;
        u8* in_place = vertices_in_place && !use_gather && !guarded_dynamic && !repack
                           ? memory.GetPhysicalPointer(array_addr)
                           : nullptr;
        if (Pica::g_d0) {
            const u32 why = in_place ? 0 : use_gather ? 1 : guarded_dynamic ? 2 : 3;
            d0_arrays[why]++;
            d0_array_bytes[why] += array_size;
        }
        if (in_place) {
            // vtxinplace=1 (A/B): GX2 reads the guest array where it is (FCRAM/VRAM are MEM2,
            // GPU-visible); the base goes down to the buffer alignment and the streams move up
            const u32 delta =
                reinterpret_cast<uintptr_t>(in_place) & (GX2_VERTEX_BUFFER_ALIGNMENT - 1);
            for (u32 s = first_stream; s < stream_count; s++)
                streams[s].offset += delta;
            u8* base = in_place - delta;
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, base, array_size + delta + 16);
            GX2SetAttribBuffer(buffer_index, array_size + delta + 16, loader.byte_count, base);
            hw_inplace_arrays++;
            buffer_index++;
            continue;
        }
        if (repack) {
            // One attribute at a time into its aligned slot; the padding stays zero
            const u32 packed_size = stride * copied;
            u8* data = stream.Allocate(packed_size + 16, GX2_VERTEX_BUFFER_ALIGNMENT);
            std::memset(data, 0, packed_size + 16);
            const u8* source = use_gather
                                   ? memory.GetPhysicalPointer(base_address + loader.data_offset)
                                   : memory.GetPhysicalPointer(data_addr);
            const u32 size = loader.byte_count;
            for (u32 j = 0; j < copied; j++) {
                const u8* vertex = source + (use_gather ? gather[j] : j) * size;
                u8* out = data + j * stride;
                for (u32 s = first_stream; s < stream_count; s++)
                    std::memcpy(out + streams[s].offset, vertex + source_offset[s - first_stream],
                                stream_bytes[s - first_stream]);
            }
            StreamBuffer::Commit(data, packed_size + 16, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
            WiiUMeas::VertexBytes(packed_size);
            GX2SetAttribBuffer(buffer_index, packed_size + 16, stride, data);
            buffer_index++;
            continue;
        }
        // +16: a 3-element 8/16-bit attribute is fetched as 4 elements
        u8* data = stream.Allocate(data_size + 16, GX2_VERTEX_BUFFER_ALIGNMENT);
        ZeroLines(data, data_size);
        if (use_gather) {
            const u8* source = memory.GetPhysicalPointer(base_address + loader.data_offset);
            const u32 size = loader.byte_count;
            for (u32 j = 0; j < copied; j++)
                std::memcpy(data + j * size, source + gather[j] * size, size);
        } else {
            std::memcpy(data, memory.GetPhysicalPointer(data_addr), data_size);
        }
        StreamBuffer::Commit(data, data_size + 16, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
        WiiUMeas::VertexBytes(data_size);
        GX2SetAttribBuffer(buffer_index, data_size + 16, loader.byte_count, data);
        buffer_index++;
    }

    copy_scope.reset();

    std::optional<WiiUPerf::Scope> fetch_scope;
    fetch_scope.emplace(WiiUPerf::Sub::Gx2VtxFetch);
    // Default (constant) attributes for the inputs no loader fills: one per-instance float4 each
    constexpr u32 default_buffer = 15;
    std::array<float, 64> defaults{};
    u32 default_count = 0;
    for (u32 i = 0; i < 16; ++i) {
        if (!attributes.IsDefaultAttribute(i)) {
            continue;
        }
        const u32 reg = regs.vs.GetRegisterForAttribute(i);
        if (source_attr[reg] != static_cast<s32>(i)) {
            continue;
        }
        const s32 location = pipeline->RegLocation(reg);
        if (location < 0 || stream_count >= streams.size()) {
            continue;
        }
        const auto& value = pica.input_default_attributes[i];
        defaults[default_count * 4 + 0] = value.x.ToFloat32();
        defaults[default_count * 4 + 1] = value.y.ToFloat32();
        defaults[default_count * 4 + 2] = value.z.ToFloat32();
        defaults[default_count * 4 + 3] = value.w.ToFloat32();
        GX2AttribStream& stream = streams[stream_count++];
        stream.location = static_cast<u32>(location);
        stream.buffer = default_buffer;
        stream.offset = default_count * 16;
        stream.format = GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32;
        // defvtx=1: per-vertex with stride 0 instead (A/B)
        stream.type = GX2_ATTRIB_INDEX_PER_INSTANCE;
        stream.aluDivisor = 1;
        stream.mask = AttribMasks[4];
        stream.endianSwap = GX2_ENDIAN_SWAP_DEFAULT;
        default_count++;
    }
    if (default_count) {
        // defvtx=1: one copy per vertex (Cemu's GL backend crashes on stride 0)
        const u32 one = default_count * 16;
        const u32 copies = 1;
        const u32 size = one * copies;
        u8* data = stream.Allocate(size, GX2_VERTEX_BUFFER_ALIGNMENT);
        for (u32 c = 0; c < copies; c++)
            std::memcpy(data + c * one, defaults.data(), one);
        StreamBuffer::Commit(data, size, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
        GX2SetAttribBuffer(default_buffer, size, 16, data);
    }

    // The fetch shader for this layout (cached: layouts repeat). fetchmemo: the same stream
    // layout bytes as the previous draw: the same fetch shader (map entries are never removed)
    static std::array<GX2AttribStream, 32> memo_streams{};
    static u32 memo_stream_count = ~0u;
    static const GX2FetchShader* memo_fetch = nullptr;
    if (g_fetch_memo && stream_count == memo_stream_count &&
        std::memcmp(memo_streams.data(), streams.data(), stream_count * sizeof(GX2AttribStream)) == 0) {
        SetFetchShaderCached(memo_fetch);
    } else {
    const u64 layout_hash =
        Common::ComputeHash64(streams.data(), stream_count * sizeof(GX2AttribStream));
    auto fetch_it = fetch_shaders.find(layout_hash);
    if (fetch_it == fetch_shaders.end()) {
        FetchShader fetch;
        const u32 size = GX2CalcFetchShaderSizeEx(stream_count, GX2_FETCH_SHADER_TESSELLATION_NONE,
                                                  GX2_TESSELLATION_MODE_DISCRETE);
        fetch.program = AllocGPU(size, GX2_SHADER_PROGRAM_ALIGNMENT);
        GX2InitFetchShaderEx(&fetch.shader, static_cast<u8*>(fetch.program), stream_count,
                             streams.data(), GX2_FETCH_SHADER_TESSELLATION_NONE,
                             GX2_TESSELLATION_MODE_DISCRETE);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, fetch.program, size);
        fetch_it = fetch_shaders.emplace(layout_hash, fetch).first;
    }
    SetFetchShaderCached(&fetch_it->second.shader);
    if (g_fetch_memo) {
        std::memcpy(memo_streams.data(), streams.data(), stream_count * sizeof(GX2AttribStream));
        memo_stream_count = stream_count;
        memo_fetch = &fetch_it->second.shader;
    }
    }
    fetch_scope.reset();

    // PICA uniforms (bools, integers, 96 float4s), little-endian words for GX2
    if (pipeline->vs_pica_block >= 0) {
        WiiUPerf::Scope uni_scope(WiiUPerf::Sub::Gx2VtxUni);
        // Unchanged since the last block (ShaderSetup::uniforms_dirty): reuse it without
        // converting the 96 float4s again (unireuse=0 turns it off, A/B)
        u8* block = (uniform_reuse && !setup.uniforms_dirty) || g_exp_uniskip ? pica_block_cache.Reuse(stream) : nullptr;
        if (!block) {
            // Only the float uniforms written with a new value since the last block are converted
            // (unidelta=0: all 96)
            auto& uniforms = pica_shadow;
            if (!uniform_delta || pica_shadow_owner != &setup) {
                uniforms.SetFromRegs(setup);
                pica_shadow_owner = uniform_delta ? &setup : nullptr;
            } else {
                uniforms.b = 0;
                for (u32 j = 0; j < setup.uniforms.b.size(); j++)
                    uniforms.b |= setup.uniforms.b[j] << j;
                for (u32 j = 0; j < setup.uniforms.i.size(); j++) {
                    const auto& value = setup.uniforms.i[j];
                    uniforms.i[j] = Common::MakeVec<u32>(value.x, value.y, value.z, value.w);
                }
                for (u32 w = 0; w < 2; w++) {
                    for (u64 bits = setup.f_dirty[w]; bits; bits &= bits - 1) {
                        const u32 j = w * 64 + std::countr_zero(bits);
                        if (j >= setup.uniforms.f.size())
                            break;
                        const auto& value = setup.uniforms.f[j];
                        uniforms.f[j] = Common::MakeVec<f32>(value.x.ToFloat32(), value.y.ToFloat32(),
                                                             value.z.ToFloat32(), value.w.ToFloat32());
                    }
                }
            }
            setup.f_dirty = {0, 0};
            block = pica_block_cache.Get(stream, &uniforms, sizeof(uniforms),
                                         GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
            setup.uniforms_dirty = false;
        }
        GX2SetVertexUniformBlock(pipeline->vs_pica_block, sizeof(VSPicaUniformData), block);
    }

    const GX2PrimitiveMode mode = PrimitiveMode(regs.pipeline.triangle_topology);
    if (hw_debug_invalidate)
        stream.InvalidateAll();
    if (is_indexed) {
        // Indices rebased to the first copied vertex (or the gathered ones' new numbers); 16-bit
        // unless the copied vertices need 32
        std::optional<WiiUPerf::Scope> idx_scope;
        idx_scope.emplace(WiiUPerf::Sub::Gx2VtxIdx);
        const u8* source = index_source;
        const u32 min = info.vs_input_index_min;
        const bool wide = copied > 0xFFFF;
        const u32 size = count * (wide ? 4 : 2);
        u8* indices = stream.Allocate(size, GX2_VERTEX_BUFFER_ALIGNMENT);
        ZeroStreamLines(indices, size);
        for (u32 k = 0; k < count; k++) {
            const u32 index =
                use_gather ? compact[k]
                           : (index_u16 ? static_cast<u32>(source[2 * k] | (source[2 * k + 1] << 8))
                                        : source[k]) -
                                 min;
            if (wide)
                reinterpret_cast<u32*>(indices)[k] = index;
            else
                reinterpret_cast<u16*>(indices)[k] = static_cast<u16>(index);
        }
        StreamBuffer::Commit(indices, size, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
        WiiUMeas::IndexBytes(size);
        idx_scope.reset();
        WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
        GX2DrawIndexedEx(mode, count, wide ? GX2_INDEX_TYPE_U32 : GX2_INDEX_TYPE_U16, indices, 0,
                         1);
    } else {
        WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
        GX2DrawEx(mode, count, 0, 1);
    }
    runtime.MarkBusy();
    if (Pica::g_d0)
        Pica::d0f_draw_static = d0f_static;
    if (Pica::g_d0) {
        static constexpr std::pair<u32, u32> groups[7] = {{0x40, 0x80},   {0x80, 0xB0},
                                                          {0xC0, 0xE6},   {0x100, 0x140},
                                                          {0x140, 0x1C6}, {0x200, 0x233},
                                                          {0x23E, 0x2C0}};
        static u64 prev[8];
        u64 h[8];
        for (u32 i = 0; i < 7; i++)
            h[i] = Common::ComputeHash64(&regs.reg_array[groups[i].first],
                                         (groups[i].second - groups[i].first) * 4);
        h[7] = Common::ComputeHash64(&setup.uniforms.f, sizeof(setup.uniforms.f));
        bool all = d0_rep_draws != 0, uni = d0_rep_draws != 0;
        for (u32 i = 0; i < 8; i++) {
            const bool same = d0_rep_draws != 0 && h[i] == prev[i];
            d0_rep_same[i] += same;
            if (i < 7)
                all &= same;
            else
                uni = same;
            prev[i] = h[i];
        }
        d0_rep_same[8] += all;
        d0_rep_same[9] += all && uni;
        d0_rep_draws++;
    }
    if (WiiUMeas::g_repeat) {
        // Fixed-function registers without the write ports (LUT, fixed attribute, uniform and
        // program uploads) and the command-buffer registers
        static constexpr std::pair<u32, u32> ranges[] = {{0x40, 0xAF}, {0xC0, 0xE6}, {0x100, 0x1C5},
                                                         {0x200, 0x232}, {0x23E, 0x2C0}};
        u64 state = 0;
        for (const auto& [lo, hi] : ranges)
            state = Common::HashCombine(state, Common::ComputeHash64(&regs.reg_array[lo], (hi - lo) * 4));
        const u64 uni = Common::HashCombine(state, Common::ComputeHash64(&setup.uniforms, sizeof(setup.uniforms)));
        u64 full = Common::HashCombine(uni, rep_data);
        if (index_source)
            full = Common::HashCombine(full, Common::ComputeHash64(index_source, count * (index_u16 ? 2 : 1)));
        WiiUMeas::DrawRepeat(state, uni, full);
    }
    if (hw_debug_sync)
        runtime.WaitIdle();

    static OSTime last = OSGetSystemTime();
    if (OSTicksToMilliseconds(OSGetSystemTime() - last) >= 2000) {
        LOG_INFO(Render,
                 "HWVS draws={} vertices={} fallbacks={} (too large {}, deep stack {}, nested index {}) gathered={} "
                 "fetch shaders={} in-place arrays={} repacked={} ({} bytes); CPU draws: pica {} ({} verts), gs {}, lighting {}, shadow {}, depthpair {}",
                 hw_draws, hw_vertices, hw_fallbacks, hw_too_large, hw_addr_cpu, hw_nest_cpu, hw_gathered,
                 fetch_shaders.size(), hw_inplace_arrays, hw_repacked_arrays, hw_repacked_bytes, Pica::not_accelerated, Pica::not_accelerated_vertices,
                 cpu_gs, cpu_lighting, cpu_shadow, hw_pair_cpu);
        hw_draws = hw_vertices = hw_fallbacks = hw_too_large = hw_gathered = hw_addr_cpu = hw_nest_cpu = 0;
        Pica::not_accelerated = Pica::not_accelerated_vertices = 0;
        cpu_gs = cpu_lighting = cpu_shadow = hw_pair_cpu = 0;
        hw_inplace_arrays = hw_repacked_arrays = hw_repacked_bytes = 0;
        last = OSGetSystemTime();
    }
    return true;
}

} // namespace GX2
