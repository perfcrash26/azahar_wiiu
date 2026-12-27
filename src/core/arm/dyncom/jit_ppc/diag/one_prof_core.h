// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// onepc=1 (diag): the instructions the JIT hands back to dyncom (JitRunOne / JitRunFast), by guest PC,
// by operation and by guest thread, with their time. Pure (no emulator state): diag/one_prof.cpp feeds it,
// wiiu/tests/host/core/one_prof_test.cpp tests it.

#pragma once

#include <algorithm>
#include <array>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>
#include "common/common_types.h"

namespace ArmJitPPC::OneProf {

/// A short name for an ARM instruction the JIT hands back: the ARMv6 media group by operation (uqsub8, sel,
/// pkhbt, uxtb16, ...), else a coarse class. 0xffffffff (the caller's tag for a Thumb hand-back): "thumb".
inline const char* OpName(u32 inst) {
    if (inst == 0xffffffffu)
        return "thumb";
    if ((inst >> 28) == 0xf)
        return (inst & 0xfd70f000) == 0xf550f000 ? "pld" : inst == 0xf57ff01f ? "clrex" : "uncond";
    const u32 b2724 = (inst >> 24) & 0xf, op1 = (inst >> 20) & 7, op2 = (inst >> 5) & 7;
    if (b2724 == 0xe)
        return ((inst >> 8) & 0xe) == 0xa ? "vfp" : "cp15";
    if (((inst >> 25) & 7) == 6)
        return "vfp-ldst";
    if (((inst >> 25) & 7) == 3 && ((inst >> 4) & 1)) { // media
        const u32 b2423 = (inst >> 23) & 3;
        if (b2423 == 0) { // parallel add / subtract
            static const char* const pre[8] = {"?", "s", "q", "sh", "?", "u", "uq", "uh"};
            static const char* const op[8] = {"add16", "asx", "sax", "sub16", "add8", "?", "?", "sub8"};
            static char names[8][8][12];
            static bool init = false;
            if (!init) {
                for (int a = 0; a < 8; a++)
                    for (int b = 0; b < 8; b++)
                        std::snprintf(names[a][b], sizeof(names[a][b]), "%s%s", pre[a], op[b]);
                init = true;
            }
            return names[op1][op2];
        }
        if (b2423 == 1) { // pack, unpack, saturate, reverse, select
            if (op1 == 0 && (op2 & 1) == 0)
                return (op2 & 2) ? "pkhtb" : "pkhbt";
            if (op1 == 0 && op2 == 5)
                return "sel";
            if (op2 == 3) {
                static const char* const ext[8] = {"sxtb16", "?", "sxtb", "sxth", "uxtb16", "?", "uxtb", "uxth"};
                const bool add = ((inst >> 16) & 0xf) != 0xf;
                static const char* const exta[8] = {"sxtab16", "?", "sxtab", "sxtah", "uxtab16", "?", "uxtab", "uxtah"};
                return add ? exta[op1] : ext[op1];
            }
            if ((op1 & 2) && (op2 & 1) == 0)
                return (op1 & 4) ? "usat" : "ssat";
            if (op1 == 2 && op2 == 1)
                return "ssat16";
            if (op1 == 6 && op2 == 1)
                return "usat16";
            if (op1 == 3 && op2 == 1)
                return "rev";
            if (op1 == 3 && op2 == 5)
                return "rev16";
            if (op1 == 7 && op2 == 5)
                return "revsh";
            return "media-pack";
        }
        if (b2423 == 2)
            return "media-mul"; // smlad / smuad / smmul ...
        if (op1 == 0 && op2 == 0)
            return ((inst >> 12) & 0xf) == 0xf ? "usad8" : "usada8";
        return "media-bf"; // sbfx / ubfx / bfi / bfc
    }
    if ((inst & 0x0f8000f0) == 0x01800090)
        return "excl";
    if ((inst & 0x0f0000f0) == 0x00000090)
        return "mul";
    if ((inst & 0x0f900090) == 0x01000080)
        return "dspmul";
    if ((inst & 0x0f9000f0) == 0x01000050)
        return "qaddsub";
    if ((inst & 0x0fbf0fff) == 0x010f0000)
        return "mrs";
    if (((inst >> 25) & 7) == 0 && ((inst >> 4) & 1) && !((inst >> 7) & 1))
        return "regshift";
    if (((inst >> 25) & 7) == 0 && ((inst >> 7) & 1) && ((inst >> 4) & 1))
        return "dual";
    return "other";
}

/// Hand-backs since the last report: per PC (open addressing, fixed size; overflow counted), per guest thread
class Tracker {
public:
    static constexpr u32 Slots = 1024;
    struct Entry {
        u32 pc = 0, inst = 0, calls = 0;
        u64 ticks = 0;
        bool used = false;
    };

