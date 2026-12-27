// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstring>
#include <optional>
#include <coreinit/cache.h>
#include <gx2/clear.h>
#include <gx2/context.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/state.h>
#include <gx2/utils.h>
#include "common/wiiu_perf.h"
#include "common/logging/log.h"
#include "video_core/rasterizer_cache/rasterizer_cache.h"
#include "video_core/gpu.h"
#include "video_core/renderer_base.h"
#include "video_core/renderer_gx2/vertex/glsl/pred_scan.h"
#include "video_core/renderer_gx2/texture/texdec.h"
#include "video_core/renderer_gx2/texture/texture_runtime.h"
#include "video_core/wiiu_meas.h"
#include "video_core/renderer_gx2/diag/census_wiiu.h"
#include "video_core/wiiu/fbprof.h"

namespace VideoCore {
template class RasterizerCache<GX2::Traits>;
} // namespace VideoCore

namespace GX2 {

namespace {

using VideoCore::PixelFormat;
using VideoCore::SurfaceType;

constexpr const char* QUAD_VERTEX_SHADER = R"(#version 430 core
layout(location = 0) in vec2 position;
layout(location = 1) in vec2 texcoord;
out vec2 frag_texcoord;
void main() {
    frag_texcoord = texcoord;
    gl_Position = vec4(position, 0.0, 1.0);
}
)";

constexpr const char* COPY_PIXEL_SHADER = R"(#version 430 core
in vec2 frag_texcoord;
out vec4 color;
layout(binding = 0) uniform sampler2D source;
void main() {
    color = texture(source, frag_texcoord);
}
)";

constexpr const char* DEPTH_PIXEL_SHADER = R"(#version 430 core
in vec2 frag_texcoord;
out vec4 color;
layout(binding = 0, std140) uniform fill_data {
    vec4 fill_color;
};
void main() {
    color = vec4(0.0);
    gl_FragDepth = fill_color.x;
}
)";

constexpr const char* FILL_PIXEL_SHADER = R"(#version 430 core
in vec2 frag_texcoord;
out vec4 color;
layout(binding = 0, std140) uniform fill_data {
    vec4 fill_color;
};
void main() {
    color = fill_color;
}
)";

// etcgpu: decodes 3DS ETC1 / ETC1A4 tiles into the target surface, bit-exact with
// texture_codec.h's MortonCopyTile (8x8 tiles, 2x2 subtiles of 4x4, rows bottom-up).
// The raw bytes come as an RGBA8 texture, 1024 texels (4 bytes, byte order kept) per row.
constexpr const char* ETC_PIXEL_SHADER = R"(#version 430 core
in vec2 frag_texcoord;
out vec4 color;
layout(binding = 0) uniform sampler2D source;
layout(binding = 0, std140) uniform etc_data {
    vec4 etc_params; // width, height, 1 for ETC1A4, raw texture height
};
// Float arithmetic only (exact below 2^24): no integer ops for CafeGLSL / Cemu to trip over
// 2^n for n in 0..15, exact (exp2 may be approximate); every divisor below is a power of two
float Pow2(float n) {
    return (mod(n, 2.0) > 0.5 ? 2.0 : 1.0) * (mod(floor(n / 2.0), 2.0) > 0.5 ? 4.0 : 1.0) *
           (mod(floor(n / 4.0), 2.0) > 0.5 ? 16.0 : 1.0) * (floor(n / 8.0) > 0.5 ? 256.0 : 1.0);
}
float Low(float v, float bits) { return mod(v, Pow2(bits)); }
float High(float v, float bits) { return floor(v / Pow2(bits)); }
float Bit(float v, float bit) { return mod(floor(v / Pow2(bit)), 2.0); }
// The 4 bytes of raw texel t (byte order kept: x = first byte)
vec4 Texel(float t) {
    vec2 p = vec2(mod(t, 1024.0), floor(t / 1024.0));
    return floor(texture(source, (p + 0.5) / vec2(1024.0, etc_params.w)) * 255.0 + 0.5);
}
float Modifier(float table, float which) {
    float lo = table < 4.0 ? (table < 2.0 ? (table < 1.0 ? 2.0 : 5.0) : (table < 3.0 ? 9.0 : 13.0))
                           : (table < 6.0 ? (table < 5.0 ? 18.0 : 24.0) : (table < 7.0 ? 33.0 : 47.0));
    float hi = table < 4.0 ? (table < 2.0 ? (table < 1.0 ? 8.0 : 17.0) : (table < 3.0 ? 29.0 : 42.0))
                           : (table < 6.0 ? (table < 5.0 ? 60.0 : 80.0) : (table < 7.0 ? 106.0 : 183.0));
    return which > 0.5 ? hi : lo;
}
float Signed3(float v) { return v >= 4.0 ? v - 8.0 : v; }
float Five(float v) {
    float u = mod(v + 256.0, 256.0); // u8 wrap, as Convert5To8(u8)
    return mod(u * 8.0 + floor(u / 4.0), 256.0);
}
void main() {
    float width = etc_params.x;
    float height = etc_params.y;
    float alpha_mode = etc_params.z;
    // +0.25: pixel centres may sit on integers or half-integers; interpolation can land a hair
    // below either, and the texel must not depend on it
    float x = floor(frag_texcoord.x + 0.25);
    float y = height - 1.0 - floor(frag_texcoord.y + 0.25);
    float tile = floor(y / 8.0) * floor(width / 8.0) + floor(x / 8.0);
    float ix = mod(x, 8.0);
    float iy = mod(y, 8.0);
    float subtile = floor(ix / 4.0) + 2.0 * floor(iy / 4.0);
    float sub_bytes = alpha_mode > 0.5 ? 16.0 : 8.0;
    float offset = tile * sub_bytes * 4.0 + subtile * sub_bytes; // bytes
    float xs = mod(ix, 4.0);
    float ys = mod(iy, 4.0);
    float texel = 4.0 * xs + ys;
    float a = 255.0;
    if (alpha_mode > 0.5) {
        float n = xs * 4.0 + ys; // nibble n: byte n / 2, low nibble when n is even
        vec4 w = Texel(offset / 4.0 + floor(n / 8.0));
        float k = mod(floor(n / 2.0), 4.0);
        float byte = k < 2.0 ? (k < 1.0 ? w.x : w.y) : (k < 3.0 ? w.z : w.w);
        a = (mod(n, 2.0) < 0.5 ? Low(byte, 4.0) : High(byte, 4.0)) * 17.0;
        offset += 8.0;
    }
    vec4 c0 = Texel(offset / 4.0);       // bits 0-31: table subindexes, negation flags
    vec4 c1 = Texel(offset / 4.0 + 1.0); // bits 32-63
    float sub = c0.x + 256.0 * c0.y;
    float neg = c0.z + 256.0 * c0.w;
    float flip = Bit(c1.x, 0.0);
    float diff = Bit(c1.x, 1.0);
    float half_index = (flip > 0.5 ? ys : xs) >= 2.0 ? 1.0 : 0.0;
    float table = half_index > 0.5 ? mod(High(c1.x, 2.0), 8.0) : High(c1.x, 5.0);
    float m = Modifier(table, Bit(sub, texel));
    if (Bit(neg, texel) > 0.5)
        m = -m;
    vec3 base;
    if (diff > 0.5) {
        vec3 c = vec3(High(c1.w, 3.0), High(c1.z, 3.0), High(c1.y, 3.0));
        if (half_index > 0.5)
            c += vec3(Signed3(Low(c1.w, 3.0)), Signed3(Low(c1.z, 3.0)), Signed3(Low(c1.y, 3.0)));
        base = vec3(Five(c.x), Five(c.y), Five(c.z));
    } else {
        vec3 c = half_index > 0.5 ? vec3(Low(c1.w, 4.0), Low(c1.z, 4.0), Low(c1.y, 4.0))
                                  : vec3(High(c1.w, 4.0), High(c1.z, 4.0), High(c1.y, 4.0));
        base = c * 17.0;
    }
    vec3 rgb = clamp(base + m, 0.0, 255.0);
    color = vec4(rgb, a) / 255.0;
}
)";

