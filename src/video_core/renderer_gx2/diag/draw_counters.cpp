// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <utility>
#include "common/hash.h"
#include "video_core/pica/regs_internal.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/renderer_gx2/diag/draw_counters.h"
#include "video_core/wiiu_meas.h"

namespace GX2 {
namespace DrawCounters {
namespace {

void RepeatHashes(const Pica::RegsInternal& regs, const Pica::ShaderSetup& setup, u64 data_hash,
                  const u8* index_source, u32 index_bytes) {
    // Fixed-function registers without the write ports (LUT, fixed attribute, uniform and
    // program uploads) and the command-buffer registers
    static constexpr std::pair<u32, u32> ranges[] = {{0x40, 0xAF}, {0xC0, 0xE6}, {0x100, 0x1C5},
                                                     {0x200, 0x232}, {0x23E, 0x2C0}};
    u64 state = 0;
    for (const auto& [lo, hi] : ranges)
        state = Common::HashCombine(state, Common::ComputeHash64(&regs.reg_array[lo], (hi - lo) * 4));
    const u64 uni = Common::HashCombine(state, Common::ComputeHash64(&setup.uniforms, sizeof(setup.uniforms)));
    u64 full = Common::HashCombine(uni, data_hash);
    if (index_source)
        full = Common::HashCombine(full, Common::ComputeHash64(index_source, index_bytes));
    WiiUMeas::DrawRepeat(state, uni, full);
}

} // namespace

void HashArray(u64& data_hash, const u8* data, u32 size) {
    data_hash = Common::HashCombine(data_hash, Common::ComputeHash64(data, size));
}

void AfterDraw(const Pica::RegsInternal& regs, const Pica::ShaderSetup& setup, u64 data_hash,
               const u8* index_source, u32 index_bytes) {
    if (WiiUMeas::g_repeat)
        RepeatHashes(regs, setup, data_hash, index_source, index_bytes);
}

} // namespace DrawCounters
} // namespace GX2
