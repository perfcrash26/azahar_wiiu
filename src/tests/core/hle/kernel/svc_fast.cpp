// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// svctick (exp5): SVC 0x28 GetSystemTick answered in the interpreter's SWI without the HLE call.
// The reference is the HLE path itself: SVCWrapper's register mapping for an s64 result (the template
// SVC::Wrap<&SVC::GetSystemTick, 0x28> uses) after CallSVC's charge of the table's cycles.

#include <array>
#include <catch2/catch_test_macros.hpp>
#include "core/core_timing.h"
#include "core/hle/kernel/svc_fast.h"
#include "core/hle/result.h" // svc_wrapper.h uses Result
#include "core/hle/kernel/svc_wrapper.h"

namespace {

// Stands in for Kernel::SVC: the same body as SVC::GetSystemTick (the running core's timer ticks)
struct TickContext : Kernel::SVCWrapper<TickContext> {
    explicit TickContext(Core::Timing::Timer& t) : timer(t) {}
    void CallTick() { // Wrap is protected, as for Kernel::SVC
        Wrap<&TickContext::GetSystemTick, 0x28>();
    }
    s64 GetSystemTick() {
        return timer.GetTicks();
    }
    u32 GetReg(std::size_t n) {
        return regs[n];
    }
    void SetReg(std::size_t n, u32 value) {
        regs[n] = value;
    }
    Core::Timing::Timer& timer;
    std::array<u32, 8> regs{};
};

struct Outcome {
    std::array<u32, 8> regs;
    u64 ticks;
};

// The HLE path: CallSVC charges the table's cycles, then the wrapper runs the SVC and maps the result
Outcome Slow(s64 base, u64 run) {
    Core::Timing::Timer timer(base);
    timer.AddTicks(run);
    TickContext ctx{timer};
    ctx.regs = {11, 22, 33, 44, 55, 66, 77, 88};
    timer.AddTicks(Kernel::SvcCycles(0x28));
    ctx.CallTick();
    return {ctx.regs, timer.GetTicks()};
}

Outcome Fast(s64 base, u64 run) {
    Core::Timing::Timer timer(base);
    timer.AddTicks(run);
    std::array<u32, 8> regs{11, 22, 33, 44, 55, 66, 77, 88};
    Kernel::FastGetSystemTick(timer, [&](u32 r, u32 v) { regs[r] = v; });
    return {regs, timer.GetTicks()};
}

} // namespace

TEST_CASE("SVC 0x28 GetSystemTick fast path (svctick)", "[svctick]") {
    // The table entry the HLE path charges (a changed table must show up here, not silently)
    REQUIRE(Kernel::SvcCycles(0x28) == 340);
    REQUIRE(Kernel::SvcCycles(0x1000) == 0);

    const std::array<s64, 6> bases{0, 1, 0x7fffffff, 0xffffffffLL, 0x100000000LL, 0x123456789abcLL};
    const std::array<u64, 5> runs{0, 1, 339, 0xfffffeacu, 0x2540be400ULL};
    u32 cases = 0;
    for (const s64 base : bases) {
        for (const u64 run : runs) {
            const Outcome slow = Slow(base, run);
            const Outcome fast = Fast(base, run);
            INFO("base " << base << " run " << run);
            REQUIRE(fast.ticks == slow.ticks);
            REQUIRE(fast.regs == slow.regs);
            // the result is the timer after the SVC's charge: r0 low word, r1 high word
            REQUIRE((static_cast<u64>(fast.regs[1]) << 32 | fast.regs[0]) == slow.ticks);
            cases++;
        }
    }
    REQUIRE(cases == 30);
}
