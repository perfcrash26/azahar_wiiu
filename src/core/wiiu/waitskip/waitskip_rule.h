// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// waitskip (Exp7; default on, waitskip=0 turns it off): the pure parts. Signatures of the uMovie / Mobiclip player
// busy-wait loops (FE Echoes, MH Generations: a thread that polls the player with no SVC and no sleep) found
// by masked code in the static module's text, and the rule that decides at the loop head whether the
// slice ends there. No core, no kernel: host tested (wiiu/tests/host/core/waitskip_test.cpp).

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace AzaharWiiU::WaitSkip {

/// One code word of a signature: (word & mask) == value
struct SigWord {
    std::uint32_t value;
    std::uint32_t mask;
};

struct Signature {
    const char* name;
    const SigWord* words;
    std::uint32_t count;
    std::uint32_t head;     // byte offset of the loop head (the hooked PC) from the first word
    std::uint32_t max_iter; // an idle iteration takes at most this many ticks
    // two words (indices) that are BLs to the same function (-1: none), checked after the mask
    int same_bl_a;
    int same_bl_b;
};

/// The known loops (waitskip_sigs.cpp)
const std::vector<Signature>& Signatures();

struct Match {
    const Signature* sig;
    std::uint32_t start; // guest address of the first word
    std::uint32_t head;  // guest address of the loop head
};

/// Every place in `code` (little-endian ARM words, loaded at `base`) where a signature matches
std::vector<Match> FindLoops(const std::uint8_t* code, std::size_t size, std::uint32_t base,
                             const std::vector<Signature>& sigs);
inline std::vector<Match> FindLoops(const std::vector<std::uint8_t>& code, std::uint32_t base) {
    return FindLoops(code.data(), code.size(), base, Signatures());
}

/// The hooks to install: none when the key is off (no behaviour change), else one per match
inline std::vector<Match> Plan(bool on, const std::uint8_t* code, std::size_t size, std::uint32_t base) {
    if (!on)
        return {};
    return FindLoops(code, size, base, Signatures());
}

/// A loop's state at its head, per loop instance (the thread's sp and the player object in r4)
struct LoopState {
    bool known = false;
    std::uint32_t sp = 0;
    std::uint32_t obj = 0;
    std::uint64_t last = 0;  // tick of the last arrival
    std::uint64_t prev = 0;  // ticks of the last iteration (head to head)
    bool after_skip = false; // the last arrival ended the slice: run one iteration first
};

/// An arrival at the loop head at tick `now`. True = end the slice here (the rest of its budget is counted,
/// so the core's time jumps to the next event). Rule: the iteration just finished took no more than
/// max_iter ticks and exactly as many as the one before it (the same path through the poll: nothing
/// changed); after a skip the next arrival always runs one iteration, so the guest sees what the event
/// changed. Another loop instance (sp / obj) starts over. Reads only guest ticks: deterministic.
inline bool Arrive(LoopState& s, std::uint32_t sp, std::uint32_t obj, std::uint64_t now,
                   std::uint32_t max_iter) {
    if (!s.known || s.sp != sp || s.obj != obj || now < s.last) {
        s = LoopState{true, sp, obj, now, 0, false};
        return false;
    }
    const std::uint64_t d = now - s.last;
    if (d == 0) // back at the head with nothing run (a slice ended right here): not an iteration
        return false;
    s.last = now;
    if (s.after_skip) {
        s.after_skip = false; // d = the skipped ticks (and any other thread's): not an iteration
        return false;
    }
    const bool idle = d <= max_iter && d == s.prev;
    s.prev = d;
    if (idle)
        s.after_skip = true;
    return idle;
}

} // namespace AzaharWiiU::WaitSkip
