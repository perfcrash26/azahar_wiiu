// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include "common/settings.h"
#include "common/wiiu_perf.h"
#include "common/color.h"
#include "common/logging/log.h"
#include "core/core.h"
#include "core/memory.h"
#include "video_core/gpu.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_gx2/core/rasterizer.h"
#include "video_core/renderer_gx2/core/renderer_gx2.h"
#include "video_core/wiiu/fbprof.h"
#include <optional>

namespace GX2 {

RendererGX2::RendererGX2(Core::System& system, Pica::PicaCore& pica_, Frontend::EmuWindow& window)
    : VideoCore::RendererBase{system, window, nullptr}, memory{system.Memory()}, pica{pica_},
      rasterizer{std::make_unique<RasterizerGX2>(memory, pica, system.CustomTexManager(), *this)} {}

RendererGX2::~RendererGX2() = default;

VideoCore::RasterizerInterface* RendererGX2::Rasterizer() {
    return rasterizer.get();
}

namespace {
bool gpu_present = false;
}

void RendererGX2::SetGpuPresent(bool enable) {
    gpu_present = enable;
}

bool RendererGX2::GpuPresent() {
    return gpu_present;
}

// P5 frameskip: draw 1 of every frameskip + 1 frames (0 = all)
static u32 frameskip = 0;
void RendererGX2::SetFrameskip(u32 frames) {
    frameskip = frames;
}

u64 RendererGX2::DrawCount() const noexcept {
    return rasterizer->DrawCount();
}

void RendererGX2::SwapBuffers() {
    static int crumbs = 0;
    if (++crumbs <= 10) {
        LOG_INFO(Render, "CRUMB SwapBuffers {}", crumbs);
    }
    FbProf::FrameTick(); // fbprof (diag): the GPU thread's FBPROF window, after each PERF report
    system.perf_stats->StartSwap();
    // The game frame on the top screen was skipped (drew nothing): keep showing the last drawn
    // one, as its framebuffer is an older one of the game's buffers. A checkpoint's readback
    // still happens. PICA counts the frames at the game's buffer swaps (GPU::SetBufferSwap).
    pica.frameskip = frameskip;
    if ((pica.shown_frame_skipped || pica.ffwd) && !cpu_screens_requested) {
        // Fast-forward runs for many frames, and the surfaces behind the last shown screens can be
        // freed meanwhile: the frontend would read a dead GX2Texture (garbage size)
        if (pica.ffwd)
            gpu_screens = {};
        rasterizer->TickFrame();
        system.perf_stats->EndSwap();
        EndFrame();
        return;
    }
    const auto& regs_lcd = pica.regs_lcd;
    std::optional<FbProf::Scope> present_prof(std::in_place, FbProf::Op::Present);
    for (u32 i = 0; i < 3; i++) {
        // The right-eye top screen (i == 1) is only shown in stereo modes; with 3D off the copy-out
        // of it is wasted (a third of the per-frame readback)
        if (i == 1 && Settings::values.render_3d.GetValue() == Settings::StereoRenderOption::Off)
            continue;
        const u32 fb_id = i == 2 ? 1 : 0;
        const auto color_fill = fb_id == 0 ? regs_lcd.color_fill_top : regs_lcd.color_fill_bottom;
        gpu_screens[i] = {};
        if (gpu_present && !color_fill.is_enabled) {
            const auto& framebuffer = pica.regs.framebuffer_config[fb_id];
            const PAddr addr = framebuffer.active_fb == 0 ? framebuffer.address_left1
                                                          : framebuffer.address_left2;
            const u32 pixel_stride = framebuffer.stride / Pica::BytesPerPixel(framebuffer.color_format);
            // Rows shorter than the screen (MK7/NSMB2 park a screen on a 180-pixel RGBA8 buffer):
            // nothing showable, and the CPU path would read the GPU surface back every frame
            if (pixel_stride < framebuffer.width && !cpu_screens_requested) {
                auto& info = screen_infos[i];
                if (info.width != 240 || info.height != framebuffer.height) {
                    info.width = 240;
                    info.height = framebuffer.height;
                    info.pixels.assign(240 * info.height * 4, 0);
                } else {
                    std::fill(info.pixels.begin(), info.pixels.end(), 0);
                }
                continue;
            }
            const GX2Texture* texture = nullptr;
            Common::Rectangle<u32> rect;
            if (rasterizer->AccelerateDisplay(framebuffer, addr, pixel_stride, &texture, &rect)) {
                gpu_screens[i] = {texture, rect};
                if (!cpu_screens_requested)
                    continue; // no readback this frame
            }
        }
        LoadFBToScreenInfo(i, color_fill);
    }
    present_prof.reset();
    cpu_screens_requested = false;
    rasterizer->TickFrame();
    system.perf_stats->EndSwap();
    EndFrame();
}

void RendererGX2::LoadFBToScreenInfo(int i, const Pica::ColorFill& color_fill) {
    // The whole copy-out: GPU flush, detile and conversion to the RGBA8 screen
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Readback);
    const u32 fb_id = i == 2 ? 1 : 0;
    const auto& framebuffer = pica.regs.framebuffer_config[fb_id];
    auto& info = screen_infos[i];

    const PAddr framebuffer_addr =
        framebuffer.active_fb == 0 ? framebuffer.address_left1 : framebuffer.address_left2;
    const s32 bpp = Pica::BytesPerPixel(framebuffer.color_format);
    const s32 pixel_stride = framebuffer.stride / bpp;

    // Bring the GPU's copy of the display framebuffer back to emulated memory
    rasterizer->FlushRegion(framebuffer_addr, framebuffer.stride * framebuffer.height);
    const u8* framebuffer_data = memory.GetPhysicalPointer(framebuffer_addr);

    info.height = framebuffer.height;
    info.width = pixel_stride;
    info.pixels.resize(info.width * info.height * 4);

    for (u32 y = 0; y < info.height; y++) {
        for (u32 x = 0; x < info.width; x++) {
            const u8* pixel = framebuffer_data + (y * pixel_stride + pixel_stride - x) * bpp;
            Common::Vec4 color = [&] {
                if (color_fill.is_enabled) {
                    return Common::Vec4<u8>(color_fill.color_r, color_fill.color_g,
                                            color_fill.color_b, 255);
                }

                switch (framebuffer.color_format) {
                case Pica::PixelFormat::RGBA8:
                    return Common::Color::DecodeRGBA8(pixel);
                case Pica::PixelFormat::RGB8:
                    return Common::Color::DecodeRGB8(pixel);
                case Pica::PixelFormat::RGB565:
                    return Common::Color::DecodeRGB565(pixel);
                case Pica::PixelFormat::RGB5A1:
                    return Common::Color::DecodeRGB5A1(pixel);
                case Pica::PixelFormat::RGBA4:
                    return Common::Color::DecodeRGBA4(pixel);
                }
                UNREACHABLE();
            }();
            const u32 output_offset = (x * info.height + y) * 4;
            u8* dest = info.pixels.data() + output_offset;
            std::memcpy(dest, color.AsArray(), sizeof(color));
        }
    }
}

} // namespace GX2
