// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// GPU present: the guest's display framebuffer as a GX2 texture for the app's output
// (citra_wiiu gx2_output.cpp draws it to the TV and the GamePad)

#include <gx2/mem.h>
#include "common/logging/log.h"
#include "common/wiiu_perf.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_gx2/core/rasterizer.h"

namespace GX2 {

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

} // namespace GX2
