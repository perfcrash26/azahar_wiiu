// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// pipedirty (the GX2 pipeline memo): PicaCore::fs_memo_dirty is set when a write changes one of
// the registers the fragment config (FSConfig) reads, or the register file is reset.

#pragma once

#include <array>
#include <utility>
#include "common/common_types.h"

namespace VideoCore::FsMemo {

/// The registers FSConfig reads, as [lo, hi) ranges: 0x40-0x1FF without the LUT index/data
/// ports (proctex 0xAF-0xB7, fog 0xE6-0xEF, lighting 0x1C5-0x1CF) and without the texture
/// units' border colour, size, LOD, address, cube addresses and format (0x81-0x82, 0x84-0x8A,
/// 0x8E, 0x91-0x92, 0x94-0x96, 0x99-0x9A, 0x9C-0x9E): FSConfig reads only their config words
inline constexpr std::pair<u32, u32> Ranges[] = {
    {0x40, 0x81}, {0x83, 0x84}, {0x8B, 0x8E}, {0x8F, 0x91}, {0x93, 0x94}, {0x97, 0x99},
    {0x9B, 0x9C}, {0x9F, 0xAF}, {0xB8, 0xE6}, {0xF0, 0x1C5}, {0x1D0, 0x200}};

inline constexpr std::array<bool, 0x200> Table = [] {
    std::array<bool, 0x200> t{};
    for (const auto& [lo, hi] : Ranges)
        for (u32 r = lo; r < hi; r++)
            t[r] = true;
    return t;
}();

constexpr bool In(u32 r) {
    return r < 0x200 && Table[r];
}

} // namespace VideoCore::FsMemo
