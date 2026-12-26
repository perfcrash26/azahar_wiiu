// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 / big-endian unit test of core/arm/dyncom/jit_ppc/diag/cdp_mode_core.h (cdpmode=1: the guest FPSCR mode at
// each VFP fallback): mode keys and names, which modes turn the native fast paths off (the same FPSCR mask as
// translate/vfp_data.cpp's andis. 0x00f7), the tracker's sums, the report and the overflow count.
// Built and run by wiiu/tests/host (wiiu_host_tests, ctest).

#include <string>
#include <catch2/catch_test_macros.hpp>
#include "core/arm/dyncom/jit_ppc/diag/cdp_mode_core.h"

namespace CM = ArmJitPPC::CdpMode;

TEST_CASE("cdpmode: keys and names", "[cdpmode]") {
    CHECK(CM::Name(CM::Key(0x00000000)) == "rn");
    CHECK(CM::Name(CM::Key(0x00400000)) == "rp");
    CHECK(CM::Name(CM::Key(0x00800000)) == "rm");
    CHECK(CM::Name(CM::Key(0x00c00000)) == "rz");
    CHECK(CM::Name(CM::Key(0x03c00000)) == "rz+fz+dn");
    CHECK(CM::Name(CM::Key(0x01000000)) == "rn+fz");
    CHECK(CM::Name(CM::Key(0x00030000)) == "rn+len3");
    CHECK(CM::Name(CM::Key(0x00330000)) == "rn+len3+stride3");
    // flags, exception enables, bit 19 and the NZCV bits do not change the key
    CHECK(CM::Key(0xf000009f) == 0);
    CHECK(CM::Key(0x00089f00) == 0);
    CHECK(CM::Key(0x60c0001f) == CM::Key(0x00c00000));
}

TEST_CASE("cdpmode: which modes turn the native paths off", "[cdpmode]") {
    // vfp_data.cpp: andis. r0, fpscr, 0x00f7 (LEN, STRIDE, RMode) -> dyncom
    for (u32 bits = 0; bits < 0x400; bits++) {
        const u32 fpscr = bits << 16;
        CHECK(CM::BlocksNative(CM::Key(fpscr)) == ((fpscr & 0x00f70000u) != 0));
    }
    CHECK_FALSE(CM::BlocksNative(CM::Key(0x03000000))); // FZ + DN alone: the relaxed native path still runs
    CHECK(CM::BlocksNative(CM::Key(0x00c00000)));       // round toward zero
}

TEST_CASE("cdpmode: tracker sums, report, reset, overflow", "[cdpmode]") {
    CM::Tracker t;
    for (int i = 0; i < 30; i++)
        t.Add(0x00c00010, 10); // rz (IXC flag set: same key)
    for (int i = 0; i < 10; i++)
        t.Add(0x03000000, 20); // rn+fz+dn
    CHECK(t.total_calls == 40);
    CHECK(t.total_ticks == 500);
    CHECK(t.blocked_calls == 30);
    CHECK(t.blocked_ticks == 300);
    const std::string r = t.Report(10.0); // 10 ticks per ms
    CHECK(r == "VFP fallbacks 40 in 50 ms; with RMode / LEN / STRIDE set (native paths off) 30 (75.0%) in 30 ms; "
               "by FPSCR mode: rz=30(30 ms) rn+fz+dn=10(20 ms)");
    CHECK(t.total_calls == 0); // Report resets
    CHECK(t.Report(10.0) == "VFP fallbacks 0 in 0 ms; with RMode / LEN / STRIDE set (native paths off) 0 (0.0%) in 0 ms; "
                            "by FPSCR mode:");
    for (u32 m = 0; m < 8; m++) // LEN 0-7 fill the 8 slots ...
        t.Add(m << 16, 1);
    t.Add(0x00400000, 1); // ... a 9th mode (rp) overflows
    CHECK(t.other_calls == 1);
    CHECK(t.total_calls == 9);
    CHECK(t.Report(1.0).find(" other=1") != std::string::npos);
}
