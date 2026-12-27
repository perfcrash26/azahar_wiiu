// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// cdpmode=1 (diag): the guest FPSCR mode bits at each JitVfpCdp call (the VFP fallback of the native fast paths),
// with the time. The native VADD / VSUB / VMUL / VDIV / VMLA paths need round to nearest and LEN = STRIDE = 0
// (VCVT: round to nearest); any other mode sends every such instruction to dyncom's routine. Pure (no emulator
// state): diag/one_prof.cpp feeds it, wiiu/tests/host/core/cdp_mode_test.cpp tests it.

#pragma once

#include <cstdio>
#include <string>
#include "common/common_types.h"

namespace ArmJitPPC::CdpMode {

/// FPSCR bits 16-25 without bit 19: LEN (16-18), STRIDE (20-21), RMode (22-23), FZ (24), DN (25)
inline u32 Key(u32 fpscr) {
    return (fpscr >> 16) & 0x3f7;
}

/// LEN, STRIDE or RMode set: the native fast paths step aside (FZ / DN alone do not)
inline bool BlocksNative(u32 key) {
    return (key & 0xf7) != 0;
}

/// "rn", "rz", "rp", "rm", then "+fz", "+dn", "+len<n>", "+stride<n>"
inline std::string Name(u32 key) {
    static const char* const rmode[4] = {"rn", "rp", "rm", "rz"};
    std::string s = rmode[(key >> 6) & 3];
    if (key & 0x100)
        s += "+fz";
    if (key & 0x200)
        s += "+dn";
    if (key & 7)
        s += "+len" + std::to_string(key & 7);
    if ((key >> 4) & 3)
        s += "+stride" + std::to_string((key >> 4) & 3);
    return s;
}

class Tracker {
public:
    static constexpr u32 Slots = 8;

    void Add(u32 fpscr, u32 ticks) {
        const u32 key = Key(fpscr);
        total_calls++;
        total_ticks += ticks;
        if (BlocksNative(key)) {
            blocked_calls++;
            blocked_ticks += ticks;
        }
        for (u32 i = 0; i < Slots; i++) {
            if (used[i] && keys[i] == key) {
                calls[i]++;
                tick_sum[i] += ticks;
                return;
            }
            if (!used[i]) {
                used[i] = true;
                keys[i] = key;
                calls[i] = 1;
                tick_sum[i] = ticks;
                return;
            }
        }
        other_calls++;
    }

    /// One line (no prefix), modes by calls, then Reset()
    std::string Report(double ticks_per_ms) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "VFP fallbacks %llu in %.0f ms; with RMode / LEN / STRIDE set (native paths off) %llu "
                      "(%.1f%%) in %.0f ms; by FPSCR mode:",
                      static_cast<unsigned long long>(total_calls), total_ticks / ticks_per_ms,
                      static_cast<unsigned long long>(blocked_calls),
                      total_calls ? 100.0 * blocked_calls / total_calls : 0.0, blocked_ticks / ticks_per_ms);
        std::string out = buf;
        bool done[Slots] = {};
        for (u32 n = 0; n < Slots; n++) {
            u32 best = Slots;
            for (u32 i = 0; i < Slots; i++)
                if (used[i] && !done[i] && (best == Slots || calls[i] > calls[best]))
                    best = i;
            if (best == Slots)
                break;
            done[best] = true;
            std::snprintf(buf, sizeof(buf), " %s=%llu(%.0f ms)", Name(keys[best]).c_str(),
                          static_cast<unsigned long long>(calls[best]), tick_sum[best] / ticks_per_ms);
            out += buf;
        }
        if (other_calls)
            out += " other=" + std::to_string(other_calls);
        Reset();
        return out;
    }

    void Reset() {
        *this = Tracker{};
    }

    u64 total_calls = 0, total_ticks = 0, blocked_calls = 0, blocked_ticks = 0, other_calls = 0;
    bool used[Slots] = {};
    u32 keys[Slots] = {};
    u64 calls[Slots] = {}, tick_sum[Slots] = {};
};

} // namespace ArmJitPPC::CdpMode
