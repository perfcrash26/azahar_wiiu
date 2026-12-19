// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <boost/icl/interval_set.hpp>
#include "video_core/rasterizer_cache/surface_params.h"
#include "video_core/rasterizer_cache/utils.h"

namespace VideoCore {

using SurfaceRegions = boost::icl::interval_set<PAddr, std::less, SurfaceInterval>;

/// invmemo (battery key): RasterizerCache::InvalidateRegion skips a call identical to the last
/// region-owner call when nothing in the cache changed since (exact: that call is a no-op).
/// g_cache_gen counts every change the call depends on: surface valid regions, registration,
/// dirty regions (GPU thread only, as the cache itself)
extern bool g_inv_memo;
/// fbmemo (battery key): GetFramebufferSurfaces reuses the previous draw's framebuffer when the
/// rasterizer + framebuffer registers, the flags and g_cache_gen are unchanged (exact: the lookup
/// is a function of those)
extern bool g_fb_memo;
/// I7 gx2_fbmemo (stable name; 0 = the fbmemo key before I7: all of PICA regs 0x40-0x7F and
/// 0x100-0x13F): the memo key is only what the lookup reads, the target words (0x100 mode for
/// shadow, 0x116-0x117 formats, 0x11C-0x11E addresses + size) and the viewport (0x41, 0x43, 0x68).
/// Read per lookup: a run-time switch takes effect at the next draw.
extern bool g_fb_memo_narrow;
inline u64 g_cache_gen = 0;

struct Material;

enum class SurfaceFlagBits : u32 {
    Registered = 1 << 0,   ///< Surface is registed in the rasterizer cache.
    Picked = 1 << 1,       ///< Surface has been picked when searching for a match.
    Tracked = 1 << 2,      ///< Surface is part of a texture cube and should be tracked.
    Custom = 1 << 3,       ///< Surface texture has been replaced with a custom texture.
    ShadowSource = 1 << 4, ///< Surface is used as a shadow source.
    RenderTarget = 1 << 5, ///< Surface was a render target.
};
DECLARE_ENUM_FLAG_OPERATORS(SurfaceFlagBits);

class SurfaceBase : public SurfaceParams {
public:
    SurfaceBase(const SurfaceParams& params, const SurfaceFlagBits& initial_flag_bits);
    ~SurfaceBase();

    /// Returns true when this surface can be used to fill the fill_interval of dest_surface
    bool CanFill(const SurfaceParams& dest_surface, SurfaceInterval fill_interval) const;

    /// Returns true when surface can validate copy_interval of dest_surface
    bool CanCopy(const SurfaceParams& dest_surface, SurfaceInterval copy_interval) const;

    /// Returns the region of the biggest valid rectange within interval
    SurfaceInterval GetCopyableInterval(const SurfaceParams& params) const;

    /// Returns the clear value used to validate another surface from this fill surface
    ClearValue MakeClearValue(PAddr copy_addr, PixelFormat dst_format);

    /// Returns the internal surface extent.
    Extent RealExtent(bool scaled = true) const;

    /// Returns true if the surface contains a custom material with a normal map.
    bool HasNormalMap() const noexcept;

    bool Overlaps(PAddr overlap_addr, std::size_t overlap_size) const noexcept {
        const PAddr overlap_end = overlap_addr + static_cast<PAddr>(overlap_size);
        return addr < overlap_end && overlap_addr < end;
    }

    u64 ModificationTick() const noexcept {
        return modification_tick;
    }

    bool IsCustom() const noexcept {
        return True(flags & SurfaceFlagBits::Custom) && custom_format != CustomPixelFormat::Invalid;
    }

    bool IsRegionValid(SurfaceInterval interval) const {
        return invalid_regions.find(interval) == invalid_regions.end();
    }

    void MarkValid(SurfaceInterval interval) {
        g_cache_gen++;
        invalid_regions.erase(interval);
        modification_tick++;
        valid_gen++; // texskip: any way the texture got new contents
    }

    void MarkInvalid(SurfaceInterval interval) {
        g_cache_gen++;
        invalid_regions.insert(interval);
        modification_tick++;
    }

    bool IsFullyInvalid() const {
        auto interval = GetInterval();
        return *invalid_regions.equal_range(interval).first == interval;
    }

private:
    /// Returns the fill buffer value starting from copy_addr
    std::array<u8, 4> MakeFillBuffer(PAddr copy_addr);

public:
    SurfaceFlagBits flags{};
    const Material* material = nullptr;
    SurfaceRegions invalid_regions;
    u32 fill_size = 0;
    std::array<u8, 4> fill_data{};
    u64 modification_tick = 1;
    /// texskip (G1): bumped by every MarkValid (upload, copy, reinterpretation, render-target write). An
    /// upload records the guest bytes' hash with the value MarkValid will leave; a later re-upload of the
    /// same range with the same hash and no MarkValid since leaves the texture as it is
    u64 valid_gen = 0;
    PAddr skip_addr = 0, skip_end = 0;
    u64 skip_hash = 0, skip_gen = ~0ull;
};

} // namespace VideoCore
