// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// Exp7 MHST field data pass, measurement only (diag keys, default off; compiled out of release builds;
// nothing here changes a draw):
//  vcensus=1  why each vertex array is copied instead of read in place, its bytes, and whether a copy
//             of the same guest range had the same contents last time (what a vertex cache could hit)
//  wcensus=1  GPU waits (gx2_wait) by site: count and time, the stream-buffer wraps among them
// Pure code (no GX2): the Wii U glue is in vertex/arrays.cpp, core/util.cpp, texture/*.cpp; tested by
// wiiu/tests/host/gx2/census_test.cpp.

#include <array>
#include <atomic>
#include <cstdint>
#include <iterator>
#include <string>
#include <unordered_map>
#include <fmt/format.h>

namespace GX2::Census {

using u32 = std::uint32_t;
using u64 = std::uint64_t;

#ifdef CITRA_WIIU_RELEASE
inline constexpr bool g_copies = false; // (diag builds only)
inline constexpr bool g_waits = false;
#else
inline bool g_copies = false;          // vcensus
inline bool g_waits = false;           // wcensus
#endif
inline std::atomic<u32> g_frames{0};   // top-screen swaps while either is on (frame_hooks.cpp)

// ---- copies ----

/// Why an array was copied (first that applies, in this order)
enum class Why : u32 {
    Overlay,   // the range is a GPU-thread copy (overlay) of guest memory: never in place
    Written,   // the CPU wrote the range since it was guarded: never in place
    Repack,    // unaligned stride / offset or a byte swap: repacked copy
    Gather,    // indexed with few used vertices: gathered copy
    BindFail,  // in-place binding refused (InPlace::Place: span or alignment)
    InPlaceOff,// in place not enabled for this kind of draw (vtxinplace / vip keys)
    Sibling,   // nothing against this array: another array of the draw failed placement
    Count
};
inline constexpr const char* kWhyNames[] = {"overlay", "written", "repack", "gather", "bindfail", "off", "sibling"};
static_assert(std::size(kWhyNames) == static_cast<u32>(Why::Count));

struct CopyFacts {
    bool overlay = false, written = false, repack = false, gather = false;
    bool bind_refused = false; // this array's own placement attempt was refused
    bool tried_place = false;  // the draw tried in-place first (indexed, vip on)
};

inline Why Classify(const CopyFacts& f) {
    if (f.overlay)
        return Why::Overlay;
    if (f.written)
        return Why::Written;
    if (f.repack)
        return Why::Repack;
    if (f.gather)
        return Why::Gather;
    if (f.bind_refused)
        return Why::BindFail;
    if (f.tried_place)
        return Why::Sibling;
    return Why::InPlaceOff;
}

/// A copy of this guest range seen before: same contents (a cache hit) or changed
enum class Seen : u32 { First, Same, Changed, Count };
inline constexpr const char* kSeenNames[] = {"first", "same", "changed"};

/// Last contents per guest range (address + size). Bounded: cleared when it grows past `cap`.
class ReuseTracker {
public:
    explicit ReuseTracker(std::size_t cap = 1u << 16) : cap{cap} {}
    Seen Observe(u32 addr, u32 size, u64 contents) {
        const u64 key = (u64{addr} << 32) | size;
        auto it = last.find(key);
        if (it == last.end()) {
            if (last.size() >= cap)
                last.clear();
            last.emplace(key, contents);
            return Seen::First;
        }
        const bool same = it->second == contents;
        it->second = contents;
        return same ? Seen::Same : Seen::Changed;
    }
    std::size_t Size() const {
        return last.size();
    }

private:
    std::size_t cap;
    std::unordered_map<u64, u64> last;
};

struct CopyWindow {
    static constexpr u32 W = static_cast<u32>(Why::Count), S = static_cast<u32>(Seen::Count);
    std::array<std::array<u64, S>, W> arrays{}, bytes{};
    u64 draws_placed = 0, draws_fellback = 0, draws_untried = 0;
    std::array<u64, W> fallback_why{}; // fell-back draws by the first refusal's reason

