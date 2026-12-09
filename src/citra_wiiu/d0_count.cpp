// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.
// D0 (battery key d0=1, 2026-11-28): per play-window frame, GX2 calls by function, GX2 command
// buffer submits, and PICA register writes by id (fast-path words, slow-path commands + time)
#include <algorithm>
#include <string>
#include <vector>
#include <coreinit/core.h>
#include <cstdlib>
#include <new>
#include <gx2/event.h>
#include "common/logging/log.h"
#include "common/wiiu_perf.h"
#include "citra_wiiu/d0_count.h"
#include "video_core/pica/regs_internal.h"
#include "video_core/pica/pica_core.h"

extern "C" unsigned int d0_gx2_counts[64];
extern "C" unsigned int d0_gx2_ticks[64];
extern "C" unsigned int d0_gx2_timing;
namespace GX2 {
extern u32 d0_rep_draws;
extern u32 d0_rep_same[10];
extern u32 d0_arrays[4];
extern u64 d0_array_bytes[4];
} // namespace GX2
namespace Pica {
extern bool g_d0;
extern u32 d0_fast[RegsInternal::NUM_REGS];
extern u32 d0_slow[RegsInternal::NUM_REGS];
extern u32 d0_slow_words[RegsInternal::NUM_REGS];
extern u64 d0_slow_ticks[RegsInternal::NUM_REGS];
} // namespace Pica

// D0c (2026-11-28): lock / condition calls through newlib's locks (--wrap of wut's __syscall_*)
// and C++ heap calls (replacement operator new / delete), per core, with the
// callers on core 2 (the GPU thread): what takes the scheduler / malloc locks per draw
namespace D0 {
namespace {
enum Kind { KLock, KCondSignal, KCondWait, KAlloc, KFree, KMallocLock, KindCount };
constexpr const char* KindNames[KindCount] = {"lock", "cond_signal", "cond_wait", "alloc", "free", "malloc_lock"};
volatile bool c_on = false;
u32 kind_count[3][KindCount];
constexpr u32 CallerSlots = 1024;
struct Callers {
    u32 key[CallerSlots];
    u32 count[CallerSlots];
    void Add(u32 k) {
        u32 i = (k >> 2) * 2654435761u % CallerSlots;
        for (u32 n = 0; n < 32; n++, i = (i + 1) % CallerSlots) {
            if (key[i] == k) {
                count[i]++;
                return;
            }
            if (!count[i]) {
                key[i] = k;
                count[i] = 1;
                return;
            }
        }
    }
};
Callers callers[KindCount][2]; // [kind][depth 1 / depth 2] on core 2
// Return address `depth` frames above the caller of the function that calls this (0 = that
// function's caller), from the back chain with range checks (the compiler builtin for deeper
// frames follows a null chain at the top of a thread's stack)
// frame: __builtin_frame_address(0) of the counting function (which calls on, so has a frame)
u32 SafeRa(const void* frame, u32 depth) {
    std::uintptr_t sp = reinterpret_cast<std::uintptr_t>(frame);
    for (u32 i = 0; i < depth + 1; i++) {
        if (sp < 0x10000000 || sp >= 0x50000000 || (sp & 3))
            return 0;
        const std::uintptr_t next = *reinterpret_cast<const std::uintptr_t*>(sp);
        if (next <= sp || next >= 0x50000000 || (next & 3))
            return 0;
        sp = next;
    }
    return *reinterpret_cast<const u32*>(sp + 4);
}
inline void Note(Kind k, u32 ra1, u32 ra2) {
    if (!c_on)
        return;
    const u32 core = OSGetCoreId();
    if (core > 2)
        return;
    kind_count[core][k]++;
    if (core == 2) {
        callers[k][0].Add(ra1);
        callers[k][1].Add(ra2);
    }
}
} // namespace
} // namespace D0

