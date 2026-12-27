// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <bit>
#include <cstdio>
#include <cstring>
#include <new>
#include <optional>
#include <sys/stat.h>
#include <coreinit/time.h>
#include <gx2/event.h>
#include <gx2/clear.h>
#include <gx2/draw.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/shaders.h>
#include "common/wiiu_perf.h"
#include "common/logging/log.h"
#include "common/scope_exit.h"
#include "video_core/pica/pica_core.h"
#include "video_core/gpu.h"
#include "video_core/rasterizer_cache/rasterizer_cache.h"
#include "common/hash.h"
#include "video_core/renderer_gx2/pixel/async_compile.h"
#include "video_core/wiiu_meas.h"
#include "video_core/renderer_gx2/texture/lut.h"
#include "video_core/renderer_gx2/texture/texture_units.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"
#include "video_core/renderer_gx2/core/rasterizer.h"
#include "video_core/wiiu/fbprof.h"
#include "video_core/renderer_gx2/vertex/hw_options.h"
#include "video_core/renderer_gx2/diag/displaylist_api.h"
#include "video_core/renderer_gx2/pixel/shared_shaders.h"
#include "video_core/renderer_gx2/pixel/standin.h"
#include "video_core/renderer_gx2/pixel/standin_ps.h"
#include "video_core/shader/generator/glsl_fs_shader_gen.h"
#include "video_core/shader/generator/glsl_shader_gen.h"
#include "video_core/renderer_gx2/core/stream_size.h"
#include <coreinit/cache.h>

// GPU cycle samplers (gx2.rpl exports wut has no header for)
extern "C" {
void GX2SampleTopGPUCycle(uint64_t* result);
void GX2SampleBottomGPUCycle(uint64_t* result);
uint64_t GX2GPUTimeToCPUTime(uint64_t time);
}

