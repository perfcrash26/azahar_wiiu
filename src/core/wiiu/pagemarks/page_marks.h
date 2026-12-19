// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Wii U page marks: what MemorySystem does about the GPU thread (P3) and the dspasync worker.
//   vtxguard: pages a queued GPU item will read lose their pointer (RasterizerCachedMemory), so a
//     CPU write there takes the slow path, which copies the range for the items still reading it
//     (or waits) and unmarks the page.
//   dspasync trap: while the DSP frame is computed on another core, the DSP shared-memory pages
//     have no pointer; a slow-path access joins the worker first.
//   Page retries: with the GPU thread (un)marking pages, an access may see Memory without a
//     pointer; it looks again.
//   GPU-thread flushes: a CPU access to rasterizer-cached memory waits for the GPU thread only
//     where the GPU may have written (write map); asyncinv queues invalidations instead; invlog.
// MemorySystem::Impl owns one PageMarks and calls it from its slow paths (core/memory.cpp).

#pragma once

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>
#include "common/common_types.h"
#include "core/memory.h"
#include "core/wiiu/pagemarks/write_map.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"
#include "video_core/wiiu_meas.h"

namespace Memory {

class PageMarks {
public:
    /// What the marks need from MemorySystem::Impl
    class Host {
    public:
        virtual bool IsCached(VAddr vaddr) = 0;                    ///< RasterizerCacheMarker
        virtual MemoryRef RasterizerPointer(VAddr vaddr) const = 0; ///< GetPointerForRasterizerCache
        virtual const u8* PhysicalPointer(PAddr paddr) = 0;
        virtual u32 GetPC() const = 0;
        /// The upstream flush (rasterizer calls), run on the GPU thread
        virtual void FlushVirtualRegion(VAddr start, u32 size, FlushMode mode) = 0;

    protected:
        ~Host() = default;
    };

    PageMarks(Host& host, std::vector<std::shared_ptr<PageTable>>& page_tables, const u8* dsp_ram,
              const PAddr& plugin_fb_address);
    ~PageMarks();

    // ---- dspasync trap ----
    /// A slow-path access to vaddr while trapped: joins the DSP worker (which untraps); true then.
    /// kind (dspjoinlog): 0 read, 1 write, 2 pointer, 3 block read, 4 block write
    bool DspTrapHit(VAddr vaddr, u8 kind = 0) {
        if (!dsp_trapped || vaddr < DspTrapBegin || vaddr >= DspTrapEnd)
            return false;
        return DspJoin(vaddr, kind);
    }
    /// dspasync (emulation thread): while on, the DSP shared-memory pages have no pointer, so
    /// every access takes the slow path, which first calls the join set by SetDspJoin (the join
    /// waits for the DSP frame computed on another core and turns the trap off)
    void DspTrap(bool on);
    void SetDspJoin(void (*join)(void*), void* ctx);

    // ---- page retries ----
    /// A page seen as Memory without a pointer: true when it has a pointer or another type by now
    bool PageChanged(PageTable& page_table, VAddr vaddr);
    /// The host page of a Memory page for the block functions; nullptr: changed meanwhile, look again
    u8* MemoryPage(PageTable& page_table, VAddr vaddr, u8 why) {
        u8* page = page_table.pointers[vaddr >> CITRA_PAGE_BITS];
        return page ? page : MemoryPageRetry(page_table, vaddr, why);
    }