// C++ heap calls (replacement global operator new / delete; a --wrap of newlib's _malloc_r hung
// at startup in Cemu, cause not found). Callers: the caller of operator new and the one above it.
// Aligned and nothrow forms keep the library versions (uncounted).
namespace {
[[gnu::always_inline]] inline void* D0New(std::size_t n) {
    D0::Note(D0::KAlloc, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 0) : 0,
             D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 1) : 0);
    if (void* p = std::malloc(n ? n : 1))
        return p;
    std::abort();
}
[[gnu::always_inline]] inline void D0Delete(void* p) {
    if (p)
        D0::Note(D0::KFree, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 0) : 0,
                 D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 1) : 0);
    std::free(p);
}
} // namespace
[[gnu::noinline]] void* operator new(std::size_t n) {
    return D0New(n);
}
[[gnu::noinline]] void* operator new[](std::size_t n) {
    return D0New(n);
}
[[gnu::noinline]] void operator delete(void* p) noexcept {
    D0Delete(p);
}
[[gnu::noinline]] void operator delete[](void* p) noexcept {
    D0Delete(p);
}
[[gnu::noinline]] void operator delete(void* p, std::size_t) noexcept {
    D0Delete(p);
}
[[gnu::noinline]] void operator delete[](void* p, std::size_t) noexcept {
    D0Delete(p);
}

extern "C" {
void __real___syscall_lock_acquire(void* lock);
void __real___syscall_malloc_lock(void* r);
void __wrap___syscall_malloc_lock(void* r) {
    D0::Note(D0::KMallocLock, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 0) : 0, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 1) : 0);
    __real___syscall_malloc_lock(r);
}
void __real___syscall_lock_acquire_recursive(void* lock);
int __real___syscall_cond_signal(void* cond);
int __real___syscall_cond_broadcast(void* cond);
int __real___syscall_cond_wait(void* cond, void* lock, uint64_t timeout_ns);
void __wrap___syscall_lock_acquire(void* lock) {
    D0::Note(D0::KLock, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 0) : 0, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 1) : 0);
    __real___syscall_lock_acquire(lock);
}
void __wrap___syscall_lock_acquire_recursive(void* lock) {
    D0::Note(D0::KLock, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 0) : 0, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 1) : 0);
    __real___syscall_lock_acquire_recursive(lock);
}
int __wrap___syscall_cond_signal(void* cond) {
    D0::Note(D0::KCondSignal, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 0) : 0, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 1) : 0);
    return __real___syscall_cond_signal(cond);
}
int __wrap___syscall_cond_broadcast(void* cond) {
    D0::Note(D0::KCondSignal, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 0) : 0, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 1) : 0);
    return __real___syscall_cond_broadcast(cond);
}
int __wrap___syscall_cond_wait(void* cond, void* lock, uint64_t timeout_ns) {
    D0::Note(D0::KCondWait, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 0) : 0, D0::c_on ? D0::SafeRa(__builtin_frame_address(0), 1) : 0);
    return __real___syscall_cond_wait(cond, lock, timeout_ns);
}
}

