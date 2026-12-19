// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <span>
#include <vector>
#include <gx2/context.h>
#include <gx2/sampler.h>
#include <gx2/shaders.h>
#include <gx2/surface.h>
#include <gx2/texture.h>
#include "video_core/rasterizer_cache/framebuffer_base.h"
#include "video_core/rasterizer_cache/rasterizer_cache_base.h"
#include "video_core/rasterizer_cache/surface_base.h"
#include "video_core/renderer_gx2/core/util.h"

namespace VideoCore {
struct Material;
class RendererBase;
} // namespace VideoCore

namespace GX2 {

class Surface;

/// rtflush=1 (NSMB2 wipe strip): GX2 colour writes sit in the CB cache until flushed, and a
/// texture fetch from that surface reads memory. Real hardware then samples stale rows for the
/// last tiles drawn (Cemu is coherent). NoteRendered() records a colour target;
/// FlushIfRendered() writes it back and drops stale texture lines before it is sampled.
void NoteRendered(void* image, u32 size);
void FlushIfRendered(const GX2Texture& texture);

/// The GX2 context the backend draws with. SDL keeps its own and restores it before each of its
/// draws, so every backend entry point that records GPU commands calls MakeCurrent() first.
class Context {
public:
    Context();
    ~Context();

    void MakeCurrent();

private:
    GX2ContextState* state{};
};

/**
 * Provides texture manipulation functions to the rasterizer cache.
 * Every colour surface is RGBA8 in a linear GX2 surface, so uploads and downloads are row copies.
 */
class TextureRuntime {
    friend class Surface;

public:
    explicit TextureRuntime(VideoCore::RendererBase& renderer, Context& context,
                            StreamBuffer& stream);
    ~TextureRuntime();

    u64 GetResourceTick();
    u64 GetResourceFreeTick() {
        return GetResourceTick();
    }

    void Finish();
    bool NeedsConversion(const Surface& surface) const;
    VideoCore::StagingData FindStaging(u32 size, bool upload);

    bool Reinterpret(Surface& source, Surface& dest, const VideoCore::TextureCopy& copy);
    void ClearTexture(Surface& surface, const VideoCore::TextureClear& clear);
    bool CopyTextures(Surface& source, Surface& dest,
                      std::span<const VideoCore::TextureCopy> copies);
    bool CopyTextures(Surface& source, Surface& dest, const VideoCore::TextureCopy& copy) {
        return CopyTextures(source, dest, std::array{copy});
    }
    bool BlitTextures(Surface& source, Surface& dest, const VideoCore::TextureBlit& blit);
    void GenerateMipmaps(Surface& surface);

    /// etcgpu: decodes ETC1 (alpha: ETC1A4) tiles of width x height pixels into rect of dest on
    /// the GPU. False when it can't (no shader, partial rows): the caller decodes on the CPU.
    bool DecodeEtcOnGpu(Surface& dest, const Common::Rectangle<u32>& rect, u32 width, u32 height,
                        bool alpha, std::span<const u8> data);

    /// gx2_texdecode (I2): decodes a whole level-0 texture of a non-ETC format (texture/texdec.h) from
    /// its guest bytes into rect of dest on the GPU. False when it can not (key off, format, partial
    /// rows, too big): the caller decodes on the CPU (the path before I2).
    bool DecodeOnGpu(Surface& dest, const Common::Rectangle<u32>& rect, u32 width, u32 height,
                     VideoCore::PixelFormat format, std::span<const u8> data);

    /// Waits for the GPU before the CPU touches memory it may still be reading or writing.
    /// Waits for the GPU when it may be busy. site: who waits (meas=1 counts the real waits)
    enum WaitSite : u32 { WaitOther, WaitUpload, WaitLut, WaitRelease, WaitDownload, WaitSiteCount };
    void WaitIdle(WaitSite site = WaitOther);

    /// Records that GPU work was queued since the last WaitIdle().
    void MarkBusy() {
        gpu_busy = true;
    }

private:
    /// Writes the clear depth/stencil into a rectangle of a depth surface.
    void ClearDepth(Surface& surface, const VideoCore::TextureClear& clear);

    /// Draws src_rect of source (or a solid colour when source is null) into dst_rect of dest.
    bool ReinterpretD24S8(Surface& source, Surface& dest, const VideoCore::TextureCopy& copy);
    void DrawQuad(const Surface* source, const Common::Rectangle<u32>& src_rect, Surface& dest,
                  const Common::Rectangle<u32>& dst_rect, const Common::Vec4f* fill_color,
                  u32 layer = 0); // layer: the face of a cube map

