// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// jitdump: the ARM and PPC words of compiled regions (log line and jitdump.txt)

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>
#include <fmt/format.h>
#include "common/wiiu/env.h"
#include "common/logging/log.h"
#include "common/wiiu_home.h"
#include "core/arm/dyncom/jit_ppc/diag/hooks.h"
#include "core/arm/dyncom/jit_ppc/options.h"
#include "core/memory.h"

namespace ArmJitPPC {

void DumpRegion(Memory::MemorySystem& memory, u32 pc, u32 n, const u32* code, const u32* body,
                const u32* tail, const u32* end) {
    // AZAHAR_JIT_DUMP=<hex pc>[,<hex pc>...]: log the code of regions starting there
    // battery key jitdump=<hex pc>[,...]: also any region covering one of them, once per start
    static std::vector<u32> dump_pcs = [] {
        std::vector<u32> v;
        std::size_t i = 0;
        while (i < g_dump.size()) {
            const std::size_t j = std::min(g_dump.find(',', i), g_dump.size());
            v.push_back(static_cast<u32>(std::strtoul(g_dump.substr(i, j - i).c_str(), nullptr, 16)));
            i = j + 1;
        }
        return v;
    }();
    static std::unordered_set<u32> dumped;
    const bool covers = std::any_of(dump_pcs.begin(), dump_pcs.end(), [&](u32 a) {
        return a >= pc && a < pc + 4 * n;
    });
    static const char* dump = Common::AzaharEnv("JIT_DUMP");
    if ((covers && dumped.insert(pc).second) ||
        (dump && std::strstr(dump, fmt::format("{:08x}", pc).c_str()))) {
        std::string words;
        for (const u32* w = code; w < end; w++)
            words += fmt::format("{:08x}", *w);
        std::string arm;
        for (u32 i = 0; i < n; i++)
            arm += fmt::format("{:08x}", memory.Read32(pc + 4 * i));
        LOG_INFO(Core_ARM11, "JITDUMP {:08x} n={} arm={} ppc={}", pc, n, arm, words);
        // The log truncates long lines: the whole dump also goes to a file (body offset noted)
#if defined(__WIIU__)
        static FILE* dump_file = std::fopen(Common::WiiUHome("jitdump.txt").c_str(), "a");
#else
        static FILE* dump_file = std::fopen("jitdump.txt", "a");
#endif
        if (dump_file) {
            std::fprintf(dump_file, "JITDUMP %08x n=%u body=%u tail=%u arm=%s ppc=%s\n",
                         static_cast<unsigned>(pc), static_cast<unsigned>(n),
                         static_cast<unsigned>(body - code),
                         static_cast<unsigned>(tail - code), arm.c_str(), words.c_str());
            std::fflush(dump_file);
        }
    }
}

} // namespace ArmJitPPC
