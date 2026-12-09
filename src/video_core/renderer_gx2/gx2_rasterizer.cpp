// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <bit>
#include <cstdio>
#include <cstring>
#include <new>
#include <sys/stat.h>
#include <coreinit/time.h>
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
#include "video_core/renderer_gx2/gx2_async_compile.h"
#include "video_core/wiiu_meas.h"
#include "video_core/renderer_gx2/gx2_lut.h"
#include "video_core/renderer_gx2/gx2_rasterizer.h"
#include "video_core/shader/generator/glsl_fs_shader_gen.h"
#include "video_core/shader/generator/glsl_shader_gen.h"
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
    : VideoCore::RasterizerAccelerated{memory, pica}, stream{STREAM_BUFFER_SIZE},
      runtime{renderer, context, stream},
      res_cache{memory, custom_tex_manager, runtime, regs, renderer} {
    vertex_source = std::string{GLSL_PREAMBLE} +
                    Pica::Shader::Generator::GLSL::GenerateTrivialVertexShader(false, false);

    lut_lf.Create(LF_TEXELS, GX2_SURFACE_FORMAT_FLOAT_R32_G32, 8);
    lut_rg.Create(RG_TEXELS, GX2_SURFACE_FORMAT_FLOAT_R32_G32, 8);
    lut_rgba.Create(RGBA_TEXELS, GX2_SURFACE_FORMAT_FLOAT_R32_G32_B32_A32, 16);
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
    lut_lf.Release();
    for (auto& entry : lf_cache)
        entry.tex.Release();
    lf_cache.clear();
    lut_rg.Release();
    lut_rgba.Release();
}

// Sizing: which draws could run their vertex shader on GX2.
// Without geometry shaders in CafeGLSL, lit draws (quaternion fix-up) and GS draws can't.
static u64 draws_unlit, draws_lit, draws_gs, verts_unlit, verts_lit, verts_gs;

void RasterizerGX2::TickFrame() {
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
        LOG_INFO(Render,
                 "DRAWS unlit={} ({} verts) lit={} ({} verts) gs={} ({} verts) since last line",
                 draws_unlit, verts_unlit, draws_lit, verts_lit, draws_gs, verts_gs);
        draws_unlit = draws_lit = draws_gs = verts_unlit = verts_lit = verts_gs = 0;
        last = OSGetSystemTime();
    }
}




bool g_tex_memo = false;
bool g_proj2d = false;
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
        if (!block)
            block = vs_block_cache.Get(stream, &vs_uniforms, sizeof(vs_uniforms),
                                       GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
        GX2SetVertexUniformBlock(pipeline.vs_block, sizeof(vs_uniforms), block);
    }
    if (pipeline.fs_block >= 0) {
        u8* block = (UniformFlags() && !fs_data_dirty) || g_exp_funiskip ? fs_block_cache.Reuse(stream) : nullptr;
        if (!block)
            block = fs_block_cache.Get(stream, &fs_data, sizeof(fs_data),
                                       GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
        GX2SetPixelUniformBlock(pipeline.fs_block, sizeof(fs_data), block);
    }
    vs_data_dirty = false;
    fs_data_dirty = false;
}

