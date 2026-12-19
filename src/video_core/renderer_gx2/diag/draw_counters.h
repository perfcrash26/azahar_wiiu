// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// Measurement counters of hardware-vertex draws (meas measrep=1: repeat-draw hashes). Measurement
// only: one call each from vertex/, nothing here changes a draw.

#include "common/common_types.h"

namespace Pica {
struct RegsInternal;
struct ShaderSetup;
} // namespace Pica

namespace GX2 {
namespace DrawCounters {

/// measrep: the copied vertex data into the draw's data hash
void HashArray(u64& data_hash, const u8* data, u32 size);

/// After the draw: measrep (repeat hashes)
void AfterDraw(const Pica::RegsInternal& regs, const Pica::ShaderSetup& setup, u64 data_hash,
               const u8* index_source, u32 index_bytes);

} // namespace DrawCounters
} // namespace GX2
