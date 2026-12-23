// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// streammb=N (Exp7 MHST data pass, default 8 = as before): the size of the rasterizer's stream buffer
// (vertex / index / uniform copies). When it wraps, StreamBuffer::Allocate waits for the GPU to go
// idle (GX2DrawDone). Read once, when the rasterizer is created. Tested by host gx2/census_test.cpp.

#include <cstdint>

namespace GX2 {

constexpr std::uint32_t kStreamBufferMiB = 8;

/// The key's MiB (anything outside 4..64, or not a number = 0, gives the default) in bytes
constexpr std::uint32_t StreamBufferBytes(long mib) {
    return static_cast<std::uint32_t>((mib >= 4 && mib <= 64) ? mib : kStreamBufferMiB) << 20;
}

inline std::uint32_t g_stream_buffer_bytes = StreamBufferBytes(kStreamBufferMiB);

} // namespace GX2