const RasterizerGX2::Pipeline* RasterizerGX2::BeginDraw(const HwVertexShader* hw) {
#define CRUMB(what)                                                                                \
    if (debug_draws <= 40 && !hw) {                                                                       \
        LOG_INFO(Render, "CRUMB draw {} {}", debug_draws, what);                                   \
    }
    CloseVertexChunk(); // nothing else may allocate from the stream while a chunk is open
    SyncDrawUniforms();

    const auto& output_merger = regs.framebuffer.output_merger;
    const auto& fb_regs = regs.framebuffer.framebuffer;
    const bool has_stencil = regs.framebuffer.HasStencil();
    if (regs.framebuffer.IsShadowRendering()) {
        static bool warned = false;
        if (!warned) {
            LOG_WARNING(Render, "GX2: shadow rendering is not implemented");
            warned = true;
        }
        return nullptr;
    }
    const bool using_color_fb = fb_regs.GetColorBufferPhysicalAddress() != 0;
    const bool using_depth_fb =
        fb_regs.GetDepthBufferPhysicalAddress() != 0 &&
        (output_merger.depth_test_enable != 0 || output_merger.depth_write_enable != 0 ||
         (has_stencil && output_merger.stencil_test.enable));

    // Everything that can make the cache upload, copy or blit happens before our state is set
    const auto fb_helper = [&] {
        WiiUPerf::Scope fb_scope(WiiUPerf::Sub::Gx2Fb);
        return res_cache.GetFramebufferSurfaces(using_color_fb, using_depth_fb);
    }();
    CRUMB("fb done");
    const Framebuffer* framebuffer = fb_helper.Framebuffer();
    if (!framebuffer->Color()) {
        return nullptr;
    }
    {
        WiiUPerf::Scope tex_scope(WiiUPerf::Sub::Gx2Tex);
        SyncTextureUnits();
    }
    CRUMB("textures done");
    const Pipeline* pipeline = [&] {
        WiiUPerf::Scope pipe_scope(WiiUPerf::Sub::Gx2Pipe);
        return GetPipeline(hw);
    }();
    CRUMB("pipeline done");
    if (!pipeline) {
        return nullptr;
    }
    if (!g_skip_pipes.empty()) [[unlikely]] {
        // skippipe=<hex hash>,...: draws with these pipelines are dropped (debug)
        for (const u64 h : g_skip_pipes)
            if (h == pipeline->hash)
                return nullptr;
    }
    if (!g_skip_tex.empty()) [[unlikely]] {
        // skiptex=<hex address>,...: draws sampling one of these textures are dropped (debug)
        const auto pica_textures = regs.texturing.GetTextures();
        for (const auto& t : pica_textures)
            if (t.enabled)
                for (const u64 a : g_skip_tex)
                    if (a == t.config.GetPhysicalAddress())
                        return nullptr;
    }
    if (g_drawlog_last) [[unlikely]] {
        // drawlog=<first vblank>,<last vblank>: one line per draw (Pokemon black-scene hunt)
        const u32 vb = VideoCore::XferVblank();
        if (vb >= g_drawlog_first && vb <= g_drawlog_last) {
            std::string tex;
            const auto pica_textures = regs.texturing.GetTextures();
            for (u32 i = 0; i < pica_textures.size(); i++) {
                const auto& t = pica_textures[i];
                if (!t.enabled)
                    continue;
                tex += fmt::format(" t{}={:08x}/f{}/ty{}/{}x{}", i, t.config.GetPhysicalAddress(),
                                   static_cast<u32>(t.format), static_cast<u32>(t.config.type.Value()),
                                   t.config.width.Value(), t.config.height.Value());
            }
            LOG_INFO(Render,
                     "DRAWLOG vb {} pipe {:016x} hw {} prog {:016x} color {:08x}/f{} depth {:08x}/f{} light {} "
                     "blend {} depthtest {}/{} write {}{}",
                     vb, pipeline->hash, hw != nullptr, pica.vs_setup.GetProgramCodeHash(), fb_regs.GetColorBufferPhysicalAddress(),
                     static_cast<u32>(fb_regs.color_format.Value()),
                     using_depth_fb ? fb_regs.GetDepthBufferPhysicalAddress() : 0,
                     static_cast<u32>(fb_regs.depth_format.Value()),
                     regs.lighting.disable ? 0 : 1, output_merger.alphablend_enable.Value(),
                     output_merger.depth_test_enable.Value(),
                     static_cast<u32>(output_merger.depth_test_func.Value()),
                     output_merger.depth_write_enable.Value(), tex);
            if (!regs.lighting.disable) {
                const auto& l0 = fs_data.light_src[0];
                const auto& r0 = regs.lighting.light[0];
                LOG_INFO(Render,
                         "DRAWLIGHT vb {} uni gamb {:.3f},{:.3f},{:.3f} l0 diff {:.3f},{:.3f},{:.3f} "
                         "amb {:.3f},{:.3f},{:.3f} pos {:.2f},{:.2f},{:.2f} | regs gamb {} l0 diff {} amb {} "
                         "num {} dirty {}",
                         vb, fs_data.lighting_global_ambient.x, fs_data.lighting_global_ambient.y,
                         fs_data.lighting_global_ambient.z, l0.diffuse.x, l0.diffuse.y,
                         l0.diffuse.z, l0.ambient.x, l0.ambient.y, l0.ambient.z, l0.position.x,
                         l0.position.y, l0.position.z, regs.lighting.global_ambient.r.Value(),
                         r0.diffuse.r.Value(), r0.ambient.r.Value(), regs.lighting.max_light_index.Value(),
                         fs_data_dirty);
            }
        }
    }
    {
        // meas=1: how often consecutive draws change pipeline or colour target
        static const Pipeline* last_pipeline = nullptr;
        static const void* last_color = nullptr;
        WiiUMeas::DrawState(pipeline != last_pipeline, framebuffer->Color() != last_color);
        last_pipeline = pipeline;
        last_color = framebuffer->Color();
    }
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
    CRUMB("luts done");

    const auto [scissor_x1, scissor_y2, scissor_x2, scissor_y1] = fb_helper.Scissor();
    if (scissor_log) {
        // Left strip (NSMB2 wipe): the PICA scissor mode and box (surface coordinates, tested
        // in the fragment shader against gl_FragCoord) and the hardware draw rect, on change
        static u32 last[9]{};
        static u64 scissor_draws = 0;
        scissor_draws++;
        const auto dr = fb_helper.DrawRect();
        const auto vp = fb_helper.Viewport();
        const u32 now[9] = {static_cast<u32>(regs.rasterizer.scissor_test.mode.Value()),
                            static_cast<u32>(scissor_x1), static_cast<u32>(scissor_y1),
                            static_cast<u32>(scissor_x2), static_cast<u32>(scissor_y2),
                            dr.left, dr.bottom, dr.right, dr.top};
        if (std::memcmp(now, last, sizeof(now)) != 0) {
            std::memcpy(last, now, sizeof(now));
            LOG_INFO(Render, "SCISSOR draw {} mode {} box x {}-{} y {}-{} drawrect x {}-{} y {}-{} viewport {},{} {}x{}",
                     scissor_draws, now[0], now[1], now[3], now[2], now[4], now[5], now[7],
                     now[6], now[8], vp.x, vp.y, vp.width, vp.height);
        }
    }
    if (VideoCore::WipeLogActive()) {
        // wipelog=1 (NSMB2 wipe strip): every draw's target, state, texture 0 and NDC bounds
        const auto dr = fb_helper.DrawRect();
        const auto vp = fb_helper.Viewport();
        const auto& om = regs.framebuffer.output_merger;
        const auto& fbr = regs.framebuffer.framebuffer;
        u32 cw = 0, ch = 0, ca = 0, dw = 0, dh = 0, da = 0;
        if (framebuffer->color_id) {
            const auto& s = res_cache.GetSurface(framebuffer->color_id);
            ca = s.addr, cw = s.width, ch = s.height;
        }
        if (framebuffer->depth_id) {
            const auto& s = res_cache.GetSurface(framebuffer->depth_id);
            da = s.addr, dw = s.width, dh = s.height;
        }
        float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, wmin = 1e9f;
        u32 nv = 0;
        const auto bound = [&](const HardwareVertex* v, std::size_t n) {
            for (std::size_t i = 0; i < n; i++, nv++) {
                const float w = v[i].position.w;
                wmin = std::min(wmin, w);
                if (w == 0.0f)
                    continue;
                x0 = std::min(x0, v[i].position.x / w), x1 = std::max(x1, v[i].position.x / w);
                y0 = std::min(y0, v[i].position.y / w), y1 = std::max(y1, v[i].position.y / w);
            }
        };
        for (const auto& c : vertex_chunks)
            bound(reinterpret_cast<const HardwareVertex*>(c.data), c.count);
        bound(vertex_batch.data(), vertex_batch.size());
        if (nv <= 6) {
            // Small draws (quads): every vertex, clip position and texcoord 0
            const auto dump = [&](const HardwareVertex* v, std::size_t n) {
                for (std::size_t i = 0; i < n; i++) {
                    LOG_INFO(Render, "WIPE3 pos {:.4f} {:.4f} {:.4f} {:.4f} tc0 {:.4f} {:.4f} col {:.3f} {:.3f}",
                             v[i].position.x, v[i].position.y, v[i].position.z, v[i].position.w,
                             v[i].tex_coord0.x, v[i].tex_coord0.y, v[i].color.x, v[i].color.w);
                }
            };
            for (const auto& c : vertex_chunks)
                dump(reinterpret_cast<const HardwareVertex*>(c.data), c.count);
            dump(vertex_batch.data(), vertex_batch.size());
        }
        const auto t0 = regs.texturing.GetTextures()[0];
        u32 blend_raw;
        std::memcpy(&blend_raw, &om.alpha_blending, sizeof(blend_raw));
        // Two lines: the console log cuts lines at ~256 characters
        LOG_INFO(Render,
                 "WIPE vb {} draw hw {} fb {:08x} {}x{} flip {} color {:08x} {}x{} depth {:08x} "
                 "{}x{} dr x {}-{} y {}-{} vp {},{} {}x{} sc {} {}-{} {}-{}",
                 VideoCore::XferVblank(), hw != nullptr, fbr.GetColorBufferPhysicalAddress(),
                 fbr.GetWidth(), fbr.GetHeight(), fbr.IsFlipped(), ca, cw, ch, da, dw, dh, dr.left,
                 dr.right, dr.bottom, dr.top, vp.x, vp.y, vp.width, vp.height,
                 static_cast<u32>(regs.rasterizer.scissor_test.mode.Value()), scissor_x1,
                 scissor_x2, scissor_y1, scissor_y2);
        LOG_INFO(Render,
                 "WIPE2 st {} f{} {:02x}/{:02x}/{:02x} op {:03x} z {} f{} w{} at {} f{} {:02x} "
                 "mask {:x} bl {} {:08x} t0 {} {:08x} {}x{} f{} wr {}/{} b {:08x} "
                 "v {} x {:.3f}..{:.3f} y {:.3f}..{:.3f} w {:.3f}",
                 static_cast<u32>(om.stencil_test.enable),
                 static_cast<u32>(om.stencil_test.func.Value()),
                 static_cast<u32>(om.stencil_test.reference_value),
                 static_cast<u32>(om.stencil_test.input_mask),
                 static_cast<u32>(om.stencil_test.write_mask), om.stencil_test.raw_op & 0xfff,
                 static_cast<u32>(om.depth_test_enable),
                 static_cast<u32>(om.depth_test_func.Value()),
                 static_cast<u32>(om.depth_write_enable), static_cast<u32>(om.alpha_test.enable),
                 static_cast<u32>(om.alpha_test.func.Value()),
                 static_cast<u32>(om.alpha_test.ref), (om.depth_color_mask >> 8) & 0xf,
                 static_cast<u32>(om.alphablend_enable), blend_raw, t0.enabled,
                 t0.config.GetPhysicalAddress(), static_cast<u32>(t0.config.width),
                 static_cast<u32>(t0.config.height), static_cast<u32>(t0.format),
                 static_cast<u32>(t0.config.wrap_s.Value()),
                 static_cast<u32>(t0.config.wrap_t.Value()), t0.config.border_color.raw, nv, x0,
                 x1, y0, y1, wmin);
    }
    if (fs_data.scissor_x1 != scissor_x1 || fs_data.scissor_x2 != scissor_x2 ||
        fs_data.scissor_y1 != scissor_y1 || fs_data.scissor_y2 != scissor_y2)
        fs_data_dirty = true; // (uniflags: the scissor isn't in the PICA dirty tracking)
    fs_data.scissor_x1 = scissor_x1;
    fs_data.scissor_x2 = scissor_x2;
    fs_data.scissor_y1 = scissor_y1;
    fs_data.scissor_y2 = scissor_y2;

    if ((DebugMask() & 128) && framebuffer->Depth()) {
        GX2DepthBuffer depth = *framebuffer->Depth();
        GX2ClearDepthStencilEx(&depth, 0.0f, 0, GX2_CLEAR_FLAGS_BOTH);
    }
    WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
    context.MakeCurrent();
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
    ApplyDrawState(*framebuffer);
    pipeline->program.Bind();
    for (u32 i = 0; i < 3; i++) {
        if (pipeline->textures[i] >= 0) {
            const u32 loc = pipeline->textures[i] & 15;
            if (!arg_cache.Same(STex + loc, &bound_textures[i], sizeof(GX2Texture)))
                GX2SetPixelTexture(&bound_textures[i], pipeline->textures[i]);
            if (!arg_cache.Same(SSampler + loc, &bound_samplers[i], sizeof(GX2Sampler)))
                GX2SetPixelSampler(&bound_samplers[i], pipeline->textures[i]);
        }
    }
    const std::array<const GX2Texture*, 3> luts{lf_current ? &lf_current->texture : &lut_lf.texture, &lut_rg.texture,
                                                &lut_rgba.texture};
    for (u32 i = 0; i < 3; i++) {
        if (pipeline->luts[i] >= 0) {
            const u32 loc = pipeline->luts[i] & 15;
            if (!arg_cache.Same(STex + loc, luts[i], sizeof(GX2Texture)))
                GX2SetPixelTexture(luts[i], pipeline->luts[i]);
            if (!arg_cache.Same(SSampler + loc, &lut_sampler, sizeof(GX2Sampler)))
                GX2SetPixelSampler(&lut_sampler, pipeline->luts[i]);
        }
    }
    UploadUniforms(*pipeline);
    if (g_rt_flush) {
        // Render to texture: write back a sampled surface's CB cache lines before the fetch
        for (u32 i = 0; i < 3; i++)
            if (pipeline->textures[i] >= 0)
                FlushIfRendered(bound_textures[i]);
        const GX2ColorBuffer* color = framebuffer->Color();
        NoteRendered(color->surface.image, color->surface.imageSize);
    }

    return pipeline;
}

