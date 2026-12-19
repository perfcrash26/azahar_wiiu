// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The rasterizer cache's lookup memos (Wii U): fbmemo / I7 gx2_fbmemo (GetFramebufferSurfaces) and
// invmemo (InvalidateRegion). Member templates of RasterizerCache, included by rasterizer_cache.h;
// each has one hook there. The key words and their stamp are in fb_memo.h (host tested).

#pragma once

#include <cstring>
#include <optional>
#include "core/wiiu/pagemarks/write_map.h"
#include "video_core/pica/regs_internal.h"
#include "video_core/rasterizer_cache/rasterizer_cache_base.h"
#include "video_core/rasterizer_cache/surface_base.h"
#include "video_core/wiiu_meas.h"

namespace VideoCore {

/// I7 gx2_fbmemo: the register words GetFramebufferSurfaces reads (shadow mode, target formats,
/// addresses, size, viewport); flip and the rest of the rasterizer state are read live on a hit
inline FbMemo::Key FbMemoNarrow(const u32* w) {
    constexpr u32 om = PICA_REG_INDEX(framebuffer.output_merger);
    constexpr u32 df = PICA_REG_INDEX(framebuffer.framebuffer.depth_format);
    constexpr u32 cf = PICA_REG_INDEX(framebuffer.framebuffer.color_format);
    constexpr u32 da = PICA_REG_INDEX(framebuffer.framebuffer.depth_buffer_address);
    constexpr u32 ca = PICA_REG_INDEX(framebuffer.framebuffer.color_buffer_address);
    constexpr u32 vx = PICA_REG_INDEX(rasterizer.viewport_size_x);
    constexpr u32 vy = PICA_REG_INDEX(rasterizer.viewport_size_y);
    constexpr u32 vc = PICA_REG_INDEX(rasterizer.viewport_corner);
    static_assert(om == FbMemo::OutputMerger && df == FbMemo::DepthFormat && cf == FbMemo::ColorFormat &&
                  da == FbMemo::DepthAddress && ca == FbMemo::ColorAddress && ca + 1 == FbMemo::Dims);
    static_assert(vx == FbMemo::ViewportSizeX && vy == FbMemo::ViewportSizeY && vc == FbMemo::ViewportCorner);
    return FbMemo::Narrow(w);
}

template <class T>
std::optional<FramebufferHelper<T>> RasterizerCache<T>::FbMemoFind(bool using_color_fb,
                                                                   bool using_depth_fb,
                                                                   const FbMemo::Key& key_now) {
    if (!g_fb_memo) {
        return std::nullopt;
    }
    // fbmemo: same registers and flags as the last lookup, no cache change since. I7 gx2_fbmemo:
    // only the words the lookup reads (FbMemoNarrow) instead of regs 0x40-0x7F + 0x100-0x13F
    const u32* reg_words = regs.reg_array.data();
    const bool narrow = g_fb_memo_narrow;
    const auto& stamp = fb_memo.stamp;
    const bool gen_same = stamp.gen == g_cache_gen;
    const bool flags_same = stamp.color == using_color_fb && stamp.depth == using_depth_fb &&
                            stamp.scale == resolution_scale_factor;
    const auto broad_same = [&] {
        return flags_same &&
               std::memcmp(fb_memo.raster.data(), reg_words + 0x40, sizeof(fb_memo.raster)) == 0 &&
               std::memcmp(fb_memo.fb.data(), reg_words + 0x100, sizeof(fb_memo.fb)) == 0;
    };
    if (narrow ? stamp.Same(key_now, using_color_fb, using_depth_fb, resolution_scale_factor, g_cache_gen)
               : gen_same && broad_same()) {
        if (WiiUMeas::g_lookmeas) [[unlikely]]
            WiiUMeas::g_look.fb_hits++;
        return FramebufferHelper<T>{this, &slot_framebuffers[fb_memo.fb_id],
                                    regs.framebuffer.framebuffer.IsFlipped(), regs.rasterizer,
                                    fb_memo.rect};
    }
    return std::nullopt;
}

template <class T>
void RasterizerCache<T>::FbMemoStore(FramebufferId fb_id, const Common::Rectangle<u32>& fb_rect,
                                     const FbMemo::Key& key_now, bool using_color_fb,
                                     bool using_depth_fb) {
    const u32* reg_words = regs.reg_array.data();
    fb_memo.fb_id = fb_id;
    fb_memo.rect = fb_rect;
    std::memcpy(fb_memo.raster.data(), reg_words + 0x40, sizeof(fb_memo.raster));
    std::memcpy(fb_memo.fb.data(), reg_words + 0x100, sizeof(fb_memo.fb));
    fb_memo.stamp.Set(key_now, using_color_fb, using_depth_fb, resolution_scale_factor, g_cache_gen);
}

template <class T>
bool RasterizerCache<T>::InvMemoHit(PAddr addr, u32 size, SurfaceId region_owner_id, u64 gen_in) {
    // invmemo: the same draw target again with no cache change since: nothing to do (the
    // backstop check still runs)
    if (g_inv_memo && region_owner_id) {
        for (const auto& m : last_invalidate) {
            if (m.gen == gen_in && m.addr == addr && m.size == size && m.owner == region_owner_id) {
                VideoCore::GpuWriteMap::CheckDirty(addr, size);
                return true;
            }
        }
    }
    return false;
}

template <class T>
void RasterizerCache<T>::InvMemoStore(PAddr addr, u32 size, SurfaceId region_owner_id, u64 gen_in,
                                      bool removed) {
    if (!g_inv_memo || !region_owner_id) {
        return;
    }
    // Keep the other entry if this call can't have changed what it depends on: it was current
    // at entry, the intervals don't overlap and no surface was removed
    const auto same = [&](const InvalidateMemo& m) {
        return m.addr == addr && m.size == size && m.owner == region_owner_id;
    };
    const auto newer = [](const InvalidateMemo& a, const InvalidateMemo& b) {
        return a.gen != ~0ULL && (b.gen == ~0ULL || a.gen > b.gen);
    };
    // Replace this target's own entry, else the older one
    const u32 k = same(last_invalidate[0])   ? 1
                  : same(last_invalidate[1]) ? 0
                  : newer(last_invalidate[0], last_invalidate[1]) ? 0
                                                                  : 1;
    auto& keep = last_invalidate[k];
    auto& slot = last_invalidate[k ^ 1];
    const bool disjoint = keep.addr + keep.size <= addr || addr + size <= keep.addr;
    keep.gen = keep.gen == gen_in && disjoint && !removed ? g_cache_gen : ~0ULL;
    slot = {addr, size, region_owner_id, g_cache_gen};
}

} // namespace VideoCore
