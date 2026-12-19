// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <array>
#include <cstdint>

// I7 gx2_fbmemo: the framebuffer lookup (RasterizerCache::GetFramebufferSurfaces) is reused while
// the PICA register words it reads, its flags and the cache generation are unchanged. Header-only
// so the x86 test (wiiu/tests/host/gx2/fbmemo_test.cpp) checks the same code.
namespace VideoCore::FbMemo {

// PICA register word indices
inline constexpr std::uint32_t OutputMerger = 0x100, DepthFormat = 0x116, ColorFormat = 0x117,
                               DepthAddress = 0x11C, ColorAddress = 0x11D, Dims = 0x11E,
                               ViewportSizeX = 0x41, ViewportSizeY = 0x43, ViewportCorner = 0x68;

using Key = std::array<std::uint32_t, 9>;

/// The words the lookup reads: shadow mode (fragment operation mode), target formats, addresses
/// and size, viewport. Flip and the rest of the rasterizer state are read live on a hit.
inline Key Narrow(const std::uint32_t* w) {
    return {w[OutputMerger] & 3u, w[DepthFormat],   w[ColorFormat],
            w[DepthAddress],      w[ColorAddress],  w[Dims] & 0x3FFFFFu,
            w[ViewportSizeX],     w[ViewportSizeY], w[ViewportCorner]};
}

/// The stored lookup is still valid: same key, same flags, no cache change (generation) since
struct Stamp {
    std::uint64_t gen = ~0ULL;
    bool color = false, depth = false;
    std::uint32_t scale = 0;
    Key key{};

    bool Same(const Key& k, bool c, bool d, std::uint32_t s, std::uint64_t g) const {
        return gen == g && color == c && depth == d && scale == s && key == k;
    }
    void Set(const Key& k, bool c, bool d, std::uint32_t s, std::uint64_t g) {
        key = k;
        color = c;
        depth = d;
        scale = s;
        gen = g;
    }
};

} // namespace VideoCore::FbMemo