// reinterp: a D24S8 depth buffer read as an RGBA8 texture (as d24s8_to_rgba8.frag in the GL
// backend: r = stencil, g/b/a = depth bits 23-16, 15-8, 7-0). frag_texcoord is the source pixel
// position; the depth comes from an R24 texture copy of the depth buffer. Float arithmetic only
// (exact below 2^24). Mode 1 (default, reinterpbytes=1) reads the copy through an RGBA8 view:
// all four bytes, stencil included (Pokemon OR draws its outlines from the stencil byte).
constexpr const char* D24_PIXEL_SHADER = R"(#version 430 core
in vec2 frag_texcoord;
out vec4 color;
layout(binding = 0) uniform sampler2D depth_tex;
layout(binding = 0, std140) uniform d24_data {
    vec4 d24_mode; // x: 1 = depth_tex is an RGBA8 view of the R24_X8 copy (stencil in a)
};
void main() {
    vec2 size = vec2(textureSize(depth_tex, 0));
    if (d24_mode.x > 0.5) {
        // bytes: r = depth bits 0-7, g = 8-15, b = 16-23, a = stencil
        color = texture(depth_tex, frag_texcoord / size).abgr;
        return;
    }
    float d = floor(texture(depth_tex, frag_texcoord / size).x * 16777215.0 + 0.5);
    float hi = floor(d / 65536.0);
    float mid = floor((d - hi * 65536.0) / 256.0);
    float lo = d - hi * 65536.0 - mid * 256.0;
    color = vec4(0.0, hi, mid, lo) / 255.0;
}
)";

// I2 gx2_texdecode: a non-ETC PICA texture level decoded from its guest bytes (raw RGBA8 storage,
// 1024 words a row) into the surface; texture/texdec.h holds the format table and the C++ model of
// this integer math (x86 test wiiu/tests/host/gx2/texdec_test.cpp). Branch-free (selects only): no predicate
// in the program (checked at compile, TEXDEC line).
constexpr const char* TEXDEC_PIXEL_SHADER = R"(#version 430 core
in vec2 frag_texcoord;
out vec4 color;
layout(binding = 0) uniform sampler2D source;
layout(binding = 0, std140) uniform texdec_data {
    vec4 td_size;  // width, height, bits a pixel
    vec4 td_shift; // field shifts
    vec4 td_bits;  // field widths (0 = unused)
    vec4 td_r;     // one-hot field selector of each output channel
    vec4 td_g;
    vec4 td_b;
    vec4 td_a;
    vec4 td_const; // added per channel (255 = opaque)
};
int Word(int w) {
    ivec4 b = ivec4(texelFetch(source, ivec2(w & 1023, w >> 10), 0) * 255.0 + 0.5);
    return b.x | (b.y << 8) | (b.z << 16) | (b.w << 24);
}
int Expand(int v, int n) {
    int rep = (v << ((8 - n) & 31)) | (v >> ((2 * n - 8) & 31));
    return n == 0 ? 255 : (n == 1 ? v * 255 : rep);
}
void main() {
    int width = int(td_size.x);
    int height = int(td_size.y);
    int bpp = int(td_size.z);
    // +0.25: pixel centres may sit on integers or half-integers (as the ETC1 pass)
    int x = int(floor(frag_texcoord.x + 0.25));
    int y = height - 1 - int(floor(frag_texcoord.y + 0.25));
    int m = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
    int pix = ((((y >> 3) * (width >> 3)) + (x >> 3)) << 6) | m;
    int bit = pix * bpp;
    int byte = bit >> 3;
    int s = ((byte & 3) << 3) + (bit & 7);
    int w0 = Word(byte >> 2);
    int w1 = Word((byte >> 2) + 1);
    int lo = (w0 >> (s & 31)) & ((1 << ((32 - s) & 31)) - 1);
    int v32 = s == 0 ? w0 : (lo | (w1 << ((32 - s) & 31)));
    int v = bpp == 32 ? v32 : (v32 & ((1 << (bpp & 31)) - 1));
    ivec4 sh = ivec4(td_shift);
    ivec4 n = ivec4(td_bits);
    vec4 f = vec4(float(Expand((v >> sh.x) & ((1 << n.x) - 1), n.x)),
                  float(Expand((v >> sh.y) & ((1 << n.y) - 1), n.y)),
                  float(Expand((v >> sh.z) & ((1 << n.z) - 1), n.z)),
                  float(Expand((v >> sh.w) & ((1 << n.w) - 1), n.w)));
    color = (vec4(dot(td_r, f), dot(td_g, f), dot(td_b, f), dot(td_a, f)) + td_const) / 255.0;
}
)";

constexpr VertexAttrib QUAD_ATTRIBS[] = {
    {"position", 0, 2},
    {"texcoord", 8, 2},
};

void WarnOnce(const char* what) {
    static std::vector<const char*> warned;
    for (const char* w : warned) {
        if (w == what) {
            return;
        }
    }
    warned.push_back(what);
    LOG_WARNING(Render, "GX2: {} is not implemented", what);
}

GX2TexClampMode WrapMode(Pica::TexturingRegs::TextureConfig::WrapMode mode) {
    using WrapMode = Pica::TexturingRegs::TextureConfig::WrapMode;
    switch (mode) {
    case WrapMode::ClampToEdge:
    case WrapMode::ClampToEdge2:
        return GX2_TEX_CLAMP_MODE_CLAMP;
    case WrapMode::ClampToBorder:
    case WrapMode::ClampToBorder2:
        return GX2_TEX_CLAMP_MODE_CLAMP_BORDER;
    case WrapMode::MirroredRepeat:
        return GX2_TEX_CLAMP_MODE_MIRROR;
    default:
        return GX2_TEX_CLAMP_MODE_WRAP;
    }
}

GX2TexXYFilterMode Filter(Pica::TexturingRegs::TextureConfig::TextureFilter filter) {
    return filter == Pica::TexturingRegs::TextureConfig::TextureFilter::Linear
               ? GX2_TEX_XY_FILTER_MODE_LINEAR
               : GX2_TEX_XY_FILTER_MODE_POINT;
}

} // Anonymous namespace

namespace {
// The context state GX2 has current, as far as the backend knows (emulation thread only).
// GX2SetContextState makes the GPU reload every shadowed register, so it was ~1 per draw.
const GX2ContextState* current_state = nullptr;
} // namespace

void ContextLost() {
    current_state = nullptr;
    ResetShaderBinds();
}

Context::Context() {
    state = static_cast<GX2ContextState*>(
        AllocGPU(sizeof(GX2ContextState), GX2_CONTEXT_STATE_ALIGNMENT));
    std::memset(state, 0, sizeof(GX2ContextState));
    GX2SetupContextStateEx(state, TRUE);
    current_state = state;
    ResetShaderBinds();
    GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
    // GL clip space (z in [-1, 1]): the generated shaders undo the host depth mapping assuming it
    GX2SetRasterizerClipControlEx(TRUE, z_clip ? TRUE : FALSE, (DebugMask() & 4) ? TRUE : FALSE);
}

