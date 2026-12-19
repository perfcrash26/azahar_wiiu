// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <array>
#include "common/common_types.h"
#include "common/wiiu_perf.h"

/// What the guest last asked of the system, for GuestThreads::Dump when a game stops drawing.
/// Written on the emulation thread only.
namespace Service::StallDiag {

#ifdef __WIIU__
inline constexpr bool kOn = !WiiUPerf::kRelease;
#else
inline constexpr bool kOn = true;
#endif

struct Request {
    const char* service; // a service's name (lives as long as the service)
    const char* function;
    u32 arg1, arg3; // the first and third argument (file Read: offset, length)
    u32 host_us;    // how long the call took here
    u32 thread_id;
    u64 ticks;
};

inline constexpr std::size_t NumRequests = 48;
extern std::array<Request, NumRequests> g_requests; // ring
extern u32 g_num_requests;                          // all so far; the last one is at (n - 1) % NumRequests

extern std::array<u32, 8> g_gx_commands;  // GX commands taken from the queue, by command id
extern std::array<u32, 8> g_gx_interrupts; // GSP interrupts handed to the guest, by interrupt id
extern u32 g_gx_total;                    // all GX commands
extern u32 g_relay_full;                  // interrupts dropped: the guest's queue was full

} // namespace Service::StallDiag
