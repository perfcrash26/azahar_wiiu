// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <memory>
#include <vector>
#include <gx2/texture.h>
#include "common/math_util.h"
#include "video_core/renderer_base.h"

namespace Core {
class System;
}

namespace Memory {
class MemorySystem;
}

namespace Pica {
class PicaCore;
union ColorFill;
} // namespace Pica

namespace GX2 {

class RasterizerGX2;

/// One 3DS screen as RGBA8, rotated like SwRenderer::ScreenInfo (width = 240 rows of the panel).
struct ScreenInfo {
    u32 width;
    u32 height;
    std::vector<u8> pixels;
};

/// A screen still on the GPU (GPU present): the display framebuffer's GX2 surface and the
/// screen's rectangle in it (portrait, as the 3DS stores it). texture == nullptr: use ScreenInfo.
struct GpuScreen {
    const GX2Texture* texture = nullptr;
    Common::Rectangle<u32> rect;
};

/**
 * Renders with GX2 and hands the finished screens to the frontend as RGBA8 pixels, like the
 * software renderer does: at swap time the display framebuffers are flushed from the GPU
 * surfaces back to emulated memory and read from there.
 */
class RendererGX2 : public VideoCore::RendererBase {
public:
    explicit RendererGX2(Core::System& system, Pica::PicaCore& pica, Frontend::EmuWindow& window);
    ~RendererGX2() override;

    [[nodiscard]] VideoCore::RasterizerInterface* Rasterizer() override;

    [[nodiscard]] const ScreenInfo& Screen(VideoCore::ScreenId id) const noexcept {
        return screen_infos[static_cast<u32>(id)];
    }

    void SwapBuffers() override;
    void TryPresent(int timeout_ms, bool is_secondary) override {}

    /// GPU present (opt-in): screens stay on the GPU and the frontend draws the surfaces
    /// directly; no readback except for frames that asked for CPU screens (hash checkpoints).
    static void SetGpuPresent(bool enable);
    static bool GpuPresent();
    static void SetFrameskip(u32 frames);
    /// The next SwapBuffers also fills the CPU screens (ScreenInfo)
    void RequestCpuScreens() {
        cpu_screens_requested = true;
    }
    [[nodiscard]] const GpuScreen& GpuScreenInfo(VideoCore::ScreenId id) const noexcept {
        return gpu_screens[static_cast<u32>(id)];
    }
    /// The rasterizer's draws so far (RasterizerGX2::DrawCount)
    [[nodiscard]] u64 DrawCount() const noexcept;

private:
    void LoadFBToScreenInfo(int i, const Pica::ColorFill& color_fill);

    Memory::MemorySystem& memory;
    Pica::PicaCore& pica;
    std::unique_ptr<RasterizerGX2> rasterizer;
    std::array<ScreenInfo, 3> screen_infos{};
    std::array<GpuScreen, 3> gpu_screens{};
    bool cpu_screens_requested = false;
};

} // namespace GX2