    // ---- vtxguard ----
    /// A slow-path CPU access to vaddr (emulation thread): true when the access may go to memory
    /// directly, without the rasterizer flush (see MemorySystem::Impl's Read / Write)
    bool GuardAccess(VAddr vaddr, bool write) {
        if (!VideoCore::GpuThread::g_guard_on)
            return false;
        const int i = GuardIndexOfVirtual(vaddr);
        if (i < 0)
            return false;
        if (guard_seq[i] == 0) // written only by this thread
            return false;
        return GuardAccessMarked(i, vaddr, write);
    }
    /// vtxguard (emulation thread, predictirq): queued item `seq` will read [start, start + size)
    /// on the GPU thread (vertex arrays, indices). CPU accesses to those pages take the slow
    /// path, and a CPU write there first waits until the GPU thread has finished that item: the
    /// game may rewrite vertex data once it has the (predicted) interrupt, the GPU thread may not
    /// have read it yet (NSMB2's one-frame torn terrain, console p48-p50)
    /// Returns true when the range touches a page the CPU wrote while it was guarded within the
    /// last ~64 items ("hot": the caller copies the range now instead of guarding it)
    bool GuardGpuRead(PAddr start, u32 size, u32 seq);
    /// vtxguard (GPU thread): whether the CPU ever wrote a page of the range while it was guarded.
    /// Such arrays aren't bound in place (GX2 would read them after the GPU thread is done).
    bool GuardWritten(PAddr start, u32 size) {
        if (!guard_any_written.load(std::memory_order_relaxed))
            return false; // no guarded page written yet (MK7): skip the walk over big spans
        const u64 end = static_cast<u64>(start) + size;
        for (u64 p = start & ~CITRA_PAGE_MASK; p < end; p += CITRA_PAGE_SIZE) {
            const int i = GuardIndex(static_cast<PAddr>(p));
            if (i >= 0 && guard_written[i])
                return true;
        }
        return false;
    }
    /// inplacewait: GX2 will read the range in place (GPU thread)
    void GuardInPlace(PAddr start, u32 size) {
        if (VideoCore::GpuThread::g_inplace_wait)
            GuardInPlaceMark(start, size);
    }
    /// vtxguard (emulation thread): a value that changes whenever a page of the range may have
    /// been written since it was guarded (bumped on every unmark); ~0u when a page can't be guarded
    u32 GuardGeneration(PAddr start, u32 size) {
        const u64 end = static_cast<u64>(start) + size;
        u32 sum = 0;
        for (u64 p = start & ~CITRA_PAGE_MASK; p < end; p += CITRA_PAGE_SIZE) {
            const int i = GuardIndex(static_cast<PAddr>(p));
            if (i < 0 || guard_seq[i] == 0)
                return ~0u; // unguarded: writes would go unseen
            sum += guard_gen[i] * 2654435761u + static_cast<u32>(i);
        }
        return sum == ~0u ? 0 : sum;
    }
    /// vtxguard: changes on every unmark or remap (a range marked at the same epoch is still marked)
    u32 GuardEpoch() const {
        return guard_epoch;
    }
    /// MapPages: remapped pages lose their marks
    void Remapped() {
        guard_epoch++;
    }
    /// RasterizerMarkRegionCached: whether the page stays without a pointer (guarded)
    bool Guarded(PAddr paddr) const {
        const int guard = GuardIndex(paddr);
        return guard >= 0 && guard_seq[guard] != 0;
    }
    /// Orders marking against RasterizerMarkRegionCached on the GPU thread
    std::mutex& MarkMutex() {
        return mark_mutex;
    }

    // ---- GPU-thread flushes ----
    /// RasterizerFlushVirtualRegion off the GPU thread (P3): waits for it, or skips / queues.
    /// A read needs the GPU thread only where the GPU may have written (write_map.h); outside the
    /// linear heaps and VRAM there is nothing to flush at all (the common case, inline)
    void FlushOffGpuThread(VAddr start, u32 size, FlushMode mode) {
        if (mode == FlushMode::Flush && !ReadNeedsGpuNow(start, size) &&
            (!VideoCore::GpuThread::g_pred_first_pending || VideoCore::GpuThread::g_pred_emu_marks)) {
            WiiUMeas::SkippedSync();
            return;
        }
        FlushOffGpuThreadSlow(start, size, mode);
    }

private:
    static constexpr VAddr DspTrapBegin = DSP_RAM_VADDR + 0x50000;
    static constexpr VAddr DspTrapEnd = DSP_RAM_VADDR + 0x80000;
    static constexpr u32 GuardFcramPages = FCRAM_N3DS_SIZE >> CITRA_PAGE_BITS;
    static constexpr u32 GuardPages = GuardFcramPages + (VRAM_SIZE >> CITRA_PAGE_BITS);

