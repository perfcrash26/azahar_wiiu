// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Profiler reports: PERF lines per stats window (cores, frame times, buckets, threads), and at the
// end PERF-END, PROF lines and profile.txt.

#ifdef __WIIU__

#include <algorithm>
#include <malloc.h>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "common/wiiu/perf_internal.h"

// azahar_wiiu/compat/atomic64.cpp: who calls the lock-based 64-bit atomics
extern "C" int wiiu_atomic64_top(std::uintptr_t* pcs, std::uint32_t* counts, int max,
                                 std::uint32_t* total);

namespace WiiUPerf {

namespace detail {

std::vector<std::pair<std::uint32_t, std::uint32_t>> Sorted(const Table& t) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> v;
    for (std::uint32_t i = 0; i < Slots; i++)
        if (t.count[i])
            v.emplace_back(t.count[i], t.key[i]);
    std::sort(v.rbegin(), v.rend());
    return v;
}

namespace {
double Percentile(double p) {
    if (!hist_n)
        return 0;
    const std::uint32_t target = static_cast<std::uint32_t>(p * hist_n);
    std::uint32_t seen = 0;
    for (int i = 0; i <= Bins; i++) {
        seen += hist[i];
        if (seen > target)
            return i * 0.5;
    }
    return Bins * 0.5;
}

// UDP lines are cut at about 270 characters: long reports go out in numbered chunks
void LogChunks(const char* tag, const char* what, const std::string& items, const std::string& tail = {}) {
    std::string line;
    int part = 1;
    std::size_t pos = 0;
    while (pos < items.size()) {
        std::size_t next = items.find(' ', pos + 1);
        if (next == std::string::npos)
            next = items.size();
        if (!line.empty() && line.size() + (next - pos) > 180) {
            LOG_INFO(Frontend, "{} {}[{}]{}", tag, what, part++, line);
            line.clear();
        }
        line += items.substr(pos, next - pos);
        pos = next;
    }
    LOG_INFO(Frontend, "{} {}[{}]{}{}", tag, what, part, line, tail);
}

// Top `most` entries of a table, 10 per line, as % of all samples
void LogTop(const char* what, const std::vector<std::pair<std::uint32_t, std::uint32_t>>& v, std::size_t most) {
    std::string line;
    for (std::size_t i = 0; i < std::min<std::size_t>(v.size(), most); i++) {
        line += fmt::format(" {:08X}:{:.1f}", v[i].second, 100.0 * v[i].first / samples);
        if (i % 10 == 9) {
            LOG_INFO(Frontend, "{}{}", what, line);
            line.clear();
        }
    }
    if (!line.empty())
        LOG_INFO(Frontend, "{}{}", what, line);
}

void WriteProfileFile(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& host,
                      const std::vector<std::pair<std::uint32_t, std::uint32_t>>& guest) {
    std::FILE* f = std::fopen(profile_path.c_str(), "w");
    if (!f)
        return;
    std::fprintf(f, "# samples %u\n# host pc count\n", samples);
    for (const auto& [count, pc] : host)
        std::fprintf(f, "H %08X %u\n", pc, count);
    for (const auto& [count, pc] : guest)
        std::fprintf(f, "G %08X %u\n", pc, count);
    for (const Table* t : {&os_caller_table, &copy_caller_table, &wait_table})
        for (std::uint32_t i = 0; i < Slots; i++)
            if (t->count[i])
                std::fprintf(f, "%c %08X %u\n",
                             t == &os_caller_table ? 'C' : t == &copy_caller_table ? 'M' : 'W',
                             t->key[i], t->count[i]);
    std::fclose(f);
    LOG_INFO(Frontend, "PROF tables written to {}", profile_path);
}

void DumpProfile() {
    if (!samples)
        return;
    std::string subs;
    for (int i = 0; i <= NumSubs; i++)
        if (sub_samples[i])
            subs += fmt::format(" {}={:.1f}%", i < NumSubs ? SubNames[i] : "none",
                                100.0 * sub_samples[i] / samples);
    LOG_INFO(Frontend, "PROF samples={} idle={} host_dropped={} guest_dropped={} in-bucket{}", samples,
             idle_samples, host_table.dropped, guest_table.dropped, subs);
    {
        // Where the emulation thread waits (idle samples), top 8
        const auto waits = Sorted(wait_table);
        std::string line;
        for (std::size_t i = 0; i < waits.size() && i < 8; i++)
            line += fmt::format(" {:08X}:{}", waits[i].second, waits[i].first);
        LOG_INFO(Frontend, "PROF wait{}", line);
    }
    const auto host = Sorted(host_table);
    const auto guest = Sorted(guest_table);
    LogTop("PROF host", host, 30);
    LogTop("PROF guest", guest, 20);
    if (!profile_path.empty())
        WriteProfileFile(host, guest);
}

// Busy % per core over the part of the window the spinners covered (they start late and stop
// before the final report)
std::string CoreBusy(std::uint64_t now) {
    const std::uint64_t span_begin = std::max(window_start, spinners_since);
    const std::uint64_t span_end = background_stopped ? spinners_until : now;
    const bool spinning = opt_spinners && background_started && span_end > span_begin &&
                          Ms(span_end - span_begin) >= 1000.0;
    std::string cores = spinning ? fmt::format(" cores({:.1f}s)", Ms(span_end - span_begin) / 1000.0)
                                 : std::string(" cores=n/a");
    for (int c = 0; c < NumCores; c++) {
        const std::uint64_t idle = idle_ticks[c] - idle_mark[c];
        idle_mark[c] += idle;
        if (!spinning)
            continue;
        const double busy =
            100.0 * (1.0 - std::min(1.0, double(idle) / double(span_end - span_begin)));
        cores += fmt::format(" core{}={:.0f}%", c, busy);
    }
    return cores;
}

void LogAtomic64(const char* tag, std::uint32_t frames) {
    std::uintptr_t pcs[8];
    std::uint32_t counts[8], total = 0;
    const int n = wiiu_atomic64_top(pcs, counts, 8, &total);
    std::string top;
    for (int i = 0; i < n; i++)
        top += fmt::format(" {:08x}:{}", pcs[i], counts[i]);
    LOG_INFO(Frontend, "{} atomic64 calls={} ({:.0f}/frame) top{}", tag, total,
             frames ? double(total) / frames : 0.0, top);
}

// Frame-time percentiles and histogram (ms edges; 0.5 ms bins underneath)
void LogFrameTimes(const char* tag) {
    LOG_INFO(Frontend, "{} frame_ms p50={:.1f} p90={:.1f} p99={:.1f} max={:.1f}", tag,
             Percentile(0.5), Percentile(0.9), Percentile(0.99), Ms(frame_max));
    static constexpr int Edges[] = {16, 17, 18, 20, 25, 30, 35, 40, 50, 100};
    std::string text;
    int from = 0;
    for (int e : Edges) {
        std::uint32_t n = 0;
        for (int b = from; b < e * 2; b++)
            n += hist[b];
        text += fmt::format(" <{}:{}", e, n);
        from = e * 2;
    }
    std::uint32_t rest = 0;
    for (int b = from; b <= Bins; b++)
        rest += hist[b];
    LOG_INFO(Frontend, "{} frame_hist{} more:{}", tag, text, rest);
}

// Inclusive bucket times of all threads (emptied)
void LogInclusive(const char* tag, std::uint32_t frames, std::uint64_t wall) {
    std::string subs;
    for (int i = 0; i < NumSubs; i++) {
        const std::uint64_t ticks = std::uint64_t{sub_ticks[i].exchange(0)} +
                                    emu_sub_ticks[i].exchange(0) + gpu_sub_ticks[i].exchange(0);
        const std::uint32_t calls =
            sub_calls[i].exchange(0) + emu_sub_calls[i].exchange(0) + gpu_sub_calls[i].exchange(0);
        if (!calls)
            continue;
        subs += fmt::format(" {}={:.2f}ms/f({:.0f}%,{}c)", SubNames[i],
                            frames ? Ms(ticks) / frames : 0.0, 100.0 * Ms(ticks) / Ms(wall),
                            calls);
    }
    LogChunks(tag, "incl", subs);
}

// Exclusive time on one thread (emptied): the self times plus the rest add up to 100% of the window
void LogSelf(const char* tag, const char* what, const char* rest_name,
             std::array<std::atomic<std::uint32_t>, NumSubs>& ticks_of, std::uint64_t wall) {
    std::string self;
    std::uint64_t sum = 0;
    for (int i = 0; i < NumSubs; i++) {
        const std::uint64_t ticks = ticks_of[i].exchange(0);
        sum += ticks;
        if (ticks)
            self += fmt::format(" {}={:.1f}%", SubNames[i], 100.0 * Ms(ticks) / Ms(wall));
    }
    LogChunks(tag, what, self,
              fmt::format(" {}={:.1f}%", rest_name, 100.0 * (1.0 - std::min(1.0, double(sum) / double(wall)))));
}

void LogThreads(const char* tag) {
    std::string ts;
    for (auto& t : threads) {
        if (!t.name)
            continue;
        std::string mask;
        for (int c = 0; c < NumCores; c++)
            if (t.cores.load() & (1u << c))
                mask += std::to_string(c);
        ts += fmt::format(" {}:core{}", t.name, mask);
    }
    LOG_INFO(Frontend, "{} threads{}", tag, ts);
}
} // namespace

} // namespace detail

