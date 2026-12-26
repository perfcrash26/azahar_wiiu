// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <chrono>
#include <string>
#include <fmt/format.h>
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/arm/dyncom/jit_ppc/fastmem/fastmem.h"
#include "core/wiiu/pagemarks/guard_rules.h"
#include "core/wiiu/pagemarks/page_marks.h"
#include "core/wiiu/pagemarks/write_map.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"
#include "video_core/wiiu_meas.h"

namespace Memory {

namespace GpuThread = VideoCore::GpuThread;

namespace {

u64 NowUs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

u32 NowMs() {
    return static_cast<u32>(NowUs() / 1000) | 1;
}

} // namespace

PageMarks::PageMarks(Host& host_, std::vector<std::shared_ptr<PageTable>>& page_tables,
                     const u8* dsp_ram_, const PAddr& plugin_fb_address_)
    : host(host_), page_table_list(page_tables), dsp_ram(dsp_ram_),
      plugin_fb_address(plugin_fb_address_) {}

PageMarks::~PageMarks() = default;

// ---- dspasync trap ----

bool PageMarks::DspJoin(VAddr vaddr, u8 kind) {
    if (g_dsp_log) [[unlikely]] {
        g_dsp_trap_off = vaddr - DSP_RAM_VADDR;
        g_dsp_trap_kind = kind;
        g_dsp_trap_pc = host.GetPC();
    }
    dsp_join(dsp_join_ctx); // calls DspTrap(false)
    return true;
}

void PageMarks::DspTrap(bool on) {
    if (on == dsp_trapped)
        return;
    dsp_trapped = on;
    const u8* const begin = dsp_ram;
    const u8* const end = begin + DSP_RAM_SIZE;
    for (auto& page_table : page_table_list) {
        for (VAddr v = DspTrapBegin; v < DspTrapEnd; v += CITRA_PAGE_SIZE) {
            const std::size_t p = v >> CITRA_PAGE_BITS;
            if (page_table->attributes[p] != PageType::Memory)
                continue;
            // raw only: refs keeps the mapping (serialization, untrap)
            u8* const mapped = const_cast<u8*>(page_table->pointers.Ref(p).GetPtr());
            if (mapped < begin || mapped >= end)
                continue;
            page_table->pointers.SetRaw(p, on ? nullptr : mapped);
        }
    }
}

void PageMarks::SetDspJoin(void (*join)(void*), void* ctx) {
    dsp_join = join;
    dsp_join_ctx = ctx;
}

// ---- page retries ----

// With the GPU thread on, pages are marked and unmarked (RasterizerMarkRegionCached,
// GuardUnmarkLocked) while the emulation thread looks at them: its two loads (pointer, type) can
// then be from before and after
bool PageMarks::PageChanged(PageTable& page_table, VAddr vaddr) {
    const std::size_t page = vaddr >> CITRA_PAGE_BITS;
    for (u32 tries = 0; tries < 1000; tries++) {
        std::atomic_thread_fence(std::memory_order_acquire);
        const bool mapped = page_table.pointers[page] != nullptr;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (mapped || page_table.attributes[page] != PageType::Memory) {
            if (++g_page_changes <= 8)
                LOG_INFO(HW_Memory, "page {:08X} (un)marked by the GPU thread during an access ({})", vaddr,
                         g_page_changes);
            return true;
        }
    }
    return false;
}

// MemoryPage found no pointer: the DSP trap, or a page (un)marked meanwhile
u8* PageMarks::MemoryPageRetry(PageTable& page_table, VAddr vaddr, u8 why) {
    u8* page = nullptr;
    if (DspTrapHit(vaddr, why))
        page = page_table.pointers[vaddr >> CITRA_PAGE_BITS];
    if (!page && !PageChanged(page_table, vaddr))
        ASSERT_MSG(false, "Mapped memory page without a pointer @ {:08X}", vaddr);
    return page;
}

// ---- vtxguard ----

// The virtual pages of guard page i (the linear heaps, or VRAM); returns how many
int PageMarks::GuardAliases(int i, VAddr out[2]) {
    if (static_cast<u32>(i) >= GuardFcramPages) {
        out[0] = VRAM_VADDR + ((i - GuardFcramPages) << CITRA_PAGE_BITS);
        return 1;
    }
    const u32 offset = static_cast<u32>(i) << CITRA_PAGE_BITS;
    int n = 0;
    if (offset < LINEAR_HEAP_SIZE)
        out[n++] = LINEAR_HEAP_VADDR + offset;
    out[n++] = NEW_LINEAR_HEAP_VADDR + offset;
    return n;
}

// Under mark_mutex: restores the pointers of guard page i where the rasterizer doesn't cache it
void PageMarks::GuardUnmarkLocked(int i) {
    guard_seq[i] = 0;
    guard_gen[i]++;
    guard_epoch++;
    VAddr aliases[2];
    const int n = GuardAliases(i, aliases);
    for (int a = 0; a < n; a++) {
        if (host.IsCached(aliases[a]))
            continue;
        for (auto& page_table : page_table_list) {
            PageType& type = page_table->attributes[aliases[a] >> CITRA_PAGE_BITS];
            if (type != PageType::RasterizerCachedMemory)
                continue;
            // Pointer before type, as in RasterizerMarkRegionCached
            page_table->pointers[aliases[a] >> CITRA_PAGE_BITS] = host.RasterizerPointer(aliases[a]);
            std::atomic_thread_fence(std::memory_order_release);
            type = PageType::Memory;
            Fastmem::Touch(page_table.get(), aliases[a] >> CITRA_PAGE_BITS);
        }
    }
    GpuThread::g_guard.unmarks++;
}

// When guard marks the page, a write waits until the GPU thread has read it, and the page is
// unmarked once it has. True when the rasterizer doesn't also cache the page: the caller then
// accesses it directly, without the rasterizer flush.
bool PageMarks::GuardAccessMarked(int i, VAddr vaddr, bool write) {
    if (GpuThread::OnGpuThread())
        return !host.IsCached(vaddr);
    auto& g = GpuThread::g_guard;
    (write ? g.writes : g.reads)++;
    // Reads leave the page marked: guard_seq may be older than the item that last marked the
    // range (GuardGpuRead's fast path), so only the read ranges know who still reads it
    if (!write)
        return !host.IsCached(vaddr);
    GuardWrite(i);
    return !host.IsCached(vaddr);
}

// A CPU write to guarded page i (emulation thread): copies for the items still reading it, then unmarks
void PageMarks::GuardWrite(int i) {
    auto& g = GpuThread::g_guard;
    // predasync: the worker may still be marking or have unmerged read ranges
    GpuThread::PredDrainIfPending(GpuThread::DrainWrite);
    if (GpuThread::g_guard_time) [[unlikely]] {
        const u64 dt = NowUs() - guard_marked_at[i];
        static constexpr u64 edges[7] = {100, 250, 500, 1000, 2000, 4000, 8000};
        u32 b = 0;
        while (b < 7 && dt >= edges[b])
            b++;
        g.write_after[b]++;
    }
    const bool first_write = !guard_written[i];
    guard_written[i] = 1;
    guard_any_written.store(true, std::memory_order_relaxed);
    if (GpuThread::HasUnfinishedReads()) {
        // The unfinished items that read the page get a copy of what they read
        const PAddr page = static_cast<u32>(i) < GuardFcramPages
                               ? FCRAM_PADDR + (static_cast<u32>(i) << CITRA_PAGE_BITS)
                               : VRAM_PADDR + ((i - GuardFcramPages) << CITRA_PAGE_BITS);
        if (GpuThread::CopyBeforeWrite(
                page, page + CITRA_PAGE_SIZE,
                [](void* ctx, PAddr a) -> const u8* {
                    return static_cast<PageMarks*>(ctx)->host.PhysicalPointer(a);
                },
                this))
            guard_hot[i] = static_cast<u32>(GpuThread::NextSeq());
    }
    if (first_write && GpuThread::g_inplace_wait) {
        // (the draws the GPU thread still runs are done: waited for above, or they read a copy)
        const u32 bound = guard_in_place[i].load(std::memory_order_acquire), now = NowMs();
        if (GuardRules::InPlaceWriteDrains(first_write, GpuThread::g_inplace_wait, bound, now,
                                           guard_drained)) {
            guard_drained = now;
            GpuThread::DrainGpu();
        }
    }
    std::scoped_lock lock{mark_mutex};
    GuardUnmarkLocked(i);
}

// Under mark_mutex: guard page i loses its pointer in every page table where it is plain Memory
void PageMarks::GuardMarkPage(int i) {
    VAddr aliases[2];
    const int n = GuardAliases(i, aliases);
    for (int a = 0; a < n; a++) {
        for (auto& page_table : page_table_list) {
            PageType& type = page_table->attributes[aliases[a] >> CITRA_PAGE_BITS];
            if (type != PageType::Memory)
                continue; // unmapped, a watchpoint, or already rasterizer-cached
            type = PageType::RasterizerCachedMemory;
            std::atomic_thread_fence(std::memory_order_release);
            page_table->pointers[aliases[a] >> CITRA_PAGE_BITS] = nullptr;
            Fastmem::Touch(page_table.get(), aliases[a] >> CITRA_PAGE_BITS);
        }
    }
}

bool PageMarks::GuardGpuRead(PAddr start, u32 size, u32 seq) {
    if (size == 0 || seq == 0)
        return false;
    // Marked before, nothing unmarked since, not hot then: every page is still marked
    struct RangeMark {
        PAddr start;
        u32 size, epoch;
    };
    static std::array<RangeMark, 8192> marks{};
    RangeMark& m = marks[((start >> 4) ^ (size * 40503u)) & (marks.size() - 1)];
    if (m.start == start && m.size == size && m.epoch == guard_epoch) {
        GpuThread::g_guard.range_hits++;
        return false;
    }
    // One pass: mark, and note whether a page is hot (still marked then: a CPU write finds the
    // range copied, no wait, and keeps it hot) or can't be guarded
    constexpr u32 HotItems = 64;
    bool hot = false, guardable = true;
    const u64 end = static_cast<u64>(start) + size;
    auto& g = GpuThread::g_guard;
    g.ranges++;
    std::scoped_lock lock{mark_mutex};
    for (u64 p = start & ~CITRA_PAGE_MASK; p < end; p += CITRA_PAGE_SIZE) {
        const int i = GuardIndex(static_cast<PAddr>(p));
        if (i < 0) {
            guardable = false;
            continue;
        }
        if (guard_hot[i] != 0 && seq - guard_hot[i] < HotItems)
            hot = true;
        u32& last = guard_seq[i];
        const bool marked = last != 0;
        last = seq;
        if (GpuThread::g_guard_time) [[unlikely]]
            guard_marked_at[i] = NowUs();
        if (marked)
            continue;
        g.pages_marked++;
        GuardMarkPage(i);
    }
    if (!hot && guardable)
        m = {start, size, guard_epoch};
    return hot;
}

void PageMarks::GuardInPlaceMark(PAddr start, u32 size) {
    const u32 now = NowMs();
    const u64 end = static_cast<u64>(start) + size;
    for (u64 p = start & ~CITRA_PAGE_MASK; p < end; p += CITRA_PAGE_SIZE) {
        const int i = GuardIndex(static_cast<PAddr>(p));
        if (i >= 0)
            guard_in_place[i].store(now, std::memory_order_release);
    }
}

// ---- GPU-thread flushes ----

/// Whether a CPU read of [start, start + size) has to wait for the GPU thread
bool PageMarks::ReadNeedsGpu(VAddr start, u32 size) {
    // predasync: write-map marks of queued commands may still be on the worker. Marks only
    // accumulate, so a "may be written" now stays so (and the caller's RunSync waits for the
    // worker's slots anyway); only a "not written" needs the worker drained and a second look
    if (ReadNeedsGpuNow(start, size))
        return true;
    if (!GpuThread::g_pred_first_pending || GpuThread::g_pred_emu_marks)
        return false;
    GpuThread::PredDrain(GpuThread::DrainRead);
    return ReadNeedsGpuNow(start, size);
}

// flushclear: flush whole pages, then (the GPU queue drained by RunSync) mark them clean: the
// next read of these pages does not wait until new GPU work marks them
bool PageMarks::FlushClear(VAddr start, u32 size) {
    const VAddr ps = start & ~CITRA_PAGE_MASK;
    const VAddr pe = (start + size + CITRA_PAGE_MASK) & ~CITRA_PAGE_MASK;
    GpuThread::RunSync([&] { host.FlushVirtualRegion(ps, pe - ps, FlushMode::Flush); }, 4);
    ForLinearRegions(ps, pe, VideoCore::GpuWriteMap::vram_map, [](VAddr s, VAddr e, PAddr paddr) {
        VideoCore::GpuWriteMap::Clear(paddr, e - s);
    });
    return true;
}

// asyncinv: the GPU never writes these pages (write map), so no dirty surface can be lost; the
// queued invalidation runs after the work queued before it, as RunSync's would, but the CPU
// doesn't wait. Whole pages, one item per page until other work is queued (Pokemon OR: ~1,000
// byte writes per 5 s on two pages)
bool PageMarks::AsyncInvalidate(VAddr start, u32 size) {
    const VAddr ps = start & ~CITRA_PAGE_MASK;
    const VAddr pe = (start + size + CITRA_PAGE_MASK) & ~CITRA_PAGE_MASK;
    const u64 last = GpuThread::NextSeq() - 1;
    for (const auto& [page, seq] : async_recent)
        if (page == ps && seq == last && pe - ps == CITRA_PAGE_SIZE) {
            async_deduped++;
            return true;
        }
    // Items still queued read the pages as they were (surface uploads: PatchFromSnapshots)
    if (GpuThread::Completed() < last) {
        for (VAddr p = ps; p < pe; p += CITRA_PAGE_SIZE) {
            PAddr pa = 0;
            if (p >= LINEAR_HEAP_VADDR && p < LINEAR_HEAP_VADDR_END)
                pa = FCRAM_PADDR + (p - LINEAR_HEAP_VADDR);
            else if (p >= NEW_LINEAR_HEAP_VADDR && p < NEW_LINEAR_HEAP_VADDR_END)
                pa = FCRAM_PADDR + (p - NEW_LINEAR_HEAP_VADDR);
            if (pa)
                GpuThread::SnapshotPage(pa, host.RasterizerPointer(p));
        }
        async_snapped++;
    }
    // invexact: on the end pages, only the bytes the GPU doesn't write (write_map.h AsyncInvRange)
    VAddr is = ps, ie = pe;
    if (VideoCore::GpuWriteMap::inv_exact) {
        PAddr pa = 0;
        if (start >= LINEAR_HEAP_VADDR && start < LINEAR_HEAP_VADDR_END)
            pa = FCRAM_PADDR + (start - LINEAR_HEAP_VADDR);
        else if (start >= NEW_LINEAR_HEAP_VADDR && start < NEW_LINEAR_HEAP_VADDR_END)
            pa = FCRAM_PADDR + (start - NEW_LINEAR_HEAP_VADDR);
        if (pa) {
            const auto r = VideoCore::GpuWriteMap::AsyncInvRange(pa, size);
            is = start - (pa - r.lo);
            ie = start + (r.hi - pa);
        }
    }
    GpuThread::Push([this, is, ie] { host.FlushVirtualRegion(is, ie - is, FlushMode::Invalidate); });
    async_recent[async_next++ % async_recent.size()] = {ps, last + 1};
    async_pushed++;
    if (VideoCore::GpuWriteMap::inv_log) [[unlikely]]
        InvLog(start, size, 9, 0); // pa34 (bet R): which CPU writes queue invalidations (mode 9 = async)
    if (VideoCore::GpuWriteMap::inv_log) [[unlikely]] {
        static auto t = std::chrono::steady_clock::now();
        if (std::chrono::steady_clock::now() - t > std::chrono::seconds(5)) {
            LOG_INFO(HW_Memory, "ASYNCINV per 5 s: {} queued ({} with snapshots), {} deduped; sw transfers reading snapshotted pages {}",
                     async_pushed, async_snapped, async_deduped,
                     GpuThread::g_snap_misses.exchange(0));
            async_pushed = async_deduped = async_snapped = 0;
            t = std::chrono::steady_clock::now();
        }
    }
    return true;
}

// P3: the rasterizer cache belongs to the GPU thread; wait for it to get here
void PageMarks::FlushOffGpuThreadSlow(VAddr start, u32 size, FlushMode mode) {
    // A read needs the GPU thread only where the GPU may have written (write_map.h); outside the
    // linear heaps and VRAM there is nothing to flush at all
    if (mode == FlushMode::Flush && !ReadNeedsGpu(start, size)) {
        WiiUMeas::SkippedSync();
        return;
    }
    // vrammap: a read wholly in VRAM clears its pages too (ALBW read VRAM 4 bytes per wait)
    const bool in_vram = start >= VRAM_VADDR && start + size <= VRAM_VADDR_END;
    if (mode == FlushMode::Flush &&
        (VideoCore::GpuWriteMap::clear_after_sync || (VideoCore::GpuWriteMap::vram_map && in_vram))) {
        FlushClear(start, size);
        return;
    }
    if (mode == FlushMode::Invalidate && VideoCore::GpuWriteMap::async_inv &&
        !ReadNeedsGpu(start, size)) {
        AsyncInvalidate(start, size);
        return;
    }
    if (VideoCore::GpuWriteMap::inv_log) [[unlikely]] {
        const auto t0 = std::chrono::steady_clock::now();
        GpuThread::RunSync([&] { host.FlushVirtualRegion(start, size, mode); }, 4);
        InvLog(start, size, static_cast<u32>(mode),
               static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count()));
        return;
    }
    GpuThread::RunSync([&] { host.FlushVirtualRegion(start, size, mode); }, 4);
}

