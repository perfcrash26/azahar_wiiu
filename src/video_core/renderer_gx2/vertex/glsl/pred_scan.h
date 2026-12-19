// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <cstdint>

namespace GX2 {

/// I1 (gx2_vs_predcpu): true if a compiled R7xx vertex program has an exec-mask predicate (OP2
/// ALU with UPDATE_EXECUTE_MASK) followed by more ALU groups in the same clause: such programs
/// draw nothing on the console (gxlab kdd / vsdd, docs/gx2-facts.md). Same walk as gxlab
/// core/vsfix.cpp WalkPreds and tools/r700scan.py bin_sites (unit test: gxlab kpcgen predscan,
/// vsscan-i1). Words read as little-endian bytes: any host.
inline bool HasPredAfterSite(const void* program, std::uint32_t size) {
    const auto* b = static_cast<const std::uint8_t*>(program);
    const auto rd = [b](std::uint32_t i) {
        const std::uint8_t* p = b + 4 * i;
        return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 |
               std::uint32_t(p[3]) << 24;
    };
    const std::uint32_t nq = size / 8;
    for (std::uint32_t q = 0; q < nq; q++) {
        const std::uint32_t w0 = rd(2 * q), w1 = rd(2 * q + 1);
        if (((w1 >> 26) & 0xF) >= 8) { // ALU clause: ADDR (qwords), COUNT - 1
            const std::uint32_t addr = w0 & 0x3FFFFF, end = addr + ((w1 >> 18) & 0x7F) + 1;
            if (end > nq)
                return false;
            std::uint32_t s = addr;
            bool pred_seen = false;
            while (s < end) {
                int lit = -1;
                bool pred_in_group = false;
                while (s < end) {
                    const std::uint32_t a0 = rd(2 * s), a1 = rd(2 * s + 1);
                    s++;
                    if ((a0 & 0x1FF) == 253 && static_cast<int>((a0 >> 10) & 3) > lit)
                        lit = (a0 >> 10) & 3;
                    if (((a0 >> 13) & 0x1FF) == 253 && static_cast<int>((a0 >> 23) & 3) > lit)
                        lit = (a0 >> 23) & 3;
                    if ((a1 >> 15) & 7) { // OP3: src2
                        if ((a1 & 0x1FF) == 253 && static_cast<int>((a1 >> 10) & 3) > lit)
                            lit = (a1 >> 10) & 3;
                    } else if ((a1 >> 2) & 1) {
                        pred_in_group = true;
                    }
                    if (a0 >> 31)
                        break;
                }
                if (lit >= 0)
                    s += lit >= 2 ? 2 : 1;
                if (pred_seen)
                    return true; // a group after a predicate's group, same clause
                pred_seen = pred_in_group;
            }
        } else if ((w1 >> 21) & 1) {
            return false; // end of program
        }
    }
    return false;
}

} // namespace GX2