namespace {
bool direct_vertices = true;

// As RasterizerAccelerated's (static there)
bool QuaternionsOpposite(Common::Vec4<Pica::f24> qa, Common::Vec4<Pica::f24> qb) {
    const Common::Vec4f a{qa.x.ToFloat32(), qa.y.ToFloat32(), qa.z.ToFloat32(), qa.w.ToFloat32()};
    const Common::Vec4f b{qb.x.ToFloat32(), qb.y.ToFloat32(), qb.z.ToFloat32(), qb.w.ToFloat32()};
    return Common::Dot(a, b) < 0.f;
}
} // namespace




void SetStateCache(bool on) {
    state_cache = on;
}

void SetScissorLog(bool on) {
    scissor_log = on;
}

void SetTinyScissor(bool on) {
    tiny_scissor = on;
}

void SetDirectVertices(bool on) {
    RasterizerGX2::SetDirectVertices(on);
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

void RasterizerGX2::SetDirectVertices(bool on) {
    direct_vertices = on;
    LOG_INFO(Render, "GX2 direct vertices {}", on ? "on" : "off");
}

// CPU-shaded triangles are built in place in the stream buffer: the vertex_batch vector plus the
// memcpy into the stream was ~14% of an MK7 vst frame on the console (p11). A draw beyond half the
// ring falls back to vertex_batch, so its first chunks can't be overwritten before it is drawn.
void RasterizerGX2::AddTriangle(const Pica::OutputVertex& v0, const Pica::OutputVertex& v1,
                                const Pica::OutputVertex& v2) {
    constexpr u32 vertex_size = sizeof(HardwareVertex);
    if (!direct_vertices || chunk_vertices * vertex_size > STREAM_BUFFER_SIZE / 2) {
        RasterizerAccelerated::AddTriangle(v0, v1, v2);
        return;
    }
    if (open_count + 3 > open_capacity) {
        CloseVertexChunk();
        u32 available = 0;
        open_chunk = stream.Reserve(64 * 3 * vertex_size, GX2_VERTEX_BUFFER_ALIGNMENT, &available);
        open_capacity = available / vertex_size / 3 * 3;
        open_count = 0;
    }
    auto* out = reinterpret_cast<HardwareVertex*>(open_chunk) + open_count;
    ZeroLines(out, 3 * vertex_size);
    new (out) HardwareVertex(v0, false);
    new (out + 1) HardwareVertex(v1, QuaternionsOpposite(v0.quat, v1.quat));
    new (out + 2) HardwareVertex(v2, QuaternionsOpposite(v0.quat, v2.quat));
    open_count += 3;
    chunk_vertices += 3;
}

void RasterizerGX2::CloseVertexChunk() {
    if (!open_chunk) {
        return;
    }
    const u32 size = open_count * static_cast<u32>(sizeof(HardwareVertex));
    stream.Finish(open_chunk, size);
    if (open_count) {
        StreamBuffer::Commit(open_chunk, size, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
        vertex_chunks.push_back({open_chunk, open_count});
    }
    open_chunk = nullptr;
    open_count = open_capacity = 0;
}

void RasterizerGX2::DrawTriangles() {
    CloseVertexChunk();
    const std::size_t total = chunk_vertices + vertex_batch.size();
    if (total == 0) {
        return;
    }
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Gx2Submit);
    debug_draws++;
    if (regs.pipeline.use_gs != Pica::PipelineRegs::UseGS::No) {
        draws_gs++;
        verts_gs += total;
    } else if (!regs.lighting.disable) {
        draws_lit++;
        verts_lit += total;
    } else {
        draws_unlit++;
        verts_unlit += total;
    }
    SCOPE_EXIT({
        vertex_batch.clear();
        vertex_chunks.clear();
        chunk_vertices = 0;
    });
    const Pipeline* pipeline = BeginDraw(nullptr);
    if (!pipeline) {
        return;
    }
    WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
    for (const auto& chunk : vertex_chunks) {
        GX2SetAttribBuffer(0, chunk.count * static_cast<u32>(sizeof(HardwareVertex)),
                           sizeof(HardwareVertex), chunk.data);
        GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, chunk.count, 0, 1);
    }
    constexpr std::size_t max_vertices =
        3 * (STREAM_BUFFER_SIZE / 4 / (3 * sizeof(HardwareVertex)));
    for (std::size_t base = 0; base < vertex_batch.size(); base += max_vertices) {
        const std::size_t count = std::min(max_vertices, vertex_batch.size() - base);
        const u32 size = static_cast<u32>(count * sizeof(HardwareVertex));
        u8* vertices = stream.Allocate(size, GX2_VERTEX_BUFFER_ALIGNMENT);
        std::memcpy(vertices, vertex_batch.data() + base, size);
        StreamBuffer::Commit(vertices, size, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
        GX2SetAttribBuffer(0, size, sizeof(HardwareVertex), vertices);
        GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, static_cast<u32>(count), 0, 1);
    }
    runtime.MarkBusy();
}