/// invlog=1: CPU accesses that waited for the GPU thread (RunSync, site 4), per 4 KB page and
/// mode, with the guest PC and whether the write map says the GPU may write the page
void PageMarks::InvLog(VAddr start, u32 size, u32 mode, u64 us) {
    struct Entry {
        u32 page, mode, pc, count, bytes, gpu_may_write, lo, hi; // lo, hi: lowest offset read, highest end
        u64 us;
    };
    static std::vector<Entry> entries;
    static auto last = std::chrono::steady_clock::now();
    static u64 total_us = 0, total = 0;
    const u32 page = start & ~CITRA_PAGE_MASK;
    const bool may = ReadNeedsGpu(start, size);
    total++;
    total_us += us;
    auto it = std::find_if(entries.begin(), entries.end(), [&](const Entry& e) {
        return e.page == page && e.mode == mode;
    });
    if (it == entries.end()) {
        entries.push_back({page, mode, 0, 0, 0, 0, CITRA_PAGE_SIZE, 0, 0});
        it = entries.end() - 1;
    }
    it->count++;
    it->bytes += size;
    it->us += us;
    it->gpu_may_write += may;
    it->lo = std::min(it->lo, start - page);
    it->hi = std::max(it->hi, start - page + size);
    it->pc = host.GetPC();
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(5))
        return;
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.us != b.us ? a.us > b.us : a.count > b.count; });
    std::string text;
    for (size_t i = 0; i < entries.size() && i < 16; i++) {
        const Entry& e = entries[i];
        text += fmt::format(" {:08x}/m{} n={} B={} us={} gpuw={} pc={:08x} off={:x}-{:x};", e.page, e.mode,
                            e.count, e.bytes, e.us, e.gpu_may_write, e.pc, e.lo, e.hi);
    }
    LOG_INFO(HW_Memory, "INVLOG per 5 s: {} syncs {} ms, {} pages:{}", total, total_us / 1000,
             entries.size(), text);
    entries.clear();
    total = total_us = 0;
    last = now;
}

} // namespace Memory