Context::~Context() {
    if (current_state == state)
        current_state = nullptr;
    ResetShaderBinds();
    FreeGPU(state);
}

void Context::MakeCurrent() {
    if (BindCacheOn() && !(DebugMask() & 0x20000000) && current_state == state)
        return;
    GX2SetContextState(state);
    current_state = state;
}

TextureRuntime::TextureRuntime(VideoCore::RendererBase& renderer_, Context& context_,
                               StreamBuffer& stream_)
    : renderer{renderer_}, context{context_}, stream{stream_} {
    std::string log;
    copy_program = CompileProgram(QUAD_VERTEX_SHADER, COPY_PIXEL_SHADER, QUAD_ATTRIBS, log);
    ASSERT_MSG(copy_program, "GX2: copy shader failed: {}", log);
    fill_program = CompileProgram(QUAD_VERTEX_SHADER, FILL_PIXEL_SHADER, QUAD_ATTRIBS, log);
    ASSERT_MSG(fill_program, "GX2: fill shader failed: {}", log);
    copy_sampler = SamplerLocation(copy_program.pixel, "source");
    fill_block = UniformBlockLocation(fill_program.pixel, "fill_data");
    depth_program = CompileProgram(QUAD_VERTEX_SHADER, DEPTH_PIXEL_SHADER, QUAD_ATTRIBS, log);
    ASSERT_MSG(depth_program, "GX2: depth clear shader failed: {}", log);
    depth_block = UniformBlockLocation(depth_program.pixel, "fill_data");

    // Depth clears draw a quad, which needs a colour target at least as large as the depth buffer
    GX2Surface& dummy = dummy_color.surface;
    dummy.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    dummy.width = 1024;
    dummy.height = 1024;
    dummy.depth = 1;
    dummy.mipLevels = 1;
    dummy.format = GX2_SURFACE_FORMAT_UNORM_R8;
    dummy.aa = GX2_AA_MODE1X;
    dummy.use = GX2_SURFACE_USE_COLOR_BUFFER;
    dummy.tileMode = GX2_TILE_MODE_DEFAULT;
    GX2CalcSurfaceSizeAndAlignment(&dummy);
    dummy.image = AllocGPU(dummy.imageSize, dummy.alignment);
    dummy_color.viewNumSlices = 1;
    GX2InitColorBufferRegs(&dummy_color);

    GX2InitSampler(&linear_sampler, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_LINEAR);
    GX2InitSampler(&nearest_sampler, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);
}

TextureRuntime::~TextureRuntime() {
    copy_program.Release();
    fill_program.Release();
    depth_program.Release();
    etc_program.Release();
    d24_program.Release();
    if (d24_texture.surface.image)
        FreeGPU(d24_texture.surface.image);
    FreeGPU(dummy_color.surface.image);
}

u64 TextureRuntime::GetResourceTick() {
    return renderer.GetCurrentFrame();
}

void TextureRuntime::Finish() {
    WaitIdle();
}

void TextureRuntime::WaitIdle(WaitSite site) {
    if (gpu_busy) {
        WiiUMeas::GpuWait(site);
        static int crumbs = 0;
        const bool log = ++crumbs <= 20;
        if (log) {
            LOG_INFO(Render, "CRUMB WaitIdle enter");
        }
        {
            WiiUPerf::Scope perf_wait(WiiUPerf::Sub::Gx2Wait);
            ::GX2::Census::WaitScope census_wait(static_cast<::GX2::Census::WaitAt>(static_cast<u32>(::GX2::Census::WaitAt::IdleOther) + site),
                                          site == WaitOther ? static_cast<u32>(reinterpret_cast<uintptr_t>(__builtin_return_address(0))) : 0);
            GX2DrawDone();
        }
        if (log) {
            LOG_INFO(Render, "CRUMB WaitIdle exit");
        }
        gpu_busy = false;
    }
}

bool TextureRuntime::NeedsConversion(const Surface& surface) const {
    // Colour formats are converted to RGBA8. Texture formats (ETC1, IA8, ...) always decode to
    // RGBA8 and have no "converted" codec; depth is uploaded as-is (and not yet supported).
    return surface.type == SurfaceType::Color;
}

VideoCore::StagingData TextureRuntime::FindStaging(u32 size, bool upload) {
    if (size > staging_buffer.size()) {
        staging_buffer.resize(size);
    }
    return VideoCore::StagingData{
        .size = size,
        .offset = 0,
        .mapped = std::span{staging_buffer.data(), size},
    };
}

bool TextureRuntime::Reinterpret(Surface& source, Surface& dest,
                                 const VideoCore::TextureCopy& copy) {
    static u32 logged = 0;
    if (logged < 4) {
        logged++;
        LOG_INFO(Render, "REINTERP {} {:08x} {}x{} -> {} {:08x} {}x{} extent {}x{}",
                 VideoCore::PixelFormatAsString(source.pixel_format), source.addr, source.width,
                 source.height, VideoCore::PixelFormatAsString(dest.pixel_format), dest.addr,
                 dest.width, dest.height, copy.extent.width, copy.extent.height);
    }
    if (g_reinterp && source.pixel_format == PixelFormat::D24S8 &&
        dest.pixel_format == PixelFormat::RGBA8 && copy.src_level == 0 && copy.dst_level == 0 &&
        ReinterpretD24S8(source, dest, copy)) {
        return true;
    }
    WarnOnce("format reinterpretation");
    return false;
}

extern "C" void GX2ConvertDepthBufferToTextureSurface(GX2DepthBuffer* src, GX2Surface* dst,
                                                      uint32_t dst_mip, uint32_t dst_slice);