    /// One hand-back of the instruction at pc (fetch(pc) gives its word: called once per new PC)
    template <typename Fetch>
    void Add(u32 pc, u32 thread, u32 ticks, Fetch&& fetch) {
        total_calls++;
        total_ticks += ticks;
        thread_calls[thread & 0xff]++;
        thread_ticks[thread & 0xff] += ticks;
        u32 i = Hash(pc);
        for (u32 probe = 0; probe < 16; probe++, i = (i + 1) & (Slots - 1)) {
            Entry& e = table[i];
            if (e.used && e.pc == pc) {
                e.calls++;
                e.ticks += ticks;
                return;
            }
            if (!e.used) {
                e.used = true;
                e.pc = pc;
                e.inst = fetch(pc);
                e.calls = 1;
                e.ticks = ticks;
                return;
            }
        }
        dropped_calls++;
        dropped_ticks += ticks;
    }

    /// The report (one line, no prefix): totals, by thread, by operation, by 4 KB page, top PCs. ticks_per_ms
    /// converts ticks into ms. Then Reset().
    std::string Report(double ticks_per_ms, u32 top_pcs = 8) {
        std::string out;
        char buf[128];
        const auto ms = [&](u64 t) { return t / ticks_per_ms; };
        std::snprintf(buf, sizeof(buf), "hand-backs %llu in %.0f ms (%.0f ticks each)",
                      static_cast<unsigned long long>(total_calls), ms(total_ticks),
                      total_calls ? double(total_ticks) / total_calls : 0.0);
        out += buf;
        // by guest thread (0xff: unknown: threadtime off)
        std::vector<std::pair<u64, u32>> threads;
        for (u32 t = 0; t < 256; t++)
            if (thread_calls[t])
                threads.emplace_back(thread_ticks[t], t);
        std::sort(threads.rbegin(), threads.rend());
        out += "; by thread:";
        for (std::size_t n = 0; n < threads.size() && n < 6; n++) {
            const u32 t = threads[n].second;
            std::snprintf(buf, sizeof(buf), " t%u=%ux/%.0fms", t, thread_calls[t], ms(thread_ticks[t]));
            out += buf;
        }
        // by operation and by page (from the PC table)
        std::vector<std::pair<u64, std::string>> ops;
        std::vector<std::pair<u64, u32>> pages;
        std::vector<std::pair<u64, u32>> pcs;
        for (u32 i = 0; i < Slots; i++) {
            const Entry& e = table[i];
            if (!e.used)
                continue;
            pcs.emplace_back(e.ticks, i);
            const std::string name = OpName(e.inst);
            auto it = std::find_if(ops.begin(), ops.end(), [&](const auto& p) { return p.second == name; });
            if (it == ops.end())
                ops.emplace_back(e.ticks, name);
            else
                it->first += e.ticks;
            const u32 page = e.pc >> 12;
            auto pt = std::find_if(pages.begin(), pages.end(), [&](const auto& p) { return p.second == page; });
            if (pt == pages.end())
                pages.emplace_back(e.ticks, page);
            else
                pt->first += e.ticks;
        }
        std::sort(ops.rbegin(), ops.rend());
        out += "; by op:";
        for (std::size_t n = 0; n < ops.size() && n < 12; n++) {
            u32 calls = 0;
            for (u32 i = 0; i < Slots; i++)
                if (table[i].used && ops[n].second == OpName(table[i].inst))
                    calls += table[i].calls;
            std::snprintf(buf, sizeof(buf), " %s=%ux/%.0fms", ops[n].second.c_str(), calls, ms(ops[n].first));
            out += buf;
        }
        std::sort(pages.rbegin(), pages.rend());
        out += "; by 4K page:";
        for (std::size_t n = 0; n < pages.size() && n < 8; n++) {
            std::snprintf(buf, sizeof(buf), " %05x000=%.0fms", pages[n].second, ms(pages[n].first));
            out += buf;
        }
        std::sort(pcs.rbegin(), pcs.rend());
        out += "; top pcs:";
        for (std::size_t n = 0; n < pcs.size() && n < top_pcs; n++) {
            const Entry& e = table[pcs[n].second];
            std::snprintf(buf, sizeof(buf), " %08x:%s:%ux", e.pc, OpName(e.inst), e.calls);
            out += buf;
        }
        std::snprintf(buf, sizeof(buf), "; pcs %zu, dropped %ux/%.0fms", pcs.size(), dropped_calls,
                      ms(dropped_ticks));
        out += buf;
        Reset();
        return out;
    }

    void Reset() {
        table.fill(Entry{});
        thread_calls.fill(0);
        thread_ticks.fill(0);
        total_calls = total_ticks = 0;
        dropped_calls = 0;
        dropped_ticks = 0;
    }

    const Entry* Find(u32 pc) const {
        for (const Entry& e : table)
            if (e.used && e.pc == pc)
                return &e;
        return nullptr;
    }

    u64 total_calls = 0, total_ticks = 0;
    u32 dropped_calls = 0;
    u64 dropped_ticks = 0;
    std::array<u32, 256> thread_calls{};
    std::array<u64, 256> thread_ticks{};

private:
    static u32 Hash(u32 pc) {
        return ((pc >> 1) * 2654435761u) >> 22; // 10 bits
    }
    std::array<Entry, Slots> table{};
};

} // namespace ArmJitPPC::OneProf
