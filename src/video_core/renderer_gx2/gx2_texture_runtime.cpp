// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstring>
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
#include "video_core/renderer_gx2/gx2_texture_runtime.h"
#include "video_core/wiiu_meas.h"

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
    WarnOnce("format reinterpretation");
    return false;
}

bool g_rt_flush = false;
bool g_exp_uniskip = false, g_exp_funiskip = false, g_exp_lutskip = false, g_exp_cpuvsskip = false;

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
                              const Common::Vec4f* fill_color) {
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
    context.MakeCurrent();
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

    GX2SetColorBuffer(&dest.ColorBuffer(), GX2_RENDER_TARGET_0);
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
    NoteRendered(dest.Texture().surface.image, dest.Texture().surface.imageSize);
    MarkBusy();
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
    context.MakeCurrent();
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
        DrawQuad(&source, src_rect, dest, dst_rect, nullptr);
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
        surface.image = AllocGPU(surface.imageSize, surface.alignment);
        std::memset(surface.image, 0, surface.imageSize);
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

    if (texture_type == VideoCore::TextureType::CubeMap) {
        WarnOnce("cube maps");
    }
    GX2Surface& surface = texture.surface;
    surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    surface.width = width;
    surface.height = height;
    surface.depth = 1;
    surface.mipLevels = 1;
    surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    surface.aa = GX2_AA_MODE1X;
    surface.use = static_cast<GX2SurfaceUse>(GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER);
    // Linear so the CPU can upload and download with row copies
    surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    GX2CalcSurfaceSizeAndAlignment(&surface);
    surface.image = AllocGPU(surface.imageSize, surface.alignment);
    // GX2 memory is not zeroed
    std::memset(surface.image, 0, surface.imageSize);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, surface.image, surface.imageSize);

    texture.viewFirstMip = 0;
    texture.viewNumMips = 1;
    texture.viewFirstSlice = 0;
    texture.viewNumSlices = 1;
    texture.compMap = 0x00010203;
    GX2InitTextureRegs(&texture);

    color_buffer.surface = surface;
    color_buffer.viewMip = 0;
    color_buffer.viewFirstSlice = 0;
    color_buffer.viewNumSlices = 1;
    GX2InitColorBufferRegs(&color_buffer);
}

void Surface::Release() {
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
        std::memset(staging.mapped.data(), 0, staging.mapped.size());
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