bool TextureRuntime::ReinterpretD24S8(Surface& source, Surface& dest,
                                      const VideoCore::TextureCopy& copy) {
    if (!d24_tried) {
        d24_tried = true;
        std::string log;
        d24_program = CompileProgram(QUAD_VERTEX_SHADER, D24_PIXEL_SHADER, QUAD_ATTRIBS, log);
        if (d24_program) {
            d24_sampler = SamplerLocation(d24_program.pixel, "depth_tex");
            d24_block = UniformBlockLocation(d24_program.pixel, "d24_data");
        }
        if (!d24_program || d24_sampler < 0) {
            LOG_ERROR(Render, "GX2: D24S8 reinterpret shader failed ({}): {}", d24_sampler, log);
            d24_program.Release();
        }
        LOG_INFO(Render, "GX2 D24S8 -> RGBA8 reinterpretation {}", d24_program ? "on" : "off");
    }
    GX2DepthBuffer& depth = source.DepthBuffer();
    if (!d24_program || !depth.surface.image || !dest.Texture().surface.image)
        return false;

    // The depth buffer as an R24 texture (same size; reallocated when the size changes)
    GX2Surface& s = d24_texture.surface;
    if (s.width != depth.surface.width || s.height != depth.surface.height || !s.image) {
        if (s.image)
            FreeGPU(s.image);
        s = {};
        s.dim = GX2_SURFACE_DIM_TEXTURE_2D;
        s.width = depth.surface.width;
        s.height = depth.surface.height;
        s.depth = 1;
        s.mipLevels = 1;
        s.format = GX2_SURFACE_FORMAT_UNORM_R24_X8;
        s.aa = GX2_AA_MODE1X;
        s.use = GX2_SURFACE_USE_TEXTURE;
        s.tileMode = GX2_TILE_MODE_DEFAULT;
        GX2CalcSurfaceSizeAndAlignment(&s);
        s.image = AllocGPU(s.imageSize, s.alignment);
        d24_texture.viewFirstMip = 0;
        d24_texture.viewNumMips = 1;
        d24_texture.viewFirstSlice = 0;
        d24_texture.viewNumSlices = 1;
        d24_texture.compMap = 0x00010203;
        GX2InitTextureRegs(&d24_texture);
        // The same image as RGBA8 (32 bits per texel either way): bytes, stencil included
        d24_bytes = d24_texture;
        d24_bytes.surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
        GX2InitTextureRegs(&d24_bytes);
    }

    {
        FbProf::Scope ctx_prof(FbProf::Op::CtxSwitch);
        context.MakeCurrent();
    }
    GX2Invalidate(GX2_INVALIDATE_MODE_DEPTH_BUFFER, depth.surface.image, depth.surface.imageSize);
    GX2ConvertDepthBufferToTextureSurface(&depth, &s, 0, 0);
    // The conversion sets GX2 state behind the bind cache's back
    ContextLost();
    {
        FbProf::Scope ctx_prof(FbProf::Op::CtxSwitch);
        context.MakeCurrent();
    }
    g_state_epoch++;
    GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_COLOR_BUFFER |
                                                 GX2_INVALIDATE_MODE_TEXTURE),
                  s.image, s.imageSize);

    // frag_texcoord = source pixel position; NDC y = +1 is the viewport's first row (DrawQuad)
    const float x0 = static_cast<float>(copy.src_offset.x);
    const float y0 = static_cast<float>(copy.src_offset.y);
    const float x1 = x0 + static_cast<float>(copy.extent.width);
    const float y1 = y0 + static_cast<float>(copy.extent.height);
    const float vertices[] = {-1.0f, 1.0f, x0, y0, 1.0f, 1.0f, x1, y0,
                              1.0f, -1.0f, x1, y1, -1.0f, -1.0f, x0, y1};
    u8* vertex_data = stream.Allocate(sizeof(vertices), GX2_VERTEX_BUFFER_ALIGNMENT);
    std::memcpy(vertex_data, vertices, sizeof(vertices));
    StreamBuffer::Commit(vertex_data, sizeof(vertices), GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);

    GX2SetColorBuffer(&dest.ColorBuffer(), GX2_RENDER_TARGET_0);
    GX2SetViewport(static_cast<float>(copy.dst_offset.x), static_cast<float>(copy.dst_offset.y),
                   static_cast<float>(copy.extent.width), static_cast<float>(copy.extent.height),
                   0.0f, 1.0f);
    GX2SetScissor(copy.dst_offset.x, copy.dst_offset.y, copy.extent.width, copy.extent.height);
    GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);
    SetChannelMask(GX2_CHANNEL_MASK_RGBA);
    GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
    d24_program.Bind();
    const bool bytes = g_reinterp_bytes && d24_block >= 0;
    GX2SetPixelTexture(bytes ? &d24_bytes : &d24_texture, d24_sampler);
    if (d24_block >= 0) {
        const float mode[4] = {bytes ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};
        u8* block = stream.Allocate(GX2_UNIFORM_BLOCK_ALIGNMENT, GX2_UNIFORM_BLOCK_ALIGNMENT);
        CopySwapped32(block, mode, sizeof(mode));
        StreamBuffer::Commit(block, sizeof(mode), GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
        GX2SetPixelUniformBlock(d24_block, sizeof(mode), block);
    }
    GX2SetPixelSampler(&nearest_sampler, d24_sampler);
    GX2SetAttribBuffer(0, sizeof(vertices), 4 * sizeof(float), vertex_data);
    GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
    FbProf::NoteDraw();
    NoteRendered(dest.Texture().surface.image, dest.Texture().surface.imageSize);
    MarkBusy();
    return true;
}

bool g_rt_flush = false;
bool g_etc_gpu = true;
bool g_texdecode = false;
bool g_texdecode_linear_cpu = true;
u32 g_texdecode_mask = 0xFFF;
int g_texdecode_log = 8;
bool g_texdecode_cemu = false; // gx2_texdecode_cemu (diag): raw texture heights vary (Cemu cache test)
int g_depth_fill = 0;
bool g_reinterp = false;
bool g_reinterp_bytes = true;
bool g_exp_uniskip = false, g_exp_funiskip = false, g_exp_lutskip = false, g_exp_cpuvsskip = false;
bool g_pend_skip = false;

namespace {
// Colour targets drawn to since their last flush (a handful at a time)
struct Rendered {
    void* image;
    u32 size;
};
std::vector<Rendered> rendered;
} // namespace

void NoteRendered(void* image, u32 size) {
    if (!g_rt_flush || !image)
        return;
    for (const auto& r : rendered)
        if (r.image == image)
            return;
    rendered.push_back({image, size});
}

void FlushIfRendered(const GX2Texture& texture) {
    void* image = texture.surface.image;
    for (std::size_t i = 0; i < rendered.size(); i++) {
        if (rendered[i].image != image)
            continue;
        GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_COLOR_BUFFER |
                                                     GX2_INVALIDATE_MODE_TEXTURE),
                      image, rendered[i].size);
        rendered[i] = rendered.back();
        rendered.pop_back();
        return;
    }
}

void TextureRuntime::DrawQuad(const Surface* source, const Common::Rectangle<u32>& src_rect,
                              Surface& dest, const Common::Rectangle<u32>& dst_rect,
                              const Common::Vec4f* fill_color, u32 layer) {
    if (VideoCore::WipeLogActive()) {
        LOG_INFO(Render, "WIPE vb {} quad {} src {:08x} {}x{} rect x {}-{} y {}-{} -> dst {:08x} {}x{} "
                 "rect x {}-{} y {}-{} gx2 {}x{} pitch {} tile {}",
                 VideoCore::XferVblank(), source ? "copy" : "fill", source ? source->addr : 0,
                 source ? source->width : 0, source ? source->height : 0, src_rect.left,
                 src_rect.right, src_rect.bottom, src_rect.top, dest.addr, dest.width,
                 dest.height, dst_rect.left, dst_rect.right, dst_rect.bottom, dst_rect.top,
                 dest.Texture().surface.width, dest.Texture().surface.height,
                 dest.Texture().surface.pitch, static_cast<u32>(dest.Texture().surface.tileMode));
    }
    {
        FbProf::Scope ctx_prof(FbProf::Op::CtxSwitch);
        context.MakeCurrent();
    }
    g_state_epoch++;

    // Memory rows count up from rect.bottom (the GL convention the cache uses), and GX2 puts
    // NDC y = +1 at the first row of the viewport, so the top of the quad samples src_rect.bottom.
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
    if (source) {
        const float width = static_cast<float>(source->width);
        const float height = static_cast<float>(source->height);
        u0 = src_rect.left / width;
        u1 = src_rect.right / width;
        v0 = src_rect.bottom / height;
        v1 = src_rect.top / height;
    }
    const float vertices[] = {
        -1.0f, 1.0f, u0, v0, 1.0f, 1.0f, u1, v0, 1.0f, -1.0f, u1, v1, -1.0f, -1.0f, u0, v1,
    };
    u8* vertex_data = stream.Allocate(sizeof(vertices), GX2_VERTEX_BUFFER_ALIGNMENT);
    std::memcpy(vertex_data, vertices, sizeof(vertices));
    StreamBuffer::Commit(vertex_data, sizeof(vertices), GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);

    GX2ColorBuffer target = dest.ColorBuffer();
    if (layer != 0) { // a cube map face
        target.viewFirstSlice = layer;
        GX2InitColorBufferRegs(&target);
    }
    GX2SetColorBuffer(&target, GX2_RENDER_TARGET_0);
    GX2SetViewport(static_cast<float>(dst_rect.left), static_cast<float>(dst_rect.bottom),
                   static_cast<float>(dst_rect.GetWidth()),
                   static_cast<float>(dst_rect.GetHeight()), 0.0f, 1.0f);
    GX2SetScissor(dst_rect.left, dst_rect.bottom, dst_rect.GetWidth(), dst_rect.GetHeight());
    GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);
    SetChannelMask(GX2_CHANNEL_MASK_RGBA);
    GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);

    if (source) {
        FlushIfRendered(source->Texture());
        copy_program.Bind();
        const bool scaled = src_rect.GetWidth() != dst_rect.GetWidth() ||
                            src_rect.GetHeight() != dst_rect.GetHeight();
        GX2SetPixelTexture(&source->Texture(), copy_sampler);
        GX2SetPixelSampler(scaled ? &linear_sampler : &nearest_sampler, copy_sampler);
    } else {
        fill_program.Bind();
        u8* block = stream.Allocate(GX2_UNIFORM_BLOCK_ALIGNMENT, GX2_UNIFORM_BLOCK_ALIGNMENT);
        CopySwapped32(block, fill_color->AsArray(), sizeof(Common::Vec4f));
        StreamBuffer::Commit(block, sizeof(Common::Vec4f), GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
        GX2SetPixelUniformBlock(fill_block, sizeof(Common::Vec4f), block);
    }
    GX2SetAttribBuffer(0, sizeof(vertices), 4 * sizeof(float), vertex_data);
    GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
    FbProf::NoteDraw();
    NoteRendered(dest.Texture().surface.image, dest.Texture().surface.imageSize);
    MarkBusy();
}

