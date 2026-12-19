// Copyright 2017 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include "common/common_types.h"
#include "common/vector_math.h"

namespace Pica::Texture {

Common::Vec3<u8> SampleETC1Subtile(u64 value, unsigned int x, unsigned int y);

/// U1: all 16 texels of a 4x4 ETC1 subtile at once (out[4 * x + y], the same values as
/// SampleETC1Subtile(value, x, y)); the block's fields and base colours are decoded once
void DecodeETC1Subtile(u64 value, Common::Vec3<u8> out[16]);

} // namespace Pica::Texture