    static int GuardIndex(PAddr p) {
        if (p >= FCRAM_PADDR && p < FCRAM_N3DS_PADDR_END)
            return static_cast<int>((p - FCRAM_PADDR) >> CITRA_PAGE_BITS);
        if (p >= VRAM_PADDR && p < VRAM_PADDR_END)
            return static_cast<int>(GuardFcramPages + ((p - VRAM_PADDR) >> CITRA_PAGE_BITS));
        return -1;
    }
    static int GuardIndexOfVirtual(VAddr v) {
        if (v >= LINEAR_HEAP_VADDR && v < LINEAR_HEAP_VADDR_END)
            return GuardIndex(FCRAM_PADDR + (v - LINEAR_HEAP_VADDR));
        if (v >= NEW_LINEAR_HEAP_VADDR && v < NEW_LINEAR_HEAP_VADDR_END)
            return GuardIndex(FCRAM_PADDR + (v - NEW_LINEAR_HEAP_VADDR));
        if (v >= VRAM_VADDR && v < VRAM_VADDR_END)
            return GuardIndex(VRAM_PADDR + (v - VRAM_VADDR));
        return -1;
    }
    /// Calls fn(s, e, paddr of s) for the part of [start, end) in each linear heap (and VRAM)
    template <typename Fn>
    static void ForLinearRegions(VAddr start, VAddr end, bool vram, Fn&& fn) {
        const auto region = [&](VAddr region_start, VAddr region_end, PAddr paddr_region_start) {
            if (start >= region_end || end <= region_start)
                return;
            const VAddr s = std::max(start, region_start), e = std::min(end, region_end);
            fn(s, e, paddr_region_start + (s - region_start));
        };
        region(LINEAR_HEAP_VADDR, LINEAR_HEAP_VADDR_END, FCRAM_PADDR);
        region(NEW_LINEAR_HEAP_VADDR, NEW_LINEAR_HEAP_VADDR_END, FCRAM_PADDR);
        if (vram)
            region(VRAM_VADDR, VRAM_VADDR_END, VRAM_PADDR);
    }
    bool ReadNeedsGpuNow(VAddr start, u32 size) const {
        const VAddr end = start + size;
        bool needs = false;
        ForLinearRegions(start, end, true, [&](VAddr s, VAddr e, PAddr paddr) {
            needs = needs || VideoCore::GpuWriteMap::MayBeWritten(paddr, e - s);
        });
        if (plugin_fb_address && start < PLUGIN_3GX_FB_VADDR_END && end > PLUGIN_3GX_FB_VADDR)
            needs = true;
        return needs;
    }

    bool DspJoin(VAddr vaddr, u8 kind);
    u8* MemoryPageRetry(PageTable& page_table, VAddr vaddr, u8 why);
    bool GuardAccessMarked(int i, VAddr vaddr, bool write);
    void GuardInPlaceMark(PAddr start, u32 size);
    void FlushOffGpuThreadSlow(VAddr start, u32 size, FlushMode mode);
    static int GuardAliases(int i, VAddr out[2]);
    void GuardUnmarkLocked(int i);
    void GuardMarkPage(int i);
    void GuardWrite(int i);
    bool ReadNeedsGpu(VAddr start, u32 size);
    bool FlushClear(VAddr start, u32 size);
    bool AsyncInvalidate(VAddr start, u32 size);
    void InvLog(VAddr start, u32 size, u32 mode, u64 us);

    Host& host;
    std::vector<std::shared_ptr<PageTable>>& page_table_list;
    const u8* const dsp_ram;
    const PAddr& plugin_fb_address; // MemorySystem::Impl's (3GX plugin framebuffer)

    // dspasync: the shared-memory regions (DSP RAM 0x50000-0x80000) trapped while the DSP frame
    // is computed on another core; a slow-path access there joins it first
    bool dsp_trapped = false;
    void (*dsp_join)(void*) = nullptr;
    void* dsp_join_ctx = nullptr;

    // vtxguard: per physical page (FCRAM, then VRAM) the last queued item that reads it, 0 when
    // unmarked. A marked page is RasterizerCachedMemory without a pointer in every page table
    // (unless it was a watchpoint page). mark_mutex orders this against
    // RasterizerMarkRegionCached on the GPU thread.
    std::unique_ptr<u32[]> guard_seq = std::make_unique<u32[]>(GuardPages);
    // The item seq of the last CPU write that hit the page while an unfinished item read it
    std::unique_ptr<u32[]> guard_hot = std::make_unique<u32[]>(GuardPages);
    // Set once the CPU writes the page while it is guarded (sticky; read by the GPU thread)
    std::unique_ptr<u8[]> guard_written = std::make_unique<u8[]>(GuardPages);
    // guardtime=1: when each guarded page was last marked (steady_clock us)
    std::unique_ptr<u64[]> guard_marked_at = std::make_unique<u64[]>(GuardPages);
    // Bumped whenever the page is unmarked: CPU writes go unseen until it is marked again
    std::unique_ptr<u32[]> guard_gen = std::make_unique<u32[]>(GuardPages);
    // Bumped on every unmark (and remap): unchanged since a range was marked = still all marked
    u32 guard_epoch = 1;
    std::atomic<bool> guard_any_written{false}; // any guard_written page (read by the GPU thread)
    // inplacewait: when GX2 last got a draw that reads the page in place (ms, 0 = never), and the
    // last DrainGpu
    std::unique_ptr<std::atomic<u32>[]> guard_in_place =
        std::make_unique<std::atomic<u32>[]>(GuardPages);
    u32 guard_drained = 0;
    std::mutex mark_mutex;

    // asyncinv: pages whose invalidation was queued, with the item sequence number (dedupe)
    std::array<std::pair<VAddr, u64>, 8> async_recent{};
    u32 async_next = 0;
    u64 async_pushed = 0, async_deduped = 0, async_snapped = 0;
};

} // namespace Memory