bool TextureRuntime::DecodeEtcOnGpu(Surface& dest, const Common::Rectangle<u32>& rect, u32 width,
                                    u32 height, bool alpha, std::span<const u8> data) {
    if (!g_etc_gpu)
        return false;
    if (!etc_tried) {
        etc_tried = true;
        std::string log;
        etc_program = CompileProgram(QUAD_VERTEX_SHADER, ETC_PIXEL_SHADER, QUAD_ATTRIBS, log);
        if (etc_program) {
            etc_sampler = SamplerLocation(etc_program.pixel, "source");
            etc_block = UniformBlockLocation(etc_program.pixel, "etc_data");
        } else {
            LOG_ERROR(Render, "GX2: ETC1 decode shader failed, CPU decode: {}", log);
        }
        if (etc_program && (etc_sampler < 0 || etc_block < 0)) {
            LOG_ERROR(Render, "GX2: ETC1 decode shader: sampler {} block {}", etc_sampler, etc_block);
            etc_program.Release();
        }
        LOG_INFO(Render, "GX2 ETC1 decode on the GPU {} (sampler {} block {})",
                 etc_program ? "on" : "off", etc_sampler, etc_block);
    }
    if (!etc_program || dest.IsDepth() || !dest.Texture().surface.image || width % 8 ||
        height % 8 || rect.GetWidth() != width || rect.GetHeight() != height)
        return false;
    const u32 tile_bytes = alpha ? 64 : 32;
    const u32 size = (width / 8) * (height / 8) * tile_bytes;
    if (data.size() < size)
        return false;
    FbProf::Scope prof(FbProf::Op::GpuDecode, size);
    static int logged = 0;
    if (logged < 8) {
        logged++;
        LOG_INFO(Render, "ETCGPU {}x{} alpha {} rect l{} b{} r{} t{} surface {}x{} bytes {}", width,
                 height, alpha, rect.left, rect.bottom, rect.right, rect.top, dest.width,
                 dest.height, size);
    }
    // The raw bytes as an RGBA8 texture, RawWidth texels (4 bytes) per row
    constexpr u32 RawWidth = 1024;
    const u32 words = size / 4;
    GX2Texture raw{};
    GX2Surface& s = raw.surface;
    s.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    s.width = RawWidth;
    s.height = (words + RawWidth - 1) / RawWidth;
    s.depth = 1;
    s.mipLevels = 1;
    s.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    s.aa = GX2_AA_MODE1X;
    s.use = GX2_SURFACE_USE_TEXTURE;
    s.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    GX2CalcSurfaceSizeAndAlignment(&s);
    if (s.pitch != RawWidth || s.imageSize > 1024 * 1024)
        return false;
    u8* image = stream.Allocate(s.imageSize, s.alignment);
    std::memcpy(image, data.data(), size);
    StreamBuffer::Commit(image, s.imageSize, GX2_INVALIDATE_MODE_TEXTURE);
    s.image = image;
    raw.viewFirstMip = 0;
    raw.viewNumMips = 1;
    raw.viewFirstSlice = 0;
    raw.viewNumSlices = 1;
    raw.compMap = 0x00010203;
    GX2InitTextureRegs(&raw);

    {
        FbProf::Scope ctx_prof(FbProf::Op::CtxSwitch);
        context.MakeCurrent();
    }
    g_state_epoch++;
    // frag_texcoord = pixel position from (rect.left, rect.bottom): x right, y along memory rows
    // (NDC y = +1 is the viewport's first row, as in DrawQuad)
    const float w = static_cast<float>(width), h = static_cast<float>(height);
    const float vertices[] = {-1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, w, 0.0f,
                              1.0f, -1.0f, w, h,       -1.0f, -1.0f, 0.0f, h};
    u8* vertex_data = stream.Allocate(sizeof(vertices), GX2_VERTEX_BUFFER_ALIGNMENT);
    std::memcpy(vertex_data, vertices, sizeof(vertices));
    StreamBuffer::Commit(vertex_data, sizeof(vertices), GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);

    GX2SetColorBuffer(&dest.ColorBuffer(), GX2_RENDER_TARGET_0);
    GX2SetViewport(static_cast<float>(rect.left), static_cast<float>(rect.bottom), w, h, 0.0f, 1.0f);
    GX2SetScissor(rect.left, rect.bottom, width, height);
    GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);
    SetChannelMask(GX2_CHANNEL_MASK_RGBA);
    GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
    etc_program.Bind();
    GX2SetPixelTexture(&raw, etc_sampler);
    GX2SetPixelSampler(&nearest_sampler, etc_sampler);
    const float params[4] = {static_cast<float>(width), static_cast<float>(height),
                             alpha ? 1.0f : 0.0f,
                             static_cast<float>(s.height)};
    u8* block = stream.Allocate(GX2_UNIFORM_BLOCK_ALIGNMENT, GX2_UNIFORM_BLOCK_ALIGNMENT);
    CopySwapped32(block, params, sizeof(params));
    StreamBuffer::Commit(block, sizeof(params), GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
    GX2SetPixelUniformBlock(etc_block, sizeof(params), block);
    GX2SetAttribBuffer(0, sizeof(vertices), 4 * sizeof(float), vertex_data);
    GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
    FbProf::NoteDraw();
    NoteRendered(dest.Texture().surface.image, dest.Texture().surface.imageSize);
    MarkBusy();
    WiiUMeas::TexUpload(size);
    return true;
}