namespace D0 {
namespace {
#define D0X(name) #name,
#define D0C(name) #name,
constexpr const char* Names[] = {
#include "citra_wiiu/d0_gx2_list.h"
};
#undef D0X
#undef D0C
constexpr std::size_t NumNames = sizeof(Names) / sizeof(Names[0]);
u32 start_frame = 0;
u64 start_submit = 0;
u64 start_time = 0;
} // namespace

void Enable(bool on) {
    Pica::g_d0 = on;
    d0_gx2_timing = on ? 1u : 0u; // pa9: GX2 call times (d0=1)
}

void PlayStart(u32 frame) {
    if (!Pica::g_d0)
        return;
    start_frame = frame;
    std::fill(std::begin(d0_gx2_counts), std::end(d0_gx2_counts), 0u);
    std::fill(std::begin(d0_gx2_ticks), std::end(d0_gx2_ticks), 0u);
    GX2::d0_rep_draws = 0;
    std::fill(std::begin(GX2::d0_arrays), std::end(GX2::d0_arrays), 0u);
    std::fill(std::begin(GX2::d0_array_bytes), std::end(GX2::d0_array_bytes), u64{0});
    Pica::D0fReset();
    std::fill(std::begin(GX2::d0_rep_same), std::end(GX2::d0_rep_same), 0u);
    std::fill(std::begin(Pica::d0_fast), std::end(Pica::d0_fast), 0u);
    std::fill(std::begin(Pica::d0_slow), std::end(Pica::d0_slow), 0u);
    std::fill(std::begin(Pica::d0_slow_words), std::end(Pica::d0_slow_words), 0u);
    std::fill(std::begin(Pica::d0_slow_ticks), std::end(Pica::d0_slow_ticks), u64{0});
    for (auto& c : kind_count)
        std::fill(std::begin(c), std::end(c), 0u);
    for (auto& k : callers)
        for (auto& c : k) {
            std::fill(std::begin(c.key), std::end(c.key), 0u);
            std::fill(std::begin(c.count), std::end(c.count), 0u);
        }
    c_on = true;
    start_submit = GX2GetLastSubmittedTimeStamp();
    start_time = WiiUPerf::Now();
}

void Report(u32 frame) {
    if (!Pica::g_d0 || !start_frame || frame <= start_frame)
        return;
    const double frames = frame - start_frame;
    const double ms = (WiiUPerf::Now() - start_time) / 62156.25; // timebase 62.15625 MHz
    std::vector<std::pair<u32, u32>> v;
    u32 total = 0;
    for (u32 i = 0; i < NumNames; i++) {
        total += d0_gx2_counts[i];
        if (d0_gx2_counts[i])
            v.emplace_back(d0_gx2_counts[i], i);
    }
    std::sort(v.rbegin(), v.rend());
    const u32 draws = d0_gx2_counts[2] + d0_gx2_counts[3]; // GX2DrawEx, GX2DrawIndexedEx
    LOG_INFO(Frontend, "D0 window frames={:.0f} ms={:.0f} GX2 calls/frame={:.0f} draws/frame={:.1f} "
             "calls/draw={:.1f} submits/frame={:.2f}",
             frames, ms, total / frames, draws / frames, draws ? double(total) / draws : 0.0,
             (GX2GetLastSubmittedTimeStamp() - start_submit) / frames);
    if (Pica::d0f.frames) {
        const auto& f = Pica::d0f;
        const double fr = static_cast<double>(f.frames);
        LOG_INFO(Frontend,
                 "D0f per presented frame: lists={:.1f} words={:.0f} draws={:.1f}; repeated from the "
                 "previous frame: lists {:.1f}% words {:.1f}% draws {:.1f}%, draws with unwritten "
                 "vertex+index data {:.1f}%",
                 f.lists / fr, f.words / fr, f.draws / fr, f.lists ? 100.0 * f.lists_rep / f.lists : 0.0,
                 f.words ? 100.0 * f.words_rep / f.words : 0.0, f.draws ? 100.0 * f.draws_rep / f.draws : 0.0,
                 f.draws ? 100.0 * f.draws_rep_static / f.draws : 0.0);
    }
    {
        const u32* a = GX2::d0_arrays;
        const u64* b = GX2::d0_array_bytes;
        const double total = static_cast<double>(a[0] + a[1] + a[2] + a[3]);
        if (total > 0)
            LOG_INFO(Frontend,
                     "D0g vertex arrays/frame={:.1f}: in place {:.1f}% ({:.0f} KB), copied: gather "
                     "{:.1f}% ({:.0f} KB) vtxguard {:.1f}% ({:.0f} KB) other {:.1f}% ({:.0f} KB)",
                     total / frames, 100 * a[0] / total, b[0] / frames / 1024, 100 * a[1] / total,
                     b[1] / frames / 1024, 100 * a[2] / total, b[2] / frames / 1024,
                     100 * a[3] / total, b[3] / frames / 1024);
    }
    if (GX2::d0_rep_draws) {
        const auto pct = [](u32 n) { return 100.0 * n / GX2::d0_rep_draws; };
        const u32* r = GX2::d0_rep_same;
        LOG_INFO(Frontend,
                 "D0e hw draws/frame={:.1f}, % equal to the previous draw: raster={:.1f} tex={:.1f} "
                 "texenv={:.1f} fb={:.1f} light={:.1f} vtxattr={:.1f} shader={:.1f} vsuni={:.1f} "
                 "all-regs={:.1f} all+uni={:.1f}",
                 GX2::d0_rep_draws / frames, pct(r[0]), pct(r[1]), pct(r[2]), pct(r[3]), pct(r[4]),
                 pct(r[5]), pct(r[6]), pct(r[7]), pct(r[8]), pct(r[9]));
    }
    {
        // pa9: time inside each GX2 call (ms per frame, us per call), most first
        std::vector<std::pair<u32, u32>> tv;
        u64 all = 0;
        for (u32 i = 0; i < NumNames; i++)
            if (d0_gx2_ticks[i]) {
                tv.emplace_back(d0_gx2_ticks[i], i);
                all += d0_gx2_ticks[i];
            }
        std::sort(tv.rbegin(), tv.rend());
        std::string tl;
        for (std::size_t i = 0; i < tv.size() && i < 16; i++) {
            const u32 k = tv[i].second;
            tl += fmt::format(" {}:{:.2f}ms/{:.1f}us", Names[k] + 3, tv[i].first / 62156.25 / frames,
                              d0_gx2_counts[k] ? tv[i].first / 62.15625 / d0_gx2_counts[k] : 0.0);
            if (i % 6 == 5 || i + 1 == std::min<std::size_t>(tv.size(), 16)) {
                LOG_INFO(Frontend, "D0 GX2 time{}", tl);
                tl.clear();
            }
        }
        LOG_INFO(Frontend, "D0 GX2 time total {:.2f} ms/frame (inside GX2 calls on the GPU thread)",
                 all / 62156.25 / frames);
    }
    std::string line;
    for (std::size_t i = 0; i < v.size(); i++) {
        line += fmt::format(" {}:{:.1f}", Names[v[i].second] + 3, v[i].first / frames);
        if (i % 8 == 7 || i + 1 == v.size()) {
            LOG_INFO(Frontend, "D0 GX2 calls/frame{}", line);
            line.clear();
        }
    }
    // PICA: slow-path commands by inclusive time; fast-path words by count
    std::vector<std::pair<u64, u32>> slow;
    u64 slow_ticks = 0;
    u64 fast_total = 0, slow_total = 0;
    for (u32 id = 0; id < Pica::RegsInternal::NUM_REGS; id++) {
        fast_total += Pica::d0_fast[id];
        slow_total += Pica::d0_slow[id];
        slow_ticks += Pica::d0_slow_ticks[id];
        if (Pica::d0_slow[id])
            slow.emplace_back(Pica::d0_slow_ticks[id], id);
    }
    std::sort(slow.rbegin(), slow.rend());
    LOG_INFO(Frontend, "D0 PICA writes/frame: fast words={:.0f} slow commands={:.0f} slow ms/frame={:.2f}",
             fast_total / frames, slow_total / frames, slow_ticks / 62156.25 / frames);
    line.clear();
    for (std::size_t i = 0; i < std::min<std::size_t>(slow.size(), 24); i++) {
        const u32 id = slow[i].second;
        line += fmt::format(" {:03X}:{:.0f}x{:.1f}w/{:.3f}ms", id, Pica::d0_slow[id] / frames,
                            double(Pica::d0_slow_words[id]) / Pica::d0_slow[id],
                            Pica::d0_slow_ticks[id] / 62156.25 / frames);
        if (i % 6 == 5) {
            LOG_INFO(Frontend, "D0 PICA slow id:per-frame x words / ms per frame{}", line);
            line.clear();
        }
    }
    if (!line.empty())
        LOG_INFO(Frontend, "D0 PICA slow id:per-frame x words / ms per frame{}", line);
    std::vector<std::pair<u32, u32>> fast;
    for (u32 id = 0; id < Pica::RegsInternal::NUM_REGS; id++)
        if (Pica::d0_fast[id])
            fast.emplace_back(Pica::d0_fast[id], id);
    std::sort(fast.rbegin(), fast.rend());
    line.clear();
    for (std::size_t i = 0; i < std::min<std::size_t>(fast.size(), 24); i++) {
        line += fmt::format(" {:03X}:{:.0f}", fast[i].second, fast[i].first / frames);
        if (i % 12 == 11) {
            LOG_INFO(Frontend, "D0 PICA fast id:words/frame{}", line);
            line.clear();
        }
    }
    if (!line.empty())
        LOG_INFO(Frontend, "D0 PICA fast id:words/frame{}", line);
    c_on = false;
    for (u32 k = 0; k < KindCount; k++) {
        LOG_INFO(Frontend, "D0c {}/frame core0={:.1f} core1={:.1f} core2={:.1f}", KindNames[k],
                 kind_count[0][k] / frames, kind_count[1][k] / frames, kind_count[2][k] / frames);
        for (u32 d = 0; d < 2; d++) {
            std::vector<std::pair<u32, u32>> v;
            for (u32 i = 0; i < CallerSlots; i++)
                if (callers[k][d].count[i])
                    v.emplace_back(callers[k][d].count[i], callers[k][d].key[i]);
            std::sort(v.rbegin(), v.rend());
            line.clear();
            for (std::size_t i = 0; i < std::min<std::size_t>(v.size(), 12); i++)
                line += fmt::format(" {:08X}:{:.1f}", v[i].second, v[i].first / frames);
            if (!line.empty())
                LOG_INFO(Frontend, "D0c {} core2 callers depth{} (per frame){}", KindNames[k], d + 1, line);
        }
    }
}

} // namespace D0