namespace GX2 {

namespace {
bool tiny_scissor = false; // gpuscissor=1
bool scissor_log = false;  // scissorlog=1: SCISSOR lines when the scissor/draw rect changes
bool state_cache = false;   // statecache=1 (W8)

// Per-draw GX2 state calls skipped when their arguments are the ones last sent since anything else
// set GX2 state (blits, depth clears, SDL, a new context: g_state_epoch)
enum StateSlot : u32 { SColor, SDepth, SViewport, SScissor, SCull, SBlend, SBlendConst, SColorCtl,
    SMask, SDepthStencil, SStencilMask, STex = 16, SSampler = 32, SlotCount = 48 };
static_assert(SlotCount == RasterizerGX2::ArgCache::Slots);
static_assert(sizeof(GX2ColorBuffer) <= 256 && sizeof(GX2DepthBuffer) <= 256 && sizeof(GX2Texture) <= 256);
}

bool RasterizerGX2::ArgCache::Same(u32 slot, const void* args, u32 n) {
    if (!state_cache)
        return false;
    if (epoch != g_state_epoch) {
        size.fill(0);
        epoch = g_state_epoch;
    }
    if (size[slot] == n && std::memcmp(data[slot].data(), args, n) == 0)
        return true;
    std::memcpy(data[slot].data(), args, n);
    size[slot] = n;
    return false;
}

namespace {

using Pica::FramebufferRegs;



GX2CompareFunction CompareFunc(FramebufferRegs::CompareFunc func) {
    static constexpr std::array<GX2CompareFunction, 8> table{{
        GX2_COMPARE_FUNC_NEVER,
        GX2_COMPARE_FUNC_ALWAYS,
        GX2_COMPARE_FUNC_EQUAL,
        GX2_COMPARE_FUNC_NOT_EQUAL,
        GX2_COMPARE_FUNC_LESS,
        GX2_COMPARE_FUNC_LEQUAL,
        GX2_COMPARE_FUNC_GREATER,
        GX2_COMPARE_FUNC_GEQUAL,
    }};
    return table[static_cast<u32>(func) & 7];
}

GX2StencilFunction StencilOp(FramebufferRegs::StencilAction action) {
    static constexpr std::array<GX2StencilFunction, 8> table{{
        GX2_STENCIL_FUNCTION_KEEP,
        GX2_STENCIL_FUNCTION_ZERO,
        GX2_STENCIL_FUNCTION_REPLACE,
        GX2_STENCIL_FUNCTION_INCR_CLAMP,
        GX2_STENCIL_FUNCTION_DECR_CLAMP,
        GX2_STENCIL_FUNCTION_INV,
        GX2_STENCIL_FUNCTION_INCR_WRAP,
        GX2_STENCIL_FUNCTION_DECR_WRAP,
    }};
    return table[static_cast<u32>(action) & 7];
}

GX2BlendMode BlendFunc(FramebufferRegs::BlendFactor factor) {
    static constexpr std::array<GX2BlendMode, 15> table{{
        GX2_BLEND_MODE_ZERO,
        GX2_BLEND_MODE_ONE,
        GX2_BLEND_MODE_SRC_COLOR,
        GX2_BLEND_MODE_INV_SRC_COLOR,
        GX2_BLEND_MODE_DST_COLOR,
        GX2_BLEND_MODE_INV_DST_COLOR,
        GX2_BLEND_MODE_SRC_ALPHA,
        GX2_BLEND_MODE_INV_SRC_ALPHA,
        GX2_BLEND_MODE_DST_ALPHA,
        GX2_BLEND_MODE_INV_DST_ALPHA,
        GX2_BLEND_MODE_BLEND_FACTOR,
        GX2_BLEND_MODE_INV_BLEND_FACTOR,
        GX2_BLEND_MODE_CONSTANT_ALPHA,
        GX2_BLEND_MODE_INV_CONSTANT_ALPHA,
        GX2_BLEND_MODE_SRC_ALPHA_SAT,
    }};
    const auto index = static_cast<u32>(factor);
    return index < table.size() ? table[index] : GX2_BLEND_MODE_ONE;
}

GX2BlendCombineMode BlendEquation(FramebufferRegs::BlendEquation equation) {
    static constexpr std::array<GX2BlendCombineMode, 5> table{{
        GX2_BLEND_COMBINE_MODE_ADD,
        GX2_BLEND_COMBINE_MODE_SUB,
        GX2_BLEND_COMBINE_MODE_REV_SUB,
        GX2_BLEND_COMBINE_MODE_MIN,
        GX2_BLEND_COMBINE_MODE_MAX,
    }};
    const auto index = static_cast<u32>(equation);
    return index < table.size() ? table[index] : GX2_BLEND_COMBINE_MODE_ADD;
}

GX2LogicOp LogicOp(FramebufferRegs::LogicOp op) {
    // ROP3 codes with source = 0xCC and destination = 0xAA
    static constexpr std::array<GX2LogicOp, 16> table{{
        GX2_LOGIC_OP_CLEAR,    // Clear
        GX2_LOGIC_OP_AND,      // And
        GX2_LOGIC_OP_REV_AND,  // AndReverse: s & ~d
        GX2_LOGIC_OP_COPY,     // Copy
        GX2_LOGIC_OP_SET,      // Set
        GX2_LOGIC_OP_INV_COPY, // CopyInverted
        GX2_LOGIC_OP_NOP,      // NoOp
        GX2_LOGIC_OP_INV,      // Invert
        GX2_LOGIC_OP_NOT_AND,  // Nand
        GX2_LOGIC_OP_OR,       // Or
        GX2_LOGIC_OP_NOR,      // Nor
        GX2_LOGIC_OP_XOR,      // Xor
        GX2_LOGIC_OP_EQUIV,    // Equiv
        GX2_LOGIC_OP_INV_AND,  // AndInverted: ~s & d
        GX2_LOGIC_OP_REV_OR,   // OrReverse: s | ~d
        GX2_LOGIC_OP_INV_OR,   // OrInverted: ~s | d
    }};
    return table[static_cast<u32>(op) & 15];
}


} // Anonymous namespace





RasterizerGX2::RasterizerGX2(Memory::MemorySystem& memory, Pica::PicaCore& pica,
                             VideoCore::CustomTexManager& custom_tex_manager,
                             VideoCore::RendererBase& renderer)
    : VideoCore::RasterizerAccelerated{memory, pica}, stream{g_stream_buffer_bytes},
      runtime{renderer, context, stream},
      res_cache{memory, custom_tex_manager, runtime, regs, renderer} {
    VideoCore::GpuThread::g_gpu_drain = [] { GX2DrawDone(); };
    if (SharedShaders::g_on) {
        // Now, not at the first CPU-shaded draw, which would wait for the compile thread
        GX2VertexShader* vertex;
        const std::string& source = Vertex::CpuPassThroughGlsl();
        SharedShaders::GetVertex(source, SharedShaders::Key(source), false, &vertex);
    }

    lut_lf.Create(LF_TEXELS, GX2_SURFACE_FORMAT_FLOAT_R32_G32, 8);
    lut_rg.Create(RG_TEXELS, GX2_SURFACE_FORMAT_FLOAT_R32_G32, 8);
    lut_rgba.Create(RGBA_TEXELS, GX2_SURFACE_FORMAT_FLOAT_R32_G32_B32_A32, 16);
    for (u32 s = 0; s < LutRing::Slots; s++) { // I5 gx2_lutring (made always: no state to rebuild)
        ring_lf.slot[s].Create(LF_TEXELS, GX2_SURFACE_FORMAT_FLOAT_R32_G32, 8);
        ring_rg.slot[s].Create(RG_TEXELS, GX2_SURFACE_FORMAT_FLOAT_R32_G32, 8);
        ring_rgba.slot[s].Create(RGBA_TEXELS, GX2_SURFACE_FORMAT_FLOAT_R32_G32_B32_A32, 16);
    }
    GX2InitSampler(&lut_sampler, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);

    // The LUTs sit at fixed offsets, so the offset uniforms never change
    for (u32 i = 0; i < Pica::LightingRegs::NumLightingSampler; i++) {
        fs_data.lighting_lut_offset[i / 4][i % 4] = static_cast<int>(i * LUT_SIZE);
    }
    fs_data.fog_lut_offset = FOG_LUT_OFFSET;
    fs_data.proctex_noise_lut_offset = PROCTEX_NOISE_OFFSET;
    fs_data.proctex_color_map_offset = PROCTEX_COLOR_MAP_OFFSET;
    fs_data.proctex_alpha_map_offset = PROCTEX_ALPHA_MAP_OFFSET;
    fs_data.proctex_lut_offset = PROCTEX_LUT_OFFSET;
    fs_data.proctex_diff_lut_offset = PROCTEX_DIFF_LUT_OFFSET;
    fs_data_dirty = true;
    pica.lighting.lut_dirty = pica.lighting.LutAllDirty;
    pica.fog.lut_dirty = true;
    pica.proctex.table_dirty = pica.proctex.TableAllDirty;
}

RasterizerGX2::~RasterizerGX2() {
    runtime.WaitIdle();
    for (auto& [hash, pipeline] : pipelines) {
        pipeline.program.Release();
    }
    for (auto& [key, pipeline] : standin_pipelines) {
        pipeline.program.Release();
    }
    SharedShaders::LogStats();
    lut_lf.Release();
    for (u32 i = 0; i < lf_lru.size; i++)
        lf_tex[i].Release();
    lf_lru.Clear();
    lf_current = nullptr;
    lut_rg.Release();
    lut_rgba.Release();
    for (u32 s = 0; s < LutRing::Slots; s++) {
        ring_lf.slot[s].Release();
        ring_rg.slot[s].Release();
        ring_rgba.slot[s].Release();
    }
}

void RasterizerGX2::TickFrame() {
    if (GX2DL::g_on)
        GX2DL::TickFrame(); // I8: cut + DLIST line
    res_cache.TickFrame();
    if (WiiUMeas::g_on) {
        // Wii U GPU time per frame (big-bets Bet 0): top of pipe when the frame's first command
        // is reached, bottom of pipe when its last finishes; read 4 frames later (long done)
        static u64* gpu_ts = nullptr;
        static u32 n = 0;
        constexpr u32 Slots = 8;
        if (!gpu_ts) {
            gpu_ts = static_cast<u64*>(AllocGPU(sizeof(u64) * 2 * Slots, 256));
            std::memset(gpu_ts, 0, sizeof(u64) * 2 * Slots);
            DCFlushRange(gpu_ts, sizeof(u64) * 2 * Slots);
        }
        GX2SampleBottomGPUCycle(&gpu_ts[(n % Slots) * 2 + 1]);
        if (n >= 5) {
            DCInvalidateRange(gpu_ts, sizeof(u64) * 2 * Slots);
            const u64 start = gpu_ts[((n - 4) % Slots) * 2];
            const u64 end = gpu_ts[((n - 4) % Slots) * 2 + 1];
            const u64 prev_end = gpu_ts[((n - 5) % Slots) * 2 + 1];
            if (start && end > start && prev_end && end > prev_end) {
                const auto us = [](u64 a, u64 b) {
                    return static_cast<u64>(OSTicksToMicroseconds(GX2GPUTimeToCPUTime(b) -
                                                                  GX2GPUTimeToCPUTime(a)));
                };
                WiiUMeas::GpuFrame(us(start, end), us(prev_end, end));
            }
        }
        n++;
        GX2SampleTopGPUCycle(&gpu_ts[(n % Slots) * 2]);
    }
    static u64 frames = 0;
    static OSTime last = OSGetSystemTime();
    frames++;
    if (OSTicksToMilliseconds(OSGetSystemTime() - last) >= 2000) {
        LOG_INFO(Render, "GX2DBG {} swaps, {} draws so far", frames, debug_draws);
        LogCpuDraws(); // DRAWS (vertex/cpu/draw.cpp)
        SharedShaders::LogStats();
        last = OSGetSystemTime();
    }
}




bool g_tex_memo = false;
bool g_proj2d = true;
bool g_cubemap = true;
bool g_vs_memo = false;
bool g_fetch_memo = false;

void RasterizerGX2::SyncTextureUnits() {
    using TextureType = Pica::TexturingRegs::TextureConfig::TextureType;
    const u32* tex_regs = &regs.reg_array[0x80];
    if (g_tex_memo && tex_memo_gen == VideoCore::g_cache_gen &&
        std::memcmp(tex_memo_regs.data(), tex_regs, sizeof(tex_memo_regs)) == 0) {
        return;
    }

    // Copies, not references: later cache lookups may move surfaces around
    const auto& null_surface = res_cache.GetSurface(VideoCore::NULL_SURFACE_ID);
    const auto pica_textures = regs.texturing.GetTextures();
    for (u32 i = 0; i < pica_textures.size(); ++i) {
        const auto& texture = pica_textures[i];
        bound_textures[i] = null_surface.Texture();
        bound_samplers[i] = lut_sampler;
        if (!texture.enabled) {
            continue;
        }
        if (GX2::BindsCubeTexture(i, texture.config.type == TextureType::TextureCube, g_cubemap)) {
            using CubeFace = Pica::TexturingRegs::CubeFace;
            const VideoCore::TextureCubeConfig config = {
                .px = regs.texturing.GetCubePhysicalAddress(CubeFace::PositiveX),
                .nx = regs.texturing.GetCubePhysicalAddress(CubeFace::NegativeX),
                .py = regs.texturing.GetCubePhysicalAddress(CubeFace::PositiveY),
                .ny = regs.texturing.GetCubePhysicalAddress(CubeFace::NegativeY),
                .pz = regs.texturing.GetCubePhysicalAddress(CubeFace::PositiveZ),
                .nz = regs.texturing.GetCubePhysicalAddress(CubeFace::NegativeZ),
                .width = texture.config.width,
                .levels = texture.config.lod.max_level + 1,
                .format = texture.format,
            };
            bound_samplers[i] = res_cache.GetSampler(texture.config).Handle();
            bound_textures[i] = res_cache.GetTextureCube(config).Texture();
            continue;
        }
        // Projection2D is a plain 2D texture (the fragment shader divides by texcoord0_w), as in
        // the GL backend: Pokemon OR's intro projects its sunlight pattern this way, and a null
        // texture there turned the foliage, ground and pond black
        if (i == 0 && texture.config.type != TextureType::Texture2D &&
            (texture.config.type != TextureType::Projection2D || !g_proj2d)) {
            static bool warned = false;
            if (!warned) {
                LOG_WARNING(Render, "GX2: texture type {} is not implemented",
                            texture.config.type.Value());
                warned = true;
            }
            continue;
        }
        bound_samplers[i] = res_cache.GetSampler(texture.config).Handle();
        bound_textures[i] = res_cache.GetTextureSurface(texture).Texture();
    }
    if (g_tex_memo) {
        tex_memo_gen = VideoCore::g_cache_gen;
        std::memcpy(tex_memo_regs.data(), tex_regs, sizeof(tex_memo_regs));
    }
}



void RasterizerGX2::ApplyDrawState(const Framebuffer& framebuffer) {
    const auto& output_merger = regs.framebuffer.output_merger;
    const auto& fb_regs = regs.framebuffer.framebuffer;

    // Culling. The vertex shader flips y once more than the GL backend does (GX2 puts NDC y = +1
    // at the first memory row), which reverses the winding.
    const auto cull_mode = regs.rasterizer.cull_mode.Value();
    const bool cull = cull_mode != Pica::RasterizerRegs::CullMode::KeepAll &&
                      cull_mode != Pica::RasterizerRegs::CullMode::KeepAll2;
    const bool keep_clockwise = cull_mode == Pica::RasterizerRegs::CullMode::KeepClockWise;
    const bool flipped = fb_regs.IsFlipped();
    const u32 cull_args[3] = {keep_clockwise, cull && flipped, cull && !flipped};
    if (!arg_cache.Same(SCull, cull_args, sizeof(cull_args)))
        GX2SetCullOnlyControl(keep_clockwise ? GX2_FRONT_FACE_CCW : GX2_FRONT_FACE_CW,
                              cull && flipped, cull && !flipped);
    if (DebugMask() & 1) {
        GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
    }

    // Blending, or a logic op when blending is off
    const bool blend = output_merger.alphablend_enable == 1;
    if (blend) {
        const auto& blending = output_merger.alpha_blending;
        if (!arg_cache.Same(SBlend, &blending, sizeof(blending)))
        GX2SetBlendControl(GX2_RENDER_TARGET_0, BlendFunc(blending.factor_source_rgb),
                           BlendFunc(blending.factor_dest_rgb),
                           BlendEquation(blending.blend_equation_rgb), TRUE,
                           BlendFunc(blending.factor_source_a), BlendFunc(blending.factor_dest_a),
                           BlendEquation(blending.blend_equation_a));
        const u32 color = output_merger.blend_const.raw;
        if (!arg_cache.Same(SBlendConst, &color, sizeof(color)))
        GX2SetBlendConstantColor((color & 0xFF) / 255.0f, ((color >> 8) & 0xFF) / 255.0f,
                                 ((color >> 16) & 0xFF) / 255.0f, (color >> 24) / 255.0f);
    }
    const u32 colorctl_args[2] = {blend, blend ? 0u : static_cast<u32>(output_merger.logic_op.Value())};
    if (!arg_cache.Same(SColorCtl, colorctl_args, sizeof(colorctl_args)))
        GX2SetColorControl(blend ? GX2_LOGIC_OP_COPY : LogicOp(output_merger.logic_op),
                           blend ? 1 : 0, FALSE, TRUE);

    u32 mask = 0;
    if (fb_regs.allow_color_write != 0) {
        mask = (output_merger.red_enable ? 1 : 0) | (output_merger.green_enable ? 2 : 0) |
               (output_merger.blue_enable ? 4 : 0) | (output_merger.alpha_enable ? 8 : 0);
    }
    if (!arg_cache.Same(SMask, &mask, sizeof(mask)))
        SetChannelMask(static_cast<GX2ChannelMask>(mask));

    // Depth and stencil
    const bool has_depth = framebuffer.Depth() != nullptr;
    const bool depth_test =
        has_depth && (output_merger.depth_test_enable == 1 || output_merger.depth_write_enable == 1);
    GX2CompareFunction depth_func = output_merger.depth_test_enable == 1
                                        ? CompareFunc(output_merger.depth_test_func)
                                        : GX2_COMPARE_FUNC_ALWAYS;
    if (DebugMask() & 64) {
        depth_func = GX2_COMPARE_FUNC_LESS;
    }
    const bool depth_write =
        has_depth && fb_regs.allow_depth_stencil_write != 0 && output_merger.depth_write_enable;
    const auto& stencil = output_merger.stencil_test;
    const bool stencil_test = has_depth && stencil.enable &&
                              fb_regs.depth_format == FramebufferRegs::DepthFormat::D24S8;
    const GX2CompareFunction stencil_func = CompareFunc(stencil.func);
    const GX2StencilFunction pass = StencilOp(stencil.action_depth_pass);
    const GX2StencilFunction depth_fail = StencilOp(stencil.action_depth_fail);
    const GX2StencilFunction fail = StencilOp(stencil.action_stencil_fail);
    const u32 ds_args[8] = {depth_test, depth_write, depth_func, stencil_test, stencil_func, pass,
                            depth_fail, fail};
    if (!arg_cache.Same(SDepthStencil, ds_args, sizeof(ds_args)))
    GX2SetDepthStencilControl(depth_test, depth_write, depth_func, stencil_test, FALSE,
                              stencil_func, pass, depth_fail, fail, stencil_func, pass,
                              depth_fail, fail);
    const u8 write_mask =
        fb_regs.allow_depth_stencil_write != 0 ? static_cast<u8>(stencil.write_mask) : 0;
    const u32 sm_args[3] = {stencil.input_mask, write_mask, stencil.reference_value};
    if (!arg_cache.Same(SStencilMask, sm_args, sizeof(sm_args)))
    GX2SetStencilMask(stencil.input_mask, write_mask, stencil.reference_value, stencil.input_mask,
                      write_mask, stencil.reference_value);
    if (DebugMask() & 2) {
        GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
    }
}

void RasterizerGX2::UploadUniforms(const Pipeline& pipeline) {
    // Uniform blocks are small, so upload both every draw: the stream buffer keeps each draw's copy
    // alive until the GPU has used it. GX2 reads them as little-endian words.
    auto vs_uniforms = vs_data;
    vs_uniforms.flip_viewport = vs_uniforms.flip_viewport ? 0 : 1;
    // Unchanged data rebinds the previous copy (CachedBlock)
    if (pipeline.vs_block >= 0) {
        u8* block = (UniformFlags() && !vs_data_dirty) || g_exp_funiskip ? vs_block_cache.Reuse(stream) : nullptr;
        if (!block) {
            block = vs_block_cache.Get(stream, &vs_uniforms, sizeof(vs_uniforms),
                                       GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
        }
        GX2SetVertexUniformBlock(pipeline.vs_block, sizeof(vs_uniforms), block);
    }
    if (pipeline.fs_block >= 0) {
        u8* block = (UniformFlags() && !fs_data_dirty) || g_exp_funiskip ? fs_block_cache.Reuse(stream) : nullptr;
        if (!block) {
            block = fs_block_cache.Get(stream, &fs_data, sizeof(fs_data),
                                       GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
        }
        GX2SetPixelUniformBlock(pipeline.fs_block, sizeof(fs_data), block);
    }
    if (pipeline.standin_block >= 0) [[unlikely]] {
        alignas(16) u32 words[Standin::kBlockWords];
        Standin::Fill(*standin_config, &fs_data, words);
        u8* block = standin_block_cache.Get(stream, words, sizeof(words),
                                            GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
        GX2SetPixelUniformBlock(pipeline.standin_block, sizeof(words), block);
    }
    vs_data_dirty = false;
    fs_data_dirty = false;
}

const RasterizerGX2::Pipeline* RasterizerGX2::BeginDraw(const Vertex::GpuProgram* hw) {
#define CRUMB(what)                                                                                \
    if (debug_draws <= 40 && !hw) {                                                                \
        LOG_INFO(Render, "CRUMB draw {} {}", debug_draws, what);                                   \
    }
    CloseVertexChunk(); // nothing else may allocate from the stream while a chunk is open
    SyncDrawUniforms();
    if (DropShadowDraw()) {
        return nullptr;
    }
    const DrawTargets targets = UsedTargets();
    // Everything that can make the cache upload, copy or blit happens before our state is set
    const auto fb_helper = [&] {
        WiiUPerf::Scope fb_scope(WiiUPerf::Sub::Gx2Fb);
        FbProf::Scope fb_prof(FbProf::Op::Fb); // fbprof (diag): the gx2_fb bucket by operation
        return res_cache.GetFramebufferSurfaces(targets.color, targets.depth);
    }();
    CRUMB("fb done");
    const Framebuffer* framebuffer = fb_helper.Framebuffer();
    if (!framebuffer->Color()) {
        return nullptr;
    }
    {
        WiiUPerf::Scope tex_scope(WiiUPerf::Sub::Gx2Tex);
        FbProf::Scope tex_prof(FbProf::Op::Tex);
        SyncTextureUnits();
    }
    CRUMB("textures done");
    if (Standin::g_rt_wait || Standin::g_log) [[unlikely]]
        NoteTargets(targets);
    const Pipeline* pipeline = [&] {
        WiiUPerf::Scope pipe_scope(WiiUPerf::Sub::Gx2Pipe);
        return GetPipeline(hw);
    }();
    CRUMB("pipeline done");
    if (Standin::g_log && (!pipeline || pipeline->standin_block >= 0)) [[unlikely]]
        LogStandinDraw(pipeline);
    if (!pipeline || DroppedByDebugKeys(*pipeline)) {
        return nullptr;
    }
    if (g_drawlog_last) [[unlikely]]
        LogDrawLine(*pipeline, hw != nullptr, targets.depth);
    NoteDrawState(pipeline, framebuffer->Color()); // meas=1
    SyncLutsForDraw();
    CRUMB("luts done");
#undef CRUMB
    SetScissorUniforms(fb_helper, hw != nullptr);
    if ((DebugMask() & 128) && framebuffer->Depth()) {
        GX2DepthBuffer depth = *framebuffer->Depth();
        GX2ClearDepthStencilEx(&depth, 0.0f, 0, GX2_CLEAR_FLAGS_BOTH);
    }
    WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
    BindTargets(fb_helper, *pipeline);
    ApplyDrawState(*framebuffer);
    pipeline->program.Bind();
    BindPipelineTextures(*pipeline);
    UploadUniforms(*pipeline);
    AfterBind(*pipeline, *framebuffer, hw != nullptr);
    FbProf::NoteDraw();
    return pipeline;
}

inline bool RasterizerGX2::DropShadowDraw() {
    if (!regs.framebuffer.IsShadowRendering()) {
        return false;
    }
    static bool warned = false;
    if (!warned) {
        LOG_WARNING(Render, "GX2: shadow rendering is not implemented");
        warned = true;
    }
    return true;
}

inline void RasterizerGX2::NoteDrawState(const Pipeline* pipeline, const void* color) {
    // meas=1: how often consecutive draws change pipeline or colour target
    static const Pipeline* last_pipeline = nullptr;
    static const void* last_color = nullptr;
    WiiUMeas::DrawState(pipeline != last_pipeline, color != last_color);
    last_pipeline = pipeline;
    last_color = color;
}

inline void RasterizerGX2::AfterBind(const Pipeline& pipeline, const Framebuffer& framebuffer, bool hw) {
    if (g_rt_flush) {
        // Render to texture: write back a sampled surface's CB cache lines before the fetch
        for (u32 i = 0; i < 3; i++)
            if (pipeline.textures[i] >= 0)
                FlushIfRendered(bound_textures[i]);
        const GX2ColorBuffer* color = framebuffer.Color();
        NoteRendered(color->surface.image, color->surface.imageSize);
    }
    if (pipeline.standin_block >= 0) [[unlikely]] {
        SharedShaders::g_stats.standin++;
        SharedShaders::g_stats.standin_cpu += !hw;
    }
}


inline RasterizerGX2::DrawTargets RasterizerGX2::UsedTargets() const {
    const auto& output_merger = regs.framebuffer.output_merger;
    const auto& fb_regs = regs.framebuffer.framebuffer;
    const bool has_stencil = regs.framebuffer.HasStencil();
    DrawTargets targets;
    targets.color = fb_regs.GetColorBufferPhysicalAddress() != 0;
    targets.depth = fb_regs.GetDepthBufferPhysicalAddress() != 0 &&
                    (output_merger.depth_test_enable != 0 || output_merger.depth_write_enable != 0 ||
                     (has_stencil && output_merger.stencil_test.enable));
    return targets;
}

inline void RasterizerGX2::NoteTargets(DrawTargets targets) {
    const auto& fb_regs = regs.framebuffer.framebuffer;
    draw_color = targets.color ? fb_regs.GetColorBufferPhysicalAddress() : 0;
    draw_depth = targets.depth ? fb_regs.GetDepthBufferPhysicalAddress() : 0;
    NoteSampled();
}

inline bool RasterizerGX2::DroppedByDebugKeys(const Pipeline& pipeline) const {
    if (!g_skip_pipes.empty()) [[unlikely]] {
        // skippipe=<hex hash>,...: draws with these pipelines are dropped (debug)
        for (const u64 h : g_skip_pipes)
            if (h == pipeline.hash)
                return true;
    }
    if (!g_skip_tex.empty()) [[unlikely]] {
        // skiptex=<hex address>,...: draws sampling one of these textures are dropped (debug)
        const auto pica_textures = regs.texturing.GetTextures();
        for (const auto& t : pica_textures)
            if (t.enabled)
                for (const u64 a : g_skip_tex)
                    if (a == t.config.GetPhysicalAddress())
                        return true;
    }
    return false;
}

inline void RasterizerGX2::SyncLutsForDraw() {
    // Black-models A/B (console only bug): 0x400000 waits for the GPU before every draw,
    // 0x800000 re-uploads every LUT before every draw, 0x1000000 flushes the whole stream buffer
    if (DebugMask() & 0x400000) {
        runtime.MarkBusy();
        runtime.WaitIdle();
    }
    if (DebugMask() & 0x800000) {
        pica.lighting.lut_dirty = pica.lighting.LutAllDirty;
        pica.fog.lut_dirty = true;
        pica.proctex.table_dirty = pica.proctex.TableAllDirty;
        runtime.MarkBusy();
    }
    {
        WiiUPerf::Scope lut_scope(WiiUPerf::Sub::Gx2VtxLut);
        SyncAndUploadLUTs();
    }
    if (DebugMask() & 0x1000000) {
        stream.FlushAll();
    }
}

inline void RasterizerGX2::SetScissorUniforms(const FbHelper& fb_helper, bool hw) {
    const auto [scissor_x1, scissor_y2, scissor_x2, scissor_y1] = fb_helper.Scissor();
    if (scissor_log)
        LogScissor(fb_helper);
    if (VideoCore::WipeLogActive())
        LogWipe(fb_helper, hw);
    if (fs_data.scissor_x1 != scissor_x1 || fs_data.scissor_x2 != scissor_x2 ||
        fs_data.scissor_y1 != scissor_y1 || fs_data.scissor_y2 != scissor_y2)
        fs_data_dirty = true; // (uniflags: the scissor isn't in the PICA dirty tracking)
    fs_data.scissor_x1 = scissor_x1;
    fs_data.scissor_x2 = scissor_x2;
    fs_data.scissor_y1 = scissor_y1;
    fs_data.scissor_y2 = scissor_y2;
}

inline void RasterizerGX2::BindTargets(const FbHelper& fb_helper, const Pipeline& pipeline) {
    const Framebuffer* framebuffer = fb_helper.Framebuffer();
    context.MakeCurrent();
    if (GX2DL::g_on) {
        // I8 gx2_displaylists: this draw's commands go into the open display list (opened here, or
        // the SQ packet first where the texture set / VS / PS changed; diag/displaylist.h)
        GX2DL::DrawKey key;
        for (u32 i = 0; i < 3; i++) {
            key.w[i] = pipeline.textures[i] >= 0
                           ? reinterpret_cast<uintptr_t>(bound_textures[i].surface.image)
                           : 0;
            key.w[3 + i] =
                pipeline.luts[i] >= 0 ? reinterpret_cast<uintptr_t>(LutBound(i)->surface.image) : 0;
        }
        key.w[6] = reinterpret_cast<uintptr_t>(pipeline.program.vertex);
        key.w[7] = reinterpret_cast<uintptr_t>(pipeline.program.pixel);
        GX2DL::BeforeDraw(key);
    }
    if (!arg_cache.Same(SColor, framebuffer->Color(), sizeof(GX2ColorBuffer)))
        GX2SetColorBuffer(framebuffer->Color(), GX2_RENDER_TARGET_0);
    if (framebuffer->Depth() && !arg_cache.Same(SDepth, framebuffer->Depth(), sizeof(GX2DepthBuffer))) {
        GX2SetDepthBuffer(framebuffer->Depth());
    }
    const auto viewport = fb_helper.Viewport();
    // Pixel-center test: 0x20000 moves the viewport by -0.5 px, 0x40000 by +0.5 px (GL puts pixel
    // centers at .5; if GX2 samples at integer positions the 3DS shaders come out half a texel off)
    const float center = (DebugMask() & 0x20000) ? -0.5f : (DebugMask() & 0x40000) ? 0.5f : 0.0f;
    const float vp_args[5] = {static_cast<float>(viewport.x), static_cast<float>(viewport.y),
                              static_cast<float>(viewport.width), static_cast<float>(viewport.height), center};
    if (!arg_cache.Same(SViewport, vp_args, sizeof(vp_args)))
        GX2SetViewport(static_cast<float>(viewport.x) + center, static_cast<float>(viewport.y) + center,
                       static_cast<float>(viewport.width), static_cast<float>(viewport.height), 0.0f,
                       1.0f);
    const auto draw_rect = fb_helper.DrawRect();
    const u32 sc_args[4] = {draw_rect.left, draw_rect.bottom, draw_rect.GetWidth(), draw_rect.GetHeight()};
    if (arg_cache.Same(SScissor, sc_args, sizeof(sc_args)))
        ;
    else if (tiny_scissor)
        GX2SetScissor(draw_rect.left, draw_rect.bottom, 1, 1); // gpuscissor=1: no pixel work
    else
        GX2SetScissor(draw_rect.left, draw_rect.bottom, draw_rect.GetWidth(), draw_rect.GetHeight());
}

inline void RasterizerGX2::BindPipelineTextures(const Pipeline& pipeline) {
    for (u32 i = 0; i < 3; i++) {
        if (pipeline.textures[i] >= 0) {
            const u32 loc = pipeline.textures[i] & 15;
            if (!arg_cache.Same(STex + loc, &bound_textures[i], sizeof(GX2Texture)))
                GX2SetPixelTexture(&bound_textures[i], pipeline.textures[i]);
            if (!arg_cache.Same(SSampler + loc, &bound_samplers[i], sizeof(GX2Sampler)))
                GX2SetPixelSampler(&bound_samplers[i], pipeline.textures[i]);
        }
    }
    const std::array<const GX2Texture*, 3> luts{LutBound(0), LutBound(1), LutBound(2)};
    for (u32 i = 0; i < 3; i++) {
        if (pipeline.luts[i] >= 0) {
            const u32 loc = pipeline.luts[i] & 15;
            if (!arg_cache.Same(STex + loc, luts[i], sizeof(GX2Texture)))
                GX2SetPixelTexture(luts[i], pipeline.luts[i]);
            if (!arg_cache.Same(SSampler + loc, &lut_sampler, sizeof(GX2Sampler)))
                GX2SetPixelSampler(&lut_sampler, pipeline.luts[i]);
        }
    }
}

// gx2_standin_rt / gx2_standin_log: the texture addresses this draw samples
void RasterizerGX2::NoteSampled() {
    const auto textures = regs.texturing.GetTextures();
    for (u32 i = 0; i < textures.size(); i++) {
        if (!textures[i].enabled)
            continue;
        const u32 addr = textures[i].config.GetPhysicalAddress();
        if (Standin::g_rt_wait && addr != last_sampled[i])
            sampled_addrs.insert(addr);
        last_sampled[i] = addr;
        if (Standin::g_log && standin_lines < 4000) {
            // once per write: the entry goes when it is reported
            if (const auto it = standin_written.find(addr); it != standin_written.end()) {
                standin_lines++;
                LOG_INFO(Render, "STREAD vb {} unit {} tex {:08x} f{} {}x{}: a stand-in / skipped draw wrote it at vb {}",
                         VideoCore::XferVblank(), i, addr, static_cast<u32>(textures[i].format),
                         textures[i].config.width.Value(), textures[i].config.height.Value(), it->second);
                standin_written.erase(it);
            }
        }
    }
}

bool RasterizerGX2::TargetSampled() const {
    return (draw_color && sampled_addrs.contains(draw_color)) ||
           (draw_depth && sampled_addrs.contains(draw_depth));
}

void RasterizerGX2::LogStandinDraw(const Pipeline* pipeline) {
    const u32 vb = VideoCore::XferVblank();
    if (draw_color)
        standin_written[draw_color] = vb;
    if (draw_depth)
        standin_written[draw_depth] = vb;
    if (standin_lines >= 4000)
        return;
    standin_lines++;
    const auto& om = regs.framebuffer.output_merger;
    LOG_INFO(Render, "STLOG vb {} {} pipe {:016x} color {:08x}/f{} depth {:08x} zwrite {} mask {:x} blend {} atest {}",
             vb, pipeline ? "standin" : pending == Pending::NotCovered ? "skip-notcovered"
                                        : pending == Pending::Vertex   ? "skip-vs"
                                        : pending == Pending::Pixel    ? "skip-ps"
                                                                       : "skip-other",
             pipeline ? pipeline->hash : 0, draw_color,
             static_cast<u32>(regs.framebuffer.framebuffer.color_format.Value()), draw_depth,
             static_cast<u32>(om.depth_write_enable.Value()), (om.depth_color_mask >> 8) & 0xf,
             static_cast<u32>(om.alphablend_enable.Value()), static_cast<u32>(om.alpha_test.enable.Value()));
}

void RasterizerGX2::CountSkipped(Pending why) {
    auto& stats = SharedShaders::g_stats;
    stats.skipped_vs += why == Pending::Vertex;
    stats.skipped_ps += why == Pending::Pixel || why == Pending::NotCovered;
    stats.skipped_config += why == Pending::NotCovered;
}




void SetStateCache(bool on) {
    state_cache = on;
}

void SetScissorLog(bool on) {
    scissor_log = on;
}

void SetTinyScissor(bool on) {
    tiny_scissor = on;
}

bool zero_lines = true;
bool hw_debug_sync = false;
bool hw_debug_invalidate = false;
bool z_clip = true;

void SetZeroLines(bool on) {
    zero_lines = on;
    LOG_INFO(Render, "GX2 stream line zeroing {}", on ? "on" : "off");
}

bool stream_zero = false;
void SetStreamZero(bool on) {
    stream_zero = on;
}

void SetHwDebug(bool sync, bool invalidate, bool zclip) {
    hw_debug_sync = sync;
    hw_debug_invalidate = invalidate;
    z_clip = zclip;
    LOG_INFO(Render, "GX2 hw draw debug: sync {} invalidate {} zclip {}", sync, invalidate, zclip);
}

void RasterizerGX2::FlushAll() {
    if (DebugMask() & 65536) {
        return;
    }
    res_cache.FlushAll();
}

void RasterizerGX2::FlushRegion(PAddr addr, u32 size) {
    std::optional<WiiUPerf::Scope> sync_scope; // gpusplit (gd2 D14): surface sync
    if (WiiUPerf::g_gpu_split) [[unlikely]]
        sync_scope.emplace(WiiUPerf::Sub::Gx2Sync);
    if (DebugMask() & 65536) {
        return;
    }
    res_cache.FlushRegion(addr, size);
}

void RasterizerGX2::InvalidateRegion(PAddr addr, u32 size) {
    std::optional<WiiUPerf::Scope> sync_scope; // gpusplit (gd2 D14): surface sync
    if (WiiUPerf::g_gpu_split) [[unlikely]]
        sync_scope.emplace(WiiUPerf::Sub::Gx2Sync);
    res_cache.InvalidateRegion(addr, size);
}

void RasterizerGX2::FlushAndInvalidateRegion(PAddr addr, u32 size) {
    std::optional<WiiUPerf::Scope> sync_scope; // gpusplit (gd2 D14): surface sync
    if (WiiUPerf::g_gpu_split) [[unlikely]]
        sync_scope.emplace(WiiUPerf::Sub::Gx2Sync);
    if (!(DebugMask() & 65536)) {
        res_cache.FlushRegion(addr, size);
    }
    res_cache.InvalidateRegion(addr, size);
}

void RasterizerGX2::ClearAll(bool flush) {
    res_cache.ClearAll(flush);
}

} // namespace GX2