bool TextureRuntime::DecodeOnGpu(Surface& dest, const Common::Rectangle<u32>& rect, u32 width,
                                 u32 height, VideoCore::PixelFormat format,
                                 std::span<const u8> data) {
    const TexDec::Params* p =
        TexDec::GpuDecode({g_texdecode, g_texdecode_linear_cpu, g_texdecode_mask},
                          static_cast<unsigned>(format), dest.is_tiled);
    if (!p)
        return false;
    if (!texdec_tried) {
        texdec_tried = true;
        std::string log;
        texdec_program = CompileProgram(QUAD_VERTEX_SHADER, TEXDEC_PIXEL_SHADER, QUAD_ATTRIBS, log);
        if (texdec_program) {
            texdec_sampler = SamplerLocation(texdec_program.pixel, "source");
            texdec_block = UniformBlockLocation(texdec_program.pixel, "texdec_data");
        }
        // A predicate-then-ALU site (vertex/glsl/pred_scan.h) could misdraw on the console: CPU decode then
        const bool pred = texdec_program &&
                          HasPredAfterSite(texdec_program.pixel->program, texdec_program.pixel->size);
        if (!texdec_program || texdec_sampler < 0 || texdec_block < 0 || pred) {
            LOG_ERROR(Render, "TEXDEC GX2 texture decode off (sampler {} block {} pred {}): {}",
                      texdec_sampler, texdec_block, pred, log);
            texdec_program.Release();
        }
        LOG_INFO(Render, "TEXDEC GX2 texture decode on the GPU {} (gx2_texdecode)",
                 texdec_program ? "on" : "off");
    }
    if (!texdec_program || dest.IsDepth() || !dest.Texture().surface.image || width % 8 ||
        height % 8 || rect.GetWidth() != width || rect.GetHeight() != height)
        return false;
    const u32 size = width * height * static_cast<u32>(p->bpp) / 8;
    if (data.size() < size)
        return false;
    FbProf::Scope prof(FbProf::Op::GpuDecode, size);
    // The raw bytes as an RGBA8 texture, RawWidth words a row, one spare word (the shader reads
    // the word after each pixel's)
    constexpr u32 RawWidth = 1024;
    const u32 words = size / 4 + 1;
    GX2Texture raw{};
    GX2Surface& s = raw.surface;
    s.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    s.width = RawWidth;
    s.height = (words + RawWidth - 1) / RawWidth;
    if (g_texdecode_cemu) {
        // diag (Cemu): the raw texture gets a height of its own per decode, so Cemu's texture
        // cache never matches a stale entry at a reused stream address (8 MiB ring)
        static u32 decode_index = 0;
        s.height += ++decode_index % 61;
    }
    s.depth = 1;
    s.mipLevels = 1;
    s.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    s.aa = GX2_AA_MODE1X;
    s.use = GX2_SURFACE_USE_TEXTURE;
    s.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    GX2CalcSurfaceSizeAndAlignment(&s);
    if (s.pitch != RawWidth || s.imageSize > 1024 * 1024) {
        return false;
    }
    static int logged = 0;
    if (logged < g_texdecode_log) {
        logged++;
        LOG_INFO(Render, "TEXDEC {} {}x{} rect l{} b{} r{} t{} surface {}x{} bytes {}",
                 VideoCore::PixelFormatAsString(format), width, height, rect.left, rect.bottom,
                 rect.right, rect.top, dest.width, dest.height, size);
    }
    u8* image = stream.Allocate(s.imageSize, s.alignment);
    std::memcpy(image, data.data(), size);
    std::memset(image + size, 0, 4);
    StreamBuffer::Commit(image, s.imageSize, GX2_INVALIDATE_MODE_TEXTURE);
    s.image = image;
    raw.viewFirstMip = 0;
    raw.viewNumMips = 1;
    raw.viewFirstSlice = 0;
    raw.viewNumSlices = 1;
    raw.compMap = 0x00010203;
    GX2InitTextureRegs(&raw);

    {
        FbProf::Scope ctx_prof(FbProf::Op::CtxSwitch);
        context.MakeCurrent();
    }
    g_state_epoch++;
    // frag_texcoord = pixel position from (rect.left, rect.bottom), as DecodeEtcOnGpu
    const float w = static_cast<float>(width), h = static_cast<float>(height);
    const float vertices[] = {-1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, w, 0.0f,
                              1.0f, -1.0f, w, h,       -1.0f, -1.0f, 0.0f, h};
    u8* vertex_data = stream.Allocate(sizeof(vertices), GX2_VERTEX_BUFFER_ALIGNMENT);
    std::memcpy(vertex_data, vertices, sizeof(vertices));
    StreamBuffer::Commit(vertex_data, sizeof(vertices), GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);

    GX2SetColorBuffer(&dest.ColorBuffer(), GX2_RENDER_TARGET_0);
    GX2SetViewport(static_cast<float>(rect.left), static_cast<float>(rect.bottom), w, h, 0.0f, 1.0f);
    GX2SetScissor(rect.left, rect.bottom, width, height);
    GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);
    SetChannelMask(GX2_CHANNEL_MASK_RGBA);
    GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
    texdec_program.Bind();
    GX2SetPixelTexture(&raw, texdec_sampler);
    GX2SetPixelSampler(&nearest_sampler, texdec_sampler);
    float params[TexDec::kUniformFloats];
    TexDec::Uniforms(*p, width, height, params);
    u8* block = stream.Allocate(sizeof(params), GX2_UNIFORM_BLOCK_ALIGNMENT);
    CopySwapped32(block, params, sizeof(params));
    StreamBuffer::Commit(block, sizeof(params), GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
    GX2SetPixelUniformBlock(texdec_block, sizeof(params), block);
    GX2SetAttribBuffer(0, sizeof(vertices), 4 * sizeof(float), vertex_data);
    GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
    FbProf::NoteDraw();
    NoteRendered(dest.Texture().surface.image, dest.Texture().surface.imageSize);
    MarkBusy();
    WiiUMeas::TexUpload(size);
    return true;
}

void TextureRuntime::ClearTexture(Surface& surface, const VideoCore::TextureClear& clear) {
    if (clear.texture_level != 0) {
        return;
    }
    if (surface.IsDepth()) {
        ClearDepth(surface, clear);
        return;
    }
    DrawQuad(nullptr, {}, surface, clear.texture_rect, &clear.value.color);
}