    VideoCore::RendererBase& renderer;
    Context& context;
    StreamBuffer& stream;
    Program copy_program;
    Program fill_program;
    Program depth_program;
    Program etc_program;
    s32 etc_sampler{};
    s32 etc_block{};
    bool etc_tried{};
    Program texdec_program; // gx2_texdecode
    s32 texdec_sampler{};
    s32 texdec_block{};
    bool texdec_tried{};
    // reinterp: D24S8 depth read as an RGBA8 texture (Pokemon OR), see Reinterpret
    Program d24_program;
    s32 d24_sampler{};
    bool d24_tried{};
    GX2Texture d24_texture{};
    GX2Texture d24_bytes{}; // RGBA8 view of d24_texture's image
    s32 d24_block{};
    s32 copy_sampler{};
    s32 fill_block{};
    s32 depth_block{};
    GX2ColorBuffer dummy_color{};
    GX2Sampler linear_sampler{};
    GX2Sampler nearest_sampler{};
    std::vector<u8> staging_buffer;
    bool gpu_busy{};
};

class Surface : public VideoCore::SurfaceBase {
public:
    explicit Surface(TextureRuntime& runtime, const VideoCore::SurfaceParams& params,
                     const VideoCore::SurfaceFlagBits& initial_flag_bits = {});
    explicit Surface(TextureRuntime& runtime, const VideoCore::SurfaceBase& surface,
                     const VideoCore::Material* material);
    ~Surface();

    Surface(const Surface&) = delete;
    Surface& operator=(const Surface&) = delete;
    Surface(Surface&& o) noexcept;
    Surface& operator=(Surface&& o) noexcept;

    void Upload(const VideoCore::BufferTextureCopy& upload, const VideoCore::StagingData& staging);
    void UploadCustom(const VideoCore::Material* material, u32 level);
    void Download(const VideoCore::BufferTextureCopy& download,
                  const VideoCore::StagingData& staging);
    void ScaleUp(u32 new_scale);
    u32 GetInternalBytesPerPixel() const;

    [[nodiscard]] bool IsDepth() const noexcept {
        return type == VideoCore::SurfaceType::Depth ||
               type == VideoCore::SurfaceType::DepthStencil;
    }

    [[nodiscard]] const GX2Texture& Texture() const noexcept {
        return texture;
    }

    [[nodiscard]] GX2ColorBuffer& ColorBuffer() noexcept {
        return color_buffer;
    }

    [[nodiscard]] GX2DepthBuffer& DepthBuffer() noexcept {
        return depth_buffer;
    }

private:
    void Allocate();
    void Release();

    TextureRuntime* runtime{};
    GX2Texture texture{};
    GX2ColorBuffer color_buffer{};
    GX2DepthBuffer depth_buffer{};
};

/// Holds copies of the GX2 buffer descriptors: surfaces move inside the cache's slot vector, but
/// the memory the descriptors point at does not.
class Framebuffer : public VideoCore::FramebufferParams {
public:
    explicit Framebuffer(TextureRuntime& runtime, const VideoCore::FramebufferParams& params,
                         Surface* color, Surface* depth_stencil);
    ~Framebuffer();

    Framebuffer(const Framebuffer&) = delete;
    Framebuffer& operator=(const Framebuffer&) = delete;
    Framebuffer(Framebuffer&& o) noexcept = default;
    Framebuffer& operator=(Framebuffer&& o) noexcept = default;

    [[nodiscard]] u32 Scale() const noexcept {
        return 1;
    }

    [[nodiscard]] const GX2ColorBuffer* Color() const noexcept {
        return has_color ? &color : nullptr;
    }

    [[nodiscard]] const GX2DepthBuffer* Depth() const noexcept {
        return has_depth ? &depth : nullptr;
    }

private:
    GX2ColorBuffer color{};
    GX2DepthBuffer depth{};
    bool has_color{};
    bool has_depth{};
};

class Sampler {
public:
    explicit Sampler(TextureRuntime&, VideoCore::SamplerParams params);
    ~Sampler();

    Sampler(const Sampler&) = delete;
    Sampler& operator=(const Sampler&) = delete;
    Sampler(Sampler&&) = default;
    Sampler& operator=(Sampler&&) = default;

    [[nodiscard]] const GX2Sampler& Handle() const noexcept {
        return sampler;
    }

private:
    GX2Sampler sampler{};
};

class DebugScope {
public:
    template <typename... T>
    explicit DebugScope(TextureRuntime&, Common::Vec4f, fmt::format_string<T...>, T...) {}
    explicit DebugScope(TextureRuntime&, Common::Vec4f, std::string_view) {}
};

struct Traits {
    using Runtime = GX2::TextureRuntime;
    using Sampler = GX2::Sampler;
    using Surface = GX2::Surface;
    using Framebuffer = GX2::Framebuffer;
    using DebugScope = GX2::DebugScope;
};

using RasterizerCache = VideoCore::RasterizerCache<Traits>;

} // namespace GX2