using namespace detail;

void Report(std::uint32_t frame, bool final) {
    if constexpr (kRelease)
        return; // release builds: no PERF reports
    const std::uint64_t now = Now();
    const std::uint64_t wall = std::max<std::uint64_t>(now - window_start, 1);
    const std::uint32_t frames = frame - window_frame;
    const char* tag = final ? "PERF-END" : "PERF";
    const std::string cores = CoreBusy(now);
    LogAtomic64(tag, frames);
    const struct mallinfo mi = mallinfo();
    LOG_INFO(Frontend, "{} frame={} frames={} wall={:.1f}s fps={:.2f}{} heap_used={}MB", tag,
             frame, frames, Ms(wall) / 1000.0, frames * 1000.0 / Ms(wall), cores,
             mi.uordblks >> 20);
    LogFrameTimes(tag);
    report_epoch = report_epoch + 1;
    LogInclusive(tag, frames, wall);
    // Emulation thread: "other" = frontend loop, logging, waits outside any bucket
    LogSelf(tag, "self", "other", self_ticks, wall);
    if (gpu_thread)
        LogSelf(tag, "gpu-self", "idle/other", gpu_self_ticks, wall);
    LogThreads(tag);
    if (final)
        DumpProfile();
    hist.fill(0);
    hist_n = 0;
    frame_max = 0;
    window_start = now;
    window_frame = frame;
}

} // namespace WiiUPerf

#endif