void TextureRuntime::ClearDepth(Surface& surface, const VideoCore::TextureClear& clear) {
    // A quad rather than GX2ClearDepthStencilEx: that clears whole buffers only, and in Cemu its
    // result does not reach the depth buffer the next draw binds
    if (VideoCore::WipeLogActive()) {
        LOG_INFO(Render, "WIPE vb {} depthclear {:08x} {}x{} rect x {}-{} y {}-{} d {} s {}",
                 VideoCore::XferVblank(), surface.addr, surface.width, surface.height,
                 clear.texture_rect.left, clear.texture_rect.right, clear.texture_rect.bottom,
                 clear.texture_rect.top, clear.value.depth, clear.value.stencil);
    }
    {
        FbProf::Scope ctx_prof(FbProf::Op::CtxSwitch);
        context.MakeCurrent();
    }
    g_state_epoch++;
    const auto& rect = clear.texture_rect;
    static constexpr float vertices[] = {-1, 1, 0, 0, 1, 1, 0, 0, 1, -1, 0, 0, -1, -1, 0, 0};
    u8* vertex_data = stream.Allocate(sizeof(vertices), GX2_VERTEX_BUFFER_ALIGNMENT);
    std::memcpy(vertex_data, vertices, sizeof(vertices));
    StreamBuffer::Commit(vertex_data, sizeof(vertices), GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);

    GX2SetColorBuffer(&dummy_color, GX2_RENDER_TARGET_0);
    GX2SetDepthBuffer(&surface.DepthBuffer());
    GX2SetViewport(static_cast<float>(rect.left), static_cast<float>(rect.bottom),
                   static_cast<float>(rect.GetWidth()), static_cast<float>(rect.GetHeight()), 0.0f,
                   1.0f);
    GX2SetScissor(rect.left, rect.bottom, rect.GetWidth(), rect.GetHeight());
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);
    SetChannelMask(static_cast<GX2ChannelMask>(0));
    GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
    const bool stencil = surface.pixel_format == PixelFormat::D24S8;
    GX2SetDepthStencilControl(TRUE, TRUE, GX2_COMPARE_FUNC_ALWAYS, stencil, FALSE,
                              GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_REPLACE,
                              GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_REPLACE,
                              GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_REPLACE,
                              GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_REPLACE);
    GX2SetStencilMask(0xFF, 0xFF, clear.value.stencil, 0xFF, 0xFF, clear.value.stencil);

    depth_program.Bind();
    const Common::Vec4f value{clear.value.depth, 0.0f, 0.0f, 0.0f};
    u8* block = stream.Allocate(GX2_UNIFORM_BLOCK_ALIGNMENT, GX2_UNIFORM_BLOCK_ALIGNMENT);
    CopySwapped32(block, value.AsArray(), sizeof(value));
    StreamBuffer::Commit(block, sizeof(value), GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
    GX2SetPixelUniformBlock(depth_block, sizeof(value), block);
    GX2SetAttribBuffer(0, sizeof(vertices), 4 * sizeof(float), vertex_data);
    GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
    FbProf::NoteDraw();
    MarkBusy();
}

bool TextureRuntime::CopyTextures(Surface& source, Surface& dest,
                                  std::span<const VideoCore::TextureCopy> copies) {
    if (source.IsDepth() || dest.IsDepth()) {
        WarnOnce("depth surface copies");
        return false;
    }
    for (const auto& copy : copies) {
        if (copy.src_level != 0 || copy.dst_level != 0) {
            continue;
        }
        const Common::Rectangle<u32> src_rect{copy.src_offset.x,
                                              copy.src_offset.y + copy.extent.height,
                                              copy.src_offset.x + copy.extent.width,
                                              copy.src_offset.y};
        const Common::Rectangle<u32> dst_rect{copy.dst_offset.x,
                                              copy.dst_offset.y + copy.extent.height,
                                              copy.dst_offset.x + copy.extent.width,
                                              copy.dst_offset.y};
        DrawQuad(&source, src_rect, dest, dst_rect, nullptr, copy.dst_layer);
    }
    return true;
}

bool TextureRuntime::BlitTextures(Surface& source, Surface& dest,
                                  const VideoCore::TextureBlit& blit) {
    if (source.IsDepth() || dest.IsDepth()) {
        WarnOnce("depth surface blits");
        return false;
    }
    if (blit.src_level != 0 || blit.dst_level != 0) {
        return true;
    }
    DrawQuad(&source, blit.src_rect, dest, blit.dst_rect, nullptr);
    return true;
}

void TextureRuntime::GenerateMipmaps(Surface& surface) {
    // Surfaces have a single level for now
}

Surface::Surface(TextureRuntime& runtime_, const VideoCore::SurfaceParams& params,
                 const VideoCore::SurfaceFlagBits& initial_flag_bits)
    : SurfaceBase{params, initial_flag_bits}, runtime{&runtime_} {
    if (pixel_format == PixelFormat::Invalid) {
        return;
    }
    Allocate();
}

Surface::Surface(TextureRuntime& runtime_, const VideoCore::SurfaceBase& surface,
                 const VideoCore::Material* material)
    : SurfaceBase{surface}, runtime{&runtime_} {
    WarnOnce("custom textures");
    Allocate();
}

Surface::Surface(Surface&& o) noexcept
    : SurfaceBase{o}, runtime{o.runtime}, texture{o.texture}, color_buffer{o.color_buffer},
      depth_buffer{o.depth_buffer} {
    o.texture.surface.image = nullptr;
    o.depth_buffer.surface.image = nullptr;
}

Surface& Surface::operator=(Surface&& o) noexcept {
    if (this != &o) {
        Release();
        SurfaceBase::operator=(o);
        runtime = o.runtime;
        texture = o.texture;
        color_buffer = o.color_buffer;
        depth_buffer = o.depth_buffer;
        o.texture.surface.image = nullptr;
        o.depth_buffer.surface.image = nullptr;
    }
    return *this;
}

Surface::~Surface() {
    Release();
}

void Surface::Allocate() {
    if (IsDepth()) {
        GX2Surface& surface = depth_buffer.surface;
        surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
        surface.width = width;
        surface.height = height;
        surface.depth = 1;
        surface.mipLevels = 1;
        surface.format = pixel_format == PixelFormat::D16 ? GX2_SURFACE_FORMAT_UNORM_R16
                                                          : GX2_SURFACE_FORMAT_UNORM_R24_X8;
        surface.aa = GX2_AA_MODE1X;
        surface.use = GX2_SURFACE_USE_DEPTH_BUFFER;
        surface.tileMode = GX2_TILE_MODE_DEFAULT;
        GX2CalcSurfaceSizeAndAlignment(&surface);
        std::optional<FbProf::Scope> mem_prof(std::in_place, FbProf::Op::Memset, surface.imageSize);
        surface.image = AllocGPU(surface.imageSize, surface.alignment);
        std::memset(surface.image, 0, surface.imageSize);
        mem_prof.reset();
        FbProf::Scope flush_prof(FbProf::Op::CpuFlush, surface.imageSize);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU, surface.image, surface.imageSize);
        depth_buffer.viewMip = 0;
        depth_buffer.viewFirstSlice = 0;
        depth_buffer.viewNumSlices = 1;
        depth_buffer.depthClear = 1.0f;
        depth_buffer.stencilClear = 0;
        GX2InitDepthBufferHiZEnable(&depth_buffer, FALSE);
        GX2InitDepthBufferRegs(&depth_buffer);
        return;
    }

    const bool cube = texture_type == VideoCore::TextureType::CubeMap; // six slices, +X -X +Y -Y +Z -Z
    GX2Surface& surface = texture.surface;
    surface.dim = cube ? GX2_SURFACE_DIM_TEXTURE_CUBE : GX2_SURFACE_DIM_TEXTURE_2D;
    surface.width = width;
    surface.height = height;
    surface.depth = cube ? 6 : 1;
    surface.mipLevels = 1;
    surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    surface.aa = GX2_AA_MODE1X;
    surface.use = static_cast<GX2SurfaceUse>(GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER);
    // Linear so the CPU can upload and download with row copies
    surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    GX2CalcSurfaceSizeAndAlignment(&surface);
    std::optional<FbProf::Scope> mem_prof(std::in_place, FbProf::Op::Memset, surface.imageSize);
    surface.image = AllocGPU(surface.imageSize, surface.alignment);
    // GX2 memory is not zeroed
    std::memset(surface.image, 0, surface.imageSize);
    mem_prof.emplace(FbProf::Op::CpuFlush, surface.imageSize);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, surface.image, surface.imageSize);
    mem_prof.reset();

    texture.viewFirstMip = 0;
    texture.viewNumMips = 1;
    texture.viewFirstSlice = 0;
    texture.viewNumSlices = surface.depth;
    texture.compMap = 0x00010203;
    GX2InitTextureRegs(&texture);

    color_buffer.surface = surface;
    color_buffer.viewMip = 0;
    color_buffer.viewFirstSlice = 0;
    color_buffer.viewNumSlices = 1;
    GX2InitColorBufferRegs(&color_buffer);
}