    void Copy(Why why, Seen seen, u32 size) {
        arrays[static_cast<u32>(why)][static_cast<u32>(seen)]++;
        bytes[static_cast<u32>(why)][static_cast<u32>(seen)] += size;
    }
    u64 TotalBytes() const {
        u64 t = 0;
        for (const auto& r : bytes)
            for (u64 b : r)
                t += b;
        return t;
    }
    u64 TotalArrays() const {
        u64 t = 0;
        for (const auto& r : arrays)
            for (u64 n : r)
                t += n;
        return t;
    }
    /// "VCENSUS f=<frames> draws placed=.. fellback=..(why..) untried=.. | copies n/KB per frame: total
    ///  same=..% | <why> n/KB same/changed/first KB ..."
    std::string Line(u32 frames) const {
        const double f = frames ? frames : 1;
        std::string s = fmt::format("VCENSUS f={} draws/f placed={:.0f} fellback={:.0f} untried={:.0f}", frames,
                                    draws_placed / f, draws_fellback / f, draws_untried / f);
        std::string fb;
        for (u32 w = 0; w < W; w++)
            if (fallback_why[w])
                fb += fmt::format(" {}={:.0f}", kWhyNames[w], fallback_why[w] / f);
        if (!fb.empty())
            s += " (" + fb.substr(1) + ")";
        const u64 total = TotalBytes();
        u64 same = 0;
        for (u32 w = 0; w < W; w++)
            same += bytes[w][static_cast<u32>(Seen::Same)];
        s += fmt::format(" | copies/f {:.0f} {:.0f}KB same {:.0f}%", TotalArrays() / f, total / 1024.0 / f,
                         total ? 100.0 * same / total : 0.0);
        for (u32 w = 0; w < W; w++) {
            u64 n = 0, b = 0;
            for (u32 k = 0; k < S; k++) {
                n += arrays[w][k];
                b += bytes[w][k];
            }
            if (!n)
                continue;
            s += fmt::format(" | {} {:.0f}/{:.0f}KB s/c/f {:.0f}/{:.0f}/{:.0f}KB", kWhyNames[w], n / f, b / 1024.0 / f,
                             bytes[w][1] / 1024.0 / f, bytes[w][2] / 1024.0 / f, bytes[w][0] / 1024.0 / f);
        }
        return s;
    }
};

// ---- waits ----

enum class WaitAt : u32 {
    Ring,         // StreamBuffer::Allocate wrapped: GX2DrawDone before reusing the buffer
    LutRing,      // LUT ring slot still queued (GX2WaitTimeStamp)
    IdleOther,    // TextureRuntime::WaitIdle(WaitOther)
    IdleUpload,
    IdleLut,
    IdleRelease,
    IdleDownload,
    Count
};
inline constexpr const char* kWaitNames[] = {"ring", "lutring", "idle", "idle_upload", "idle_lut", "idle_release",
                                             "idle_download"};
static_assert(std::size(kWaitNames) == static_cast<u32>(WaitAt::Count));

struct WaitWindow {
    static constexpr u32 N = static_cast<u32>(WaitAt::Count);
    std::array<u64, N> n{}, us{};
    // the callers of IdleOther waits (return addresses), the 6 with most time
    struct Caller {
        u32 addr = 0;
        u64 n = 0, us = 0;
    };
    std::array<Caller, 6> callers{};

    void Add(WaitAt at, u64 wait_us, u32 caller = 0) {
        n[static_cast<u32>(at)]++;
        us[static_cast<u32>(at)] += wait_us;
        if (at != WaitAt::IdleOther || !caller)
            return;
        Caller* low = &callers[0];
        for (auto& c : callers) {
            if (c.addr == caller) {
                c.n++;
                c.us += wait_us;
                return;
            }
            if (c.us < low->us)
                low = &c;
        }
        if (low->addr == 0 || low->us <= wait_us)
            *low = {caller, 1, wait_us};
    }
    /// "WCENSUS f=<frames> per frame: total n/ms | <site> n/ms ... | idle callers <addr> n/ms ..."
    std::string Line(u32 frames) const {
        const double f = frames ? frames : 1;
        u64 tn = 0, tu = 0;
        for (u32 i = 0; i < N; i++) {
            tn += n[i];
            tu += us[i];
        }
        std::string s = fmt::format("WCENSUS f={} per frame: total {:.1f}x/{:.2f}ms", frames, tn / f, tu / 1000.0 / f);
        for (u32 i = 0; i < N; i++)
            if (n[i])
                s += fmt::format(" | {} {:.1f}x/{:.2f}ms", kWaitNames[i], n[i] / f, us[i] / 1000.0 / f);
        std::string c;
        for (const auto& k : callers)
            if (k.addr)
                c += fmt::format(" {:08x} {:.1f}x/{:.2f}ms", k.addr, k.n / f, k.us / 1000.0 / f);
        if (!c.empty())
            s += " | idle callers" + c;
        return s;
    }
};

// The windows the Wii U glue fills (GPU thread; waits from either thread: diag counts, unlocked) and
// logs every 2 s with the HWVS lines
inline CopyWindow g_copy_window;
inline ReuseTracker g_reuse;
inline WaitWindow g_wait_window;

} // namespace GX2::Census