void RasterizerGX2::FlushAll() {
    if (DebugMask() & 65536) {
        return;
    }
    res_cache.FlushAll();
}

bool RasterizerGX2::AccelerateDisplay(const Pica::FramebufferConfig& config, PAddr addr,
                                      u32 pixel_stride, const GX2Texture** texture,
                                      Common::Rectangle<u32>* rect) {
    if (addr == 0) {
        return false;
    }
    VideoCore::SurfaceParams params;
    params.addr = addr;
    params.width = std::min(config.width.Value(), pixel_stride);
    params.height = config.height;
    params.stride = pixel_stride;
    params.is_tiled = false;
    params.pixel_format = VideoCore::PixelFormatFromGPUPixelFormat(config.color_format);
    params.UpdateParams();
    const auto [surface_id, sub_rect] =
        res_cache.GetSurfaceSubRect(params, VideoCore::ScaleMatch::Ignore, true);
    if (!surface_id) {
        return false;
    }
    const Surface& surface = res_cache.GetSurface(surface_id);
    const GX2Texture& tex = surface.Texture();
    // Boot screens can configure odd framebuffers (MK7: 180-pixel RGBA8 rows of a 240-wide RGB8
    // screen) that the cache matches to a differently shaped surface; draw those via the CPU path
    const u32 rect_h = sub_rect.top > sub_rect.bottom ? sub_rect.top - sub_rect.bottom
                                                       : sub_rect.bottom - sub_rect.top;
    if (config.width != 240 || pixel_stride < 240 || surface.pixel_format != params.pixel_format ||
        sub_rect.right - sub_rect.left != params.width || rect_h != params.height) {
        static u32 rejected = 0;
        if (rejected++ < 8)
            LOG_INFO(Render, "GPU present: fb {:08x} {}x{} stride {} fmt {} vs surface {}x{} fmt {}: CPU path",
                     addr, config.width.Value(), params.height, pixel_stride,
                     static_cast<int>(params.pixel_format), surface.width, surface.height,
                     static_cast<int>(surface.pixel_format));
        return false;
    }
    static u32 logged = 0;
    if (logged++ < 8 || logged % 600 == 0) {
        LOG_INFO(Render,
                 "GPU present: fb {:08x} {}x{} stride {} fmt {} -> surface {:08x} {}x{} stride {} "
                 "fmt {} tiled {} tex {}x{} gx2fmt {} rect {},{}-{},{}",
                 addr, params.width, params.height, pixel_stride,
                 static_cast<int>(params.pixel_format), surface.addr, surface.width,
                 surface.height, surface.stride, static_cast<int>(surface.pixel_format),
                 surface.is_tiled, tex.surface.width, tex.surface.height,
                 static_cast<int>(tex.surface.format), sub_rect.left, sub_rect.top,
                 sub_rect.right, sub_rect.bottom);
    }
    GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_COLOR_BUFFER |
                                                 GX2_INVALIDATE_MODE_TEXTURE),
                  tex.surface.image, tex.surface.imageSize);
    *texture = &tex;
    *rect = sub_rect;
    return true;
}

