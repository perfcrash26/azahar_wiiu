// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 / big-endian unit test of core/arm/dyncom/jit_ppc/diag/one_prof_core.h (onepc=1: the JIT's hand-backs by
// guest PC, operation and guest thread): operation names of the ARMv6 media words in Fire Emblem Echoes'
// deblock loops (census .code, 0x13f684 / 0x140624), the tracker's sums, the report and the overflow count.
// Built and run by wiiu/tests/host (wiiu_host_tests, ctest).

#include <string>
#include <catch2/catch_test_macros.hpp>
#include "core/arm/dyncom/jit_ppc/diag/one_prof_core.h"

using ArmJitPPC::OneProf::OpName;
using ArmJitPPC::OneProf::Tracker;

TEST_CASE("onepc: operation names (FE deblock words)", "[onepc]") {
    CHECK(std::string(OpName(0xe672cf93)) == "uhadd8");  // uhadd8 ip, r2, r3
    CHECK(std::string(OpName(0xe666aff2)) == "uqsub8");  // uqsub8 sl, r6, r2
    CHECK(std::string(OpName(0xe66c5f9b)) == "uqadd8");  // uqadd8 r5, ip, fp
    CHECK(std::string(OpName(0xe65aaf9b)) == "uadd8");   // uadd8 sl, sl, fp
    CHECK(std::string(OpName(0xe65aaff9)) == "usub8");   // usub8 sl, sl, r9
    CHECK(std::string(OpName(0xe6816fb6)) == "sel");     // sel r6, r1, r6
    CHECK(std::string(OpName(0xe686a813)) == "pkhbt");   // pkhbt sl, r6, r3, lsl #16
    CHECK(std::string(OpName(0xe6833856)) == "pkhtb");   // pkhtb r3, r3, r6, asr #16
    CHECK(std::string(OpName(0xe6cf1073)) == "uxtb16");  // uxtb16 r1, r3
    CHECK(std::string(OpName(0xe6cf3473)) == "uxtb16");  // uxtb16 r3, r3, ror #8
    // other media forms (ARM ARM encodings)
    CHECK(std::string(OpName(0xe6100f10)) == "sadd16");  // sadd16 r0, r0, r0
    CHECK(std::string(OpName(0xe6100ff0)) == "ssub8");   // ssub8 r0, r0, r0
    CHECK(std::string(OpName(0xe6bf0f30)) == "rev");     // rev r0, r0
    CHECK(std::string(OpName(0xe6bf0fb0)) == "rev16");   // rev16 r0, r0
    CHECK(std::string(OpName(0xe6ef0070)) == "uxtb");    // uxtb r0, r0
    CHECK(std::string(OpName(0xe6e10070)) == "uxtab");   // uxtab r0, r1, r0
    CHECK(std::string(OpName(0xe6a00010)) == "ssat");    // ssat r0, #1, r0
    CHECK(std::string(OpName(0xe6e00050)) == "usat");    // usat r0, #0, r0, asr #32
    CHECK(std::string(OpName(0xe780f011)) == "usad8");   // usad8 r0, r1, r0
    CHECK(std::string(OpName(0xe7802011)) == "usada8");  // usada8 r0, r1, r0, r2
    CHECK(std::string(OpName(0xe7000011)) == "media-mul"); // smlad r0, r1, r0, r0
    // other classes
    CHECK(std::string(OpName(0xe1912f9f)) == "excl");    // ldrex r2, [r1]
    CHECK(std::string(OpName(0xee1d0f70)) == "cp15");    // mrc p15, 0, r0, c13, c0, 3
    CHECK(std::string(OpName(0xee300a01)) == "vfp");     // vadd.f32
    CHECK(std::string(OpName(0xf5d0f020)) == "pld");
    CHECK(std::string(OpName(0xf57ff01f)) == "clrex");
    CHECK(std::string(OpName(0xffffffffu)) == "thumb");
}

TEST_CASE("onepc: sums by PC, thread and op; report; reset", "[onepc]") {
    Tracker t;
    int fetches = 0;
    const auto fetch = [&](u32 pc) {
        fetches++;
        return pc == 0x13f710 ? 0xe666aff2u : pc == 0x13f724 ? 0xe6816fb6u : 0xe1912f9fu;
    };
    for (int i = 0; i < 100; i++)
        t.Add(0x13f710, 19, 9, fetch); // uqsub8 on thread 19
    for (int i = 0; i < 50; i++)
        t.Add(0x13f724, 19, 8, fetch); // sel
    for (int i = 0; i < 10; i++)
        t.Add(0x12aad4, 18, 13, fetch); // ldrex on thread 18
    CHECK(fetches == 3); // one fetch per new PC
    CHECK(t.total_calls == 160);
    CHECK(t.total_ticks == 100 * 9 + 50 * 8 + 10 * 13);
    CHECK(t.thread_calls[19] == 150);
    CHECK(t.thread_ticks[18] == 130);
    REQUIRE(t.Find(0x13f710) != nullptr);
    CHECK(t.Find(0x13f710)->calls == 100);
    CHECK(t.Find(0x13f710)->ticks == 900);
    const std::string r = t.Report(1.0);
    INFO(r);
    CHECK(r.find("hand-backs 160 in 1430 ms") == 0);
    CHECK(r.find("by thread: t19=150x/1300ms t18=10x/130ms") != std::string::npos);
    CHECK(r.find("by op: uqsub8=100x/900ms sel=50x/400ms excl=10x/130ms") != std::string::npos);
    CHECK(r.find("by 4K page: 0013f000=1300ms 0012a000=130ms") != std::string::npos);
    CHECK(r.find("top pcs: 0013f710:uqsub8:100x 0013f724:sel:50x 0012aad4:excl:10x") != std::string::npos);
    CHECK(r.find("pcs 3, dropped 0x/0ms") != std::string::npos);
    // Report resets
    CHECK(t.total_calls == 0);
    CHECK(t.Find(0x13f710) == nullptr);
    CHECK(t.thread_calls[19] == 0);
}

TEST_CASE("onepc: a full table counts the rest as dropped", "[onepc]") {
    Tracker t;
    const auto fetch = [](u32) { return 0xe666aff2u; };
    u32 kept = 0;
    for (u32 i = 0; i < 4 * Tracker::Slots; i++)
        t.Add(0x100000 + 4 * i, 1, 2, fetch);
    for (u32 i = 0; i < 4 * Tracker::Slots; i++)
        kept += t.Find(0x100000 + 4 * i) != nullptr;
    CHECK(kept <= Tracker::Slots);
    CHECK(kept + t.dropped_calls == 4 * Tracker::Slots);
    CHECK(t.total_calls == 4 * Tracker::Slots); // totals and threads still count every call
    CHECK(t.thread_ticks[1] == 2ull * 4 * Tracker::Slots);
    CHECK(t.dropped_ticks == 2ull * t.dropped_calls);
}
