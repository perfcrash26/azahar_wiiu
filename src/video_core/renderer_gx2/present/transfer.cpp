// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// PICA transfers (display transfer, texture copy, memory fill) through the rasterizer cache

#include "common/logging/log.h"
#include "video_core/pica/regs_external.h"
#include "video_core/renderer_gx2/core/rasterizer.h"

namespace GX2 {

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