void RasterizerGX2::FlushRegion(PAddr addr, u32 size) {
    if (DebugMask() & 65536) {
        return;
    }
    res_cache.FlushRegion(addr, size);
}

void RasterizerGX2::InvalidateRegion(PAddr addr, u32 size) {
    res_cache.InvalidateRegion(addr, size);
}

void RasterizerGX2::FlushAndInvalidateRegion(PAddr addr, u32 size) {
    if (!(DebugMask() & 65536)) {
        res_cache.FlushRegion(addr, size);
    }
    res_cache.InvalidateRegion(addr, size);
}

void RasterizerGX2::ClearAll(bool flush) {
    res_cache.ClearAll(flush);
}

bool RasterizerGX2::AccelerateDisplayTransfer(const Pica::DisplayTransferConfig& config) {
    if (DebugMask() & 4096) {
        return false;
    }
    static int crumbs = 0;
    const bool log = ++crumbs <= 20;
    if (log) {
        LOG_INFO(Render, "CRUMB AccelerateDisplayTransfer enter");
    }
    const bool result = res_cache.AccelerateDisplayTransfer(config);
    if (log) {
        LOG_INFO(Render, "CRUMB AccelerateDisplayTransfer exit {}", result);
    }
    return result;
}

bool RasterizerGX2::AccelerateTextureCopy(const Pica::DisplayTransferConfig& config) {
    if (DebugMask() & 4096) {
        return false;
    }
    static int crumbs = 0;
    const bool log = ++crumbs <= 20;
    if (log) {
        LOG_INFO(Render, "CRUMB AccelerateTextureCopy enter");
    }
    const bool result = res_cache.AccelerateTextureCopy(config);
    if (log) {
        LOG_INFO(Render, "CRUMB AccelerateTextureCopy exit {}", result);
    }
    return result;
}

bool RasterizerGX2::AccelerateFill(const Pica::MemoryFillConfig& config) {
    static int crumbs = 0;
    const bool log = ++crumbs <= 20;
    if (log) {
        LOG_INFO(Render, "CRUMB AccelerateFill enter");
    }
    const bool result = res_cache.AccelerateFill(config);
    if (log) {
        LOG_INFO(Render, "CRUMB AccelerateFill exit {}", result);
    }
    return result;
}

} // namespace GX2