void Surface::Release() {
    std::optional<FbProf::Scope> prof; // fbprof: surfaces with memory only (not moved-from ones)
    if (texture.surface.image || depth_buffer.surface.image)
        prof.emplace(FbProf::Op::Release);
    if (texture.surface.image || depth_buffer.surface.image) {
        // The GPU may still reference this memory
        runtime->WaitIdle(TextureRuntime::WaitRelease);
    }
    if (g_rt_flush && texture.surface.image)
        FlushIfRendered(texture); // forget it (the memory is reused)
    FreeGPU(texture.surface.image);
    FreeGPU(depth_buffer.surface.image);
    texture.surface.image = nullptr;
    depth_buffer.surface.image = nullptr;
}

void Surface::Upload(const VideoCore::BufferTextureCopy& upload,
                     const VideoCore::StagingData& staging) {
    if (IsDepth()) {
        WarnOnce("depth uploads");
        return;
    }
    static int logged_uploads = 0;
    if (logged_uploads < 6) {
        logged_uploads++;
        const u8* p = staging.mapped.data();
        u64 sum = 0;
        for (u32 i = 0; i < upload.texture_rect.GetWidth() * upload.texture_rect.GetHeight() * 4; i++) {
            sum += p[i];
        }
        LOG_INFO(Render, "GX2DBG upload byte sum {} image {}", sum, fmt::ptr(texture.surface.image));
        LOG_INFO(Render, "GX2DBG upload {}x{} level {} rect {},{}-{},{} pitch {} first {:02x}{:02x}{:02x}{:02x}",
                 width, height, upload.texture_level, upload.texture_rect.left,
                 upload.texture_rect.bottom, upload.texture_rect.right, upload.texture_rect.top,
                 texture.surface.pitch, p[0], p[1], p[2], p[3]);
    }
    if (upload.texture_level != 0 || !texture.surface.image) {
        return;
    }
    FbProf::Scope prof(FbProf::Op::TexWrite, upload.texture_rect.GetWidth() * upload.texture_rect.GetHeight() * 4);
    runtime->WaitIdle(TextureRuntime::WaitUpload);
    if (VideoCore::WipeLogActive()) {
        LOG_INFO(Render, "WIPE vb {} upload {:08x} {}x{} tiled {} rect x {}-{} y {}-{}",
                 VideoCore::XferVblank(), addr, width, height, is_tiled,
                 upload.texture_rect.left, upload.texture_rect.right, upload.texture_rect.bottom,
                 upload.texture_rect.top);
    }

    const auto& rect = upload.texture_rect;
    const u32 row_bytes = rect.GetWidth() * 4;
    u8* image = static_cast<u8*>(texture.surface.image);
    for (u32 y = 0; y < rect.GetHeight(); y++) {
        std::memcpy(image + ((rect.bottom + y) * texture.surface.pitch + rect.left) * 4,
                    staging.mapped.data() + y * row_bytes, row_bytes);
    }
    WiiUMeas::TexUpload(row_bytes * rect.GetHeight());
    FbProf::Scope flush_prof(FbProf::Op::CpuFlush, texture.surface.imageSize);
    GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_CPU_TEXTURE |
                                                 GX2_INVALIDATE_MODE_COLOR_BUFFER),
                  image, texture.surface.imageSize);
}

void Surface::UploadCustom(const VideoCore::Material* material, u32 level) {
    WarnOnce("custom textures");
}

void Surface::Download(const VideoCore::BufferTextureCopy& download,
                       const VideoCore::StagingData& staging) {
    if (IsDepth()) {
        WarnOnce("depth downloads");
        static u32 logged = 0;
        if (logged < 40) {
            logged++;
            LOG_INFO(Render, "DEPTHDL {} {:08x} {}x{} rect x {}-{} y {}-{} bytes {}",
                     VideoCore::PixelFormatAsString(pixel_format), addr, width, height,
                     download.texture_rect.left, download.texture_rect.right,
                     download.texture_rect.bottom, download.texture_rect.top,
                     staging.mapped.size());
        }
        std::memset(staging.mapped.data(), g_depth_fill, staging.mapped.size());
        return;
    }
    if (download.texture_level != 0 || !texture.surface.image) {
        return;
    }

    if (VideoCore::WipeLogActive()) {
        LOG_INFO(Render, "WIPE vb {} download {:08x} {}x{} tiled {} rect x {}-{} y {}-{}",
                 VideoCore::XferVblank(), addr, width, height, is_tiled,
                 download.texture_rect.left, download.texture_rect.right,
                 download.texture_rect.bottom, download.texture_rect.top);
    }
    // Write the colour buffer cache back to memory, wait for it, then drop stale CPU cache lines
    u8* image = static_cast<u8*>(texture.surface.image);
    GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, image, texture.surface.imageSize);
    runtime->MarkBusy();
    runtime->WaitIdle(TextureRuntime::WaitDownload);
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Readback);
    DCInvalidateRange(image, texture.surface.imageSize);

    const auto& rect = download.texture_rect;
    const u32 row_bytes = rect.GetWidth() * 4;
    for (u32 y = 0; y < rect.GetHeight(); y++) {
        std::memcpy(staging.mapped.data() + y * row_bytes,
                    image + ((rect.bottom + y) * texture.surface.pitch + rect.left) * 4,
                    row_bytes);
    }
}

void Surface::ScaleUp(u32 new_scale) {
    // Resolution scaling is not supported
}

u32 Surface::GetInternalBytesPerPixel() const {
    return IsDepth() ? VideoCore::GetFormatBytesPerPixel(pixel_format) : 4;
}

Framebuffer::Framebuffer(TextureRuntime& runtime, const VideoCore::FramebufferParams& params,
                         Surface* color_surface, Surface* depth_surface)
    : VideoCore::FramebufferParams{params} {
    if (color_surface) {
        color = color_surface->ColorBuffer();
        has_color = true;
    }
    if (depth_surface) {
        depth = depth_surface->DepthBuffer();
        has_depth = true;
    }
}

Framebuffer::~Framebuffer() = default;

Sampler::Sampler(TextureRuntime&, VideoCore::SamplerParams params) {
    GX2InitSampler(&sampler, GX2_TEX_CLAMP_MODE_CLAMP, Filter(params.min_filter));
    GX2InitSamplerXYFilter(&sampler, Filter(params.mag_filter), Filter(params.min_filter),
                           GX2_TEX_ANISO_RATIO_NONE);
    GX2InitSamplerClamping(&sampler, WrapMode(params.wrap_s), WrapMode(params.wrap_t),
                           GX2_TEX_CLAMP_MODE_CLAMP);
    // wut has no variable border colour, so pick the closest fixed one
    GX2TexBorderType border = GX2_TEX_BORDER_TYPE_TRANSPARENT_BLACK;
    if (params.border_color == 0xFF000000) {
        border = GX2_TEX_BORDER_TYPE_BLACK;
    } else if (params.border_color == 0xFFFFFFFF) {
        border = GX2_TEX_BORDER_TYPE_WHITE;
    }
    GX2InitSamplerBorderType(&sampler, border);
}

Sampler::~Sampler() = default;

} // namespace GX2
