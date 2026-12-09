// Copyright 2014-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <bit>
#include <vector>
#include <array>
#include <chrono>
#include <atomic>
#include <csignal>
#include <cstring>
#include <mutex>
#include <boost/serialization/array.hpp>
#include <boost/serialization/binary_object.hpp>
#include "audio_core/dsp_interface.h"
#include "common/archives.h"
#include "common/assert.h"
#include "common/atomic_ops.h"
#include "common/common_types.h"
#include "common/logging/log.h"
#include "common/optional_helper.h"
#include "common/settings.h"
#include "common/swap.h"
#include "core/arm/arm_interface.h"
#include "core/arm/exception_handler.h"
#include "core/core.h"
#ifdef ENABLE_GDBSTUB
#include "core/gdbstub/gdbstub.h"
#endif
#include "core/global.h"
#include "core/hle/kernel/process.h"
#include "core/hle/service/plgldr/plgldr.h"
#include "core/memory.h"
#include "core/arm/dyncom/guest_prof.h"
#include "core/wiiu_fastmem.h"
#include "video_core/gpu_thread.h"
#include "video_core/gpu_write_map.h"
#include "video_core/wiiu_meas.h"
#include "video_core/gpu.h"
#include "video_core/renderer_base.h"

SERIALIZE_EXPORT_IMPL(Memory::MemorySystem::BackingMemImpl<Memory::Region::FCRAM>)
SERIALIZE_EXPORT_IMPL(Memory::MemorySystem::BackingMemImpl<Memory::Region::VRAM>)
SERIALIZE_EXPORT_IMPL(Memory::MemorySystem::BackingMemImpl<Memory::Region::DSP>)
SERIALIZE_EXPORT_IMPL(Memory::MemorySystem::BackingMemImpl<Memory::Region::N3DS>)

#ifndef SIGTRAP
constexpr u32 SIGTRAP = 5;
#endif

#ifndef SIGSEGV
constexpr u32 SIGSEGV = 11;
#endif

namespace Memory {

void PageTable::Clear() {
    pointers.raw.fill(nullptr);
    pointers.refs.fill(MemoryRef());
    attributes.fill(PageType::Unmapped);
}

class RasterizerCacheMarker {
public:
    void Mark(VAddr addr, bool cached) {
        bool* p = At(addr);
        if (p)
            *p = cached;
    }

    bool IsCached(VAddr addr) {
        bool* p = At(addr);
        if (p)
            return *p;
        return false;
    }

private:
    bool* At(VAddr addr) {
        if (addr >= VRAM_VADDR && addr < VRAM_VADDR_END) {
            return &vram[(addr - VRAM_VADDR) / CITRA_PAGE_SIZE];
        }
        if (addr >= LINEAR_HEAP_VADDR && addr < LINEAR_HEAP_VADDR_END) {
            return &linear_heap[(addr - LINEAR_HEAP_VADDR) / CITRA_PAGE_SIZE];
        }
        if (addr >= NEW_LINEAR_HEAP_VADDR && addr < NEW_LINEAR_HEAP_VADDR_END) {
            return &new_linear_heap[(addr - NEW_LINEAR_HEAP_VADDR) / CITRA_PAGE_SIZE];
        }
        if (addr >= PLUGIN_3GX_FB_VADDR && addr < PLUGIN_3GX_FB_VADDR_END) {
            return &plugin_fb[(addr - PLUGIN_3GX_FB_VADDR) / CITRA_PAGE_SIZE];
        }
        return nullptr;
    }

    std::array<bool, VRAM_SIZE / CITRA_PAGE_SIZE> vram{};
    std::array<bool, LINEAR_HEAP_SIZE / CITRA_PAGE_SIZE> linear_heap{};
    std::array<bool, NEW_LINEAR_HEAP_SIZE / CITRA_PAGE_SIZE> new_linear_heap{};
    std::array<bool, PLUGIN_3GX_FB_SIZE / CITRA_PAGE_SIZE> plugin_fb{};

    static_assert(sizeof(bool) == 1);
    friend class boost::serialization::access;
    template <typename Archive>
    void serialize(Archive& ar, const unsigned int file_version) {
        ar & vram;
        ar & linear_heap;
        ar & new_linear_heap;
        ar & plugin_fb;
    }
};

class MemorySystem::Impl {
public:
    // Visual Studio would try to allocate these on compile time
    // if they are std::array which would exceed the memory limit.
    // 128 KB-aligned (C4 fastmem maps it into a window in 128 KB blocks), zeroed as make_unique was
    std::unique_ptr<u8[], void (*)(void*)> fcram{[] {
        void* p = std::aligned_alloc(0x20000, Memory::FCRAM_N3DS_SIZE);
        ASSERT(p);
        std::memset(p, 0, Memory::FCRAM_N3DS_SIZE);
        return static_cast<u8*>(p);
    }(), std::free};
    std::unique_ptr<u8[]> vram = std::make_unique<u8[]>(Memory::VRAM_SIZE);
    std::unique_ptr<u8[]> n3ds_extra_ram = std::make_unique<u8[]>(Memory::N3DS_EXTRA_RAM_SIZE);
    std::unique_ptr<u8[]> dsp_ram = std::make_unique<u8[]>(Memory::DSP_RAM_SIZE);

    Core::System& system;
    std::shared_ptr<PageTable> current_page_table = nullptr;
    RasterizerCacheMarker cache_marker;
    std::vector<std::shared_ptr<PageTable>> page_table_list;

    // dspasync: the shared-memory regions (DSP RAM 0x50000-0x80000) trapped while the DSP frame
    // is computed on another core; a slow-path access there joins it first
    static constexpr VAddr DspTrapBegin = DSP_RAM_VADDR + 0x50000;
    static constexpr VAddr DspTrapEnd = DSP_RAM_VADDR + 0x80000;
    bool dsp_trapped = false;
    void (*dsp_join)(void*) = nullptr;
    void* dsp_join_ctx = nullptr;
    // kind (dspjoinlog): 0 read, 1 write, 2 pointer, 3 block read, 4 block write
    bool DspTrapHit(VAddr vaddr, u8 kind = 0) {
        if (!dsp_trapped || vaddr < DspTrapBegin || vaddr >= DspTrapEnd)
            return false;
        if (g_dsp_log) [[unlikely]] {
            g_dsp_trap_off = vaddr - DSP_RAM_VADDR;
            g_dsp_trap_kind = kind;
            g_dsp_trap_pc = GetPC();
        }
        dsp_join(dsp_join_ctx); // calls DspTrap(false)
        return true;
    }
    void DspTrapSet(bool on) {
        if (on == dsp_trapped)
            return;
        dsp_trapped = on;
        const u8* const begin = dsp_ram.get();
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

    // vtxguard: per physical page (FCRAM, then VRAM) the last queued item that reads it, 0 when
    // unmarked. A marked page is RasterizerCachedMemory without a pointer in every page table
    // (unless it was a watchpoint page). mark_mutex orders this against
    // RasterizerMarkRegionCached on the GPU thread.
    static constexpr u32 GuardFcramPages = FCRAM_N3DS_SIZE >> CITRA_PAGE_BITS;
    static constexpr u32 GuardPages = GuardFcramPages + (VRAM_SIZE >> CITRA_PAGE_BITS);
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
    std::mutex mark_mutex;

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
    // The virtual pages of guard page i (the linear heaps, or VRAM); returns how many
    static int GuardAliases(int i, VAddr out[2]) {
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
    void GuardUnmarkLocked(int i) {
        guard_seq[i] = 0;
        guard_gen[i]++;
        guard_epoch++;
        VAddr aliases[2];
        const int n = GuardAliases(i, aliases);
        for (int a = 0; a < n; a++) {
            if (cache_marker.IsCached(aliases[a]))
                continue;
            for (auto& page_table : page_table_list) {
                PageType& type = page_table->attributes[aliases[a] >> CITRA_PAGE_BITS];
                if (type != PageType::RasterizerCachedMemory)
                    continue;
                // Pointer before type, as in RasterizerMarkRegionCached
                page_table->pointers[aliases[a] >> CITRA_PAGE_BITS] =
                    GetPointerForRasterizerCache(aliases[a]);
                std::atomic_thread_fence(std::memory_order_release);
                type = PageType::Memory;
                Fastmem::Touch(page_table.get(), aliases[a] >> CITRA_PAGE_BITS);
            }
        }
        VideoCore::GpuThread::g_guard.unmarks++;
    }

    /// A slow-path CPU access to vaddr (emulation thread): when guard marks the page, a write
    /// waits until the GPU thread has read it, and the page is unmarked once it has. True when
    /// the rasterizer doesn't also cache the page: the caller then accesses it directly, without
    /// the rasterizer flush.
    static u64 NowUs() {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count());
    }
    bool GuardAccess(VAddr vaddr, bool write) {
        if (!VideoCore::GpuThread::g_guard_on)
            return false;
        const int i = GuardIndexOfVirtual(vaddr);
        if (i < 0)
            return false;
        if (guard_seq[i] == 0) // written only by this thread
            return false;
        if (VideoCore::GpuThread::OnGpuThread())
            return !cache_marker.IsCached(vaddr);
        auto& g = VideoCore::GpuThread::g_guard;
        (write ? g.writes : g.reads)++;
        // Reads leave the page marked: guard_seq may be older than the item that last marked the
        // range (GuardGpuRead's fast path), so only the read ranges know who still reads it
        if (!write)
            return !cache_marker.IsCached(vaddr);
        // predasync: the worker may still be marking or have unmerged read ranges
        VideoCore::GpuThread::PredDrainIfPending(VideoCore::GpuThread::DrainWrite);
        if (VideoCore::GpuThread::g_guard_time) [[unlikely]] {
            const u64 dt = NowUs() - guard_marked_at[i];
            static constexpr u64 edges[7] = {100, 250, 500, 1000, 2000, 4000, 8000};
            u32 b = 0;
            while (b < 7 && dt >= edges[b])
                b++;
            g.write_after[b]++;
        }
        guard_written[i] = 1;
        guard_any_written.store(true, std::memory_order_relaxed);
        if (VideoCore::GpuThread::HasUnfinishedReads()) {
            // The unfinished items that read the page get a copy of what they read
            const PAddr page = static_cast<u32>(i) < GuardFcramPages
                                   ? FCRAM_PADDR + (static_cast<u32>(i) << CITRA_PAGE_BITS)
                                   : VRAM_PADDR + ((i - GuardFcramPages) << CITRA_PAGE_BITS);
            if (VideoCore::GpuThread::CopyBeforeWrite(
                    page, page + CITRA_PAGE_SIZE,
                    [](void* ctx, PAddr a) -> const u8* {
                        return static_cast<Impl*>(ctx)->system.Memory().GetPhysicalPointer(a);
                    },
                    this))
                guard_hot[i] = static_cast<u32>(VideoCore::GpuThread::NextSeq());
        }
        {
            std::scoped_lock lock{mark_mutex};
            GuardUnmarkLocked(i);
        }
        return !cache_marker.IsCached(vaddr);
    }

    std::shared_ptr<BackingMem> fcram_mem;
    std::shared_ptr<BackingMem> vram_mem;
    std::shared_ptr<BackingMem> n3ds_extra_ram_mem;
    std::shared_ptr<BackingMem> dsp_mem;

    PAddr plugin_fb_address{};

    Impl(Core::System& system_);

    const u8* GetPtr(Region r) const {
        switch (r) {
        case Region::VRAM:
            return vram.get();
        case Region::DSP:
            return dsp_ram.get();
        case Region::FCRAM:
            return fcram.get();
        case Region::N3DS:
            return n3ds_extra_ram.get();
        default:
            UNREACHABLE();
        }
    }

    u8* GetPtr(Region r) {
        switch (r) {
        case Region::VRAM:
            return vram.get();
        case Region::DSP:
            return dsp_ram.get();
        case Region::FCRAM:
            return fcram.get();
        case Region::N3DS:
            return n3ds_extra_ram.get();
        default:
            UNREACHABLE();
        }
    }

    u32 GetSize(Region r) const {
        switch (r) {
        case Region::VRAM:
            return VRAM_SIZE;
        case Region::DSP:
            return DSP_RAM_SIZE;
        case Region::FCRAM:
            return FCRAM_N3DS_SIZE;
        case Region::N3DS:
            return N3DS_EXTRA_RAM_SIZE;
        default:
            UNREACHABLE();
        }
    }

    u32 GetPC() const noexcept {
        return system.GetRunningCore().GetPC();
    }

    template <bool UNSAFE>
    void ReadBlockImpl(const Kernel::Process& process, const VAddr src_addr, void* dest_buffer,
                       const std::size_t size) {
        auto& page_table = *process.vm_manager.page_table;

        std::size_t remaining_size = size;
        std::size_t page_index = src_addr >> CITRA_PAGE_BITS;
        std::size_t page_offset = src_addr & CITRA_PAGE_MASK;

        while (remaining_size > 0) {
            const std::size_t copy_amount = std::min(CITRA_PAGE_SIZE - page_offset, remaining_size);
            const VAddr current_vaddr =
                static_cast<VAddr>((page_index << CITRA_PAGE_BITS) + page_offset);

            switch (page_table.attributes[page_index]) {
            case PageType::Unmapped: {
                LOG_ERROR(
                    HW_Memory,
                    "unmapped ReadBlock @ 0x{:08X} (start address = 0x{:08X}, size = {}) at PC "
                    "0x{:08X}",
                    current_vaddr, src_addr, size, GetPC());
                std::memset(dest_buffer, 0, copy_amount);
                break;
            }
            case PageType::Memory: {
                if (!page_table.pointers[page_index])
                    DspTrapHit(current_vaddr, 3);
                DEBUG_ASSERT(page_table.pointers[page_index]);

                const u8* src_ptr = page_table.pointers[page_index] + page_offset;
                std::memcpy(dest_buffer, src_ptr, copy_amount);
                break;
            }
            case PageType::MemoryWatchpoint: {
                auto it = page_table.watchpoint_pages_map.find(page_index);
                ASSERT_MSG(it != page_table.watchpoint_pages_map.end(),
                           "Missing memory for watchpoint page");

                const u8* src_ptr = it->second.memory.GetPtr() + page_offset;
                std::memcpy(dest_buffer, src_ptr, copy_amount);
                break;
            }
            case PageType::RasterizerCachedMemory:
            case PageType::RasterizerCachedMemoryWatchpoint: {
                if (GuardAccess(current_vaddr, false)) {
                } else if constexpr (!UNSAFE) {
                    RasterizerFlushVirtualRegion(current_vaddr, static_cast<u32>(copy_amount),
                                                 FlushMode::Flush);
                }
                std::memcpy(dest_buffer, GetPointerForRasterizerCache(current_vaddr), copy_amount);
                break;
            }
            default:
                UNREACHABLE();
            }

            page_index++;
            page_offset = 0;
            dest_buffer = static_cast<u8*>(dest_buffer) + copy_amount;
            remaining_size -= copy_amount;
        }
    }

    template <bool UNSAFE>
    void WriteBlockImpl(const Kernel::Process& process, const VAddr dest_addr,
                        const void* src_buffer, const std::size_t size) {
        auto& page_table = *process.vm_manager.page_table;
        std::size_t remaining_size = size;
        std::size_t page_index = dest_addr >> CITRA_PAGE_BITS;
        std::size_t page_offset = dest_addr & CITRA_PAGE_MASK;

        while (remaining_size > 0) {
            const std::size_t copy_amount = std::min(CITRA_PAGE_SIZE - page_offset, remaining_size);
            const VAddr current_vaddr =
                static_cast<VAddr>((page_index << CITRA_PAGE_BITS) + page_offset);

            switch (page_table.attributes[page_index]) {
            case PageType::Unmapped: {
                LOG_ERROR(
                    HW_Memory,
                    "unmapped WriteBlock @ 0x{:08X} (start address = 0x{:08X}, size = {}) at PC "
                    "0x{:08X}",
                    current_vaddr, dest_addr, size, GetPC());
                break;
            }
            case PageType::Memory: {
                if (!page_table.pointers[page_index])
                    DspTrapHit(current_vaddr, 4);
                DEBUG_ASSERT(page_table.pointers[page_index]);

                u8* dest_ptr = page_table.pointers[page_index] + page_offset;
                std::memcpy(dest_ptr, src_buffer, copy_amount);
                break;
            }
            case PageType::MemoryWatchpoint: {
                auto it = page_table.watchpoint_pages_map.find(page_index);
                ASSERT_MSG(it != page_table.watchpoint_pages_map.end(),
                           "Missing memory for watchpoint page");

                u8* dest_ptr = it->second.memory.GetPtr() + page_offset;
                std::memcpy(dest_ptr, src_buffer, copy_amount);
                break;
            }
            case PageType::RasterizerCachedMemory:
            case PageType::RasterizerCachedMemoryWatchpoint: {
                if (GuardAccess(current_vaddr, true)) {
                } else if constexpr (!UNSAFE) {
                    RasterizerFlushVirtualRegion(current_vaddr, static_cast<u32>(copy_amount),
                                                 FlushMode::Invalidate);
                }
                std::memcpy(GetPointerForRasterizerCache(current_vaddr), src_buffer, copy_amount);
                break;
            }
            default:
                UNREACHABLE();
            }

            page_index++;
            page_offset = 0;
            src_buffer = static_cast<const u8*>(src_buffer) + copy_amount;
            remaining_size -= copy_amount;
        }
    }

    MemoryRef GetPointerForRasterizerCache(VAddr addr) const {
        if (addr >= LINEAR_HEAP_VADDR && addr < LINEAR_HEAP_VADDR_END) {
            return {fcram_mem, addr - LINEAR_HEAP_VADDR};
        }
        if (addr >= NEW_LINEAR_HEAP_VADDR && addr < NEW_LINEAR_HEAP_VADDR_END) {
            return {fcram_mem, addr - NEW_LINEAR_HEAP_VADDR};
        }
        if (addr >= VRAM_VADDR && addr < VRAM_VADDR_END) {
            return {vram_mem, addr - VRAM_VADDR};
        }
        if (addr >= PLUGIN_3GX_FB_VADDR && addr < PLUGIN_3GX_FB_VADDR_END && plugin_fb_address) {
            return {fcram_mem, addr - PLUGIN_3GX_FB_VADDR + plugin_fb_address - FCRAM_PADDR};
        }

        UNREACHABLE();
        return MemoryRef{};
    }

    /// Whether a CPU read of [start, start + size) has to wait for the GPU thread
    bool ReadNeedsGpu(VAddr start, u32 size) const {
        // predasync: write-map marks of queued commands may still be on the worker. Marks only
        // accumulate, so a "may be written" now stays so (and the caller's RunSync waits for the
        // worker's slots anyway); only a "not written" needs the worker drained and a second look
        if (ReadNeedsGpuNow(start, size))
            return true;
        if (!VideoCore::GpuThread::g_pred_first_pending || VideoCore::GpuThread::g_pred_emu_marks)
            return false;
        VideoCore::GpuThread::PredDrain(VideoCore::GpuThread::DrainRead);
        return ReadNeedsGpuNow(start, size);
    }
    bool ReadNeedsGpuNow(VAddr start, u32 size) const {
        const VAddr end = start + size;
        bool needs = false;
        const auto check = [&](VAddr region_start, VAddr region_end, PAddr paddr_region_start) {
            if (start >= region_end || end <= region_start)
                return;
            const VAddr s = std::max(start, region_start), e = std::min(end, region_end);
            needs = needs || VideoCore::GpuWriteMap::MayBeWritten(
                                 paddr_region_start + (s - region_start), e - s);
        };
        check(LINEAR_HEAP_VADDR, LINEAR_HEAP_VADDR_END, FCRAM_PADDR);
        check(NEW_LINEAR_HEAP_VADDR, NEW_LINEAR_HEAP_VADDR_END, FCRAM_PADDR);
        check(VRAM_VADDR, VRAM_VADDR_END, VRAM_PADDR);
        if (plugin_fb_address && start < PLUGIN_3GX_FB_VADDR_END && end > PLUGIN_3GX_FB_VADDR)
            needs = true;
        return needs;
    }

    /// asyncinv: pages whose invalidation was queued, with the item sequence number (dedupe)
    std::array<std::pair<VAddr, u64>, 8> async_recent{};
    u32 async_next = 0;
    u64 async_pushed = 0, async_deduped = 0, async_snapped = 0;

    /// invlog=1: CPU accesses that waited for the GPU thread (RunSync, site 4), per 4 KB page and
    /// mode, with the guest PC and whether the write map says the GPU may write the page
    void InvLog(VAddr start, u32 size, u32 mode, u64 us) {
        struct Entry {
            u32 page, mode, pc, count, bytes, gpu_may_write;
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
            entries.push_back({page, mode, 0, 0, 0, 0, 0});
            it = entries.end() - 1;
        }
        it->count++;
        it->bytes += size;
        it->us += us;
        it->gpu_may_write += may;
        it->pc = GetPC();
        const auto now = std::chrono::steady_clock::now();
        if (now - last < std::chrono::seconds(5))
            return;
        std::sort(entries.begin(), entries.end(),
                  [](const Entry& a, const Entry& b) { return a.us != b.us ? a.us > b.us : a.count > b.count; });
        std::string text;
        for (size_t i = 0; i < entries.size() && i < 16; i++) {
            const Entry& e = entries[i];
            text += fmt::format(" {:08x}/m{} n={} B={} us={} gpuw={} pc={:08x};", e.page, e.mode,
                                e.count, e.bytes, e.us, e.gpu_may_write, e.pc);
        }
        LOG_INFO(HW_Memory, "INVLOG per 5 s: {} syncs {} ms, {} pages:{}", total, total_us / 1000,
                 entries.size(), text);
        entries.clear();
        total = total_us = 0;
        last = now;
    }

    void RasterizerFlushVirtualRegion(VAddr start, u32 size, FlushMode mode) {
        // P3: the rasterizer cache belongs to the GPU thread; wait for it to get here
        if (VideoCore::GpuThread::Enabled() && !VideoCore::GpuThread::OnGpuThread()) {
            // A read needs the GPU thread only where the GPU may have written (gpu_write_map.h);
            // outside the linear heaps and VRAM there is nothing to flush at all
            if (mode == FlushMode::Flush && !ReadNeedsGpu(start, size)) {
                WiiUMeas::SkippedSync();
                return;
            }
            if (mode == FlushMode::Flush && VideoCore::GpuWriteMap::clear_after_sync) {
                // flushclear: flush whole pages, then (the GPU queue drained by RunSync) mark them
                // clean: the next read of these pages does not wait until new GPU work marks them
                const VAddr ps = start & ~CITRA_PAGE_MASK;
                const VAddr pe = (start + size + CITRA_PAGE_MASK) & ~CITRA_PAGE_MASK;
                VideoCore::GpuThread::RunSync(
                    [&] { RasterizerFlushVirtualRegion(ps, pe - ps, FlushMode::Flush); }, 4);
                const auto clear = [&](VAddr region_start, VAddr region_end, PAddr paddr_region_start) {
                    if (ps >= region_end || pe <= region_start)
                        return;
                    const VAddr s = std::max(ps, region_start), e = std::min(pe, region_end);
                    VideoCore::GpuWriteMap::Clear(paddr_region_start + (s - region_start), e - s);
                };
                clear(LINEAR_HEAP_VADDR, LINEAR_HEAP_VADDR_END, FCRAM_PADDR);
                clear(NEW_LINEAR_HEAP_VADDR, NEW_LINEAR_HEAP_VADDR_END, FCRAM_PADDR);
                return;
            }
            if (mode == FlushMode::Invalidate && VideoCore::GpuWriteMap::async_inv &&
                !ReadNeedsGpu(start, size)) {
                // asyncinv: the GPU never writes these pages (write map), so no dirty surface
                // can be lost; the queued invalidation runs after the work queued before it, as
                // RunSync's would, but the CPU doesn't wait. Whole pages, one item per page
                // until other work is queued (Pokemon OR: ~1,000 byte writes per 5 s on two pages)
                const VAddr ps = start & ~CITRA_PAGE_MASK;
                const VAddr pe = (start + size + CITRA_PAGE_MASK) & ~CITRA_PAGE_MASK;
                const u64 last = VideoCore::GpuThread::NextSeq() - 1;
                for (const auto& [page, seq] : async_recent)
                    if (page == ps && seq == last && pe - ps == CITRA_PAGE_SIZE) {
                        async_deduped++;
                        return;
                    }
                // Items still queued read the pages as they were (surface uploads: PatchFromSnapshots)
                if (VideoCore::GpuThread::Completed() < last) {
                    for (VAddr p = ps; p < pe; p += CITRA_PAGE_SIZE) {
                        PAddr pa = 0;
                        if (p >= LINEAR_HEAP_VADDR && p < LINEAR_HEAP_VADDR_END)
                            pa = FCRAM_PADDR + (p - LINEAR_HEAP_VADDR);
                        else if (p >= NEW_LINEAR_HEAP_VADDR && p < NEW_LINEAR_HEAP_VADDR_END)
                            pa = FCRAM_PADDR + (p - NEW_LINEAR_HEAP_VADDR);
                        if (pa)
                            VideoCore::GpuThread::SnapshotPage(pa, GetPointerForRasterizerCache(p));
                    }
                    async_snapped++;
                }
                VideoCore::GpuThread::Push(
                    [this, ps, pe] { RasterizerFlushVirtualRegion(ps, pe - ps, FlushMode::Invalidate); });
                async_recent[async_next++ % async_recent.size()] = {ps, last + 1};
                async_pushed++;
                if (VideoCore::GpuWriteMap::inv_log) [[unlikely]]
                    InvLog(start, size, 9, 0); // pa34 (bet R): which CPU writes queue invalidations (mode 9 = async)
                if (VideoCore::GpuWriteMap::inv_log) [[unlikely]] {
                    static auto t = std::chrono::steady_clock::now();
                    if (std::chrono::steady_clock::now() - t > std::chrono::seconds(5)) {
                        LOG_INFO(HW_Memory, "ASYNCINV per 5 s: {} queued ({} with snapshots), {} deduped; sw transfers reading snapshotted pages {}",
                                 async_pushed, async_snapped, async_deduped,
                                 VideoCore::GpuThread::g_snap_misses.exchange(0));
                        async_pushed = async_deduped = async_snapped = 0;
                        t = std::chrono::steady_clock::now();
                    }
                }
                return;
            }
            if (VideoCore::GpuWriteMap::inv_log) [[unlikely]] {
                const auto t0 = std::chrono::steady_clock::now();
                VideoCore::GpuThread::RunSync(
                    [&] { RasterizerFlushVirtualRegion(start, size, mode); }, 4);
                InvLog(start, size, static_cast<u32>(mode),
                       static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                            std::chrono::steady_clock::now() - t0)
                                            .count()));
                return;
            }
            VideoCore::GpuThread::RunSync([&] { RasterizerFlushVirtualRegion(start, size, mode); }, 4);
            return;
        }
        WiiUMeas::VirtualSync(static_cast<u32>(mode), size, start >= VRAM_VADDR && start < VRAM_VADDR_END);
        const VAddr end = start + size;

        auto CheckRegion = [&](VAddr region_start, VAddr region_end, PAddr paddr_region_start) {
            if (start >= region_end || end <= region_start) {
                // No overlap with region
                return;
            }

            auto& renderer = system.GPU().Renderer();
            VAddr overlap_start = std::max(start, region_start);
            VAddr overlap_end = std::min(end, region_end);
            PAddr physical_start = paddr_region_start + (overlap_start - region_start);
            u32 overlap_size = overlap_end - overlap_start;

            auto* rasterizer = renderer.Rasterizer();
            VideoCore::p3_calls[static_cast<int>(mode) < 3 ? static_cast<int>(mode) : 2]++;
            switch (mode) {
            case FlushMode::Flush:
                rasterizer->FlushRegion(physical_start, overlap_size);
                break;
            case FlushMode::Invalidate:
                rasterizer->InvalidateRegion(physical_start, overlap_size);
                break;
            case FlushMode::FlushAndInvalidate:
                rasterizer->FlushAndInvalidateRegion(physical_start, overlap_size);
                break;
            }
        };

        CheckRegion(LINEAR_HEAP_VADDR, LINEAR_HEAP_VADDR_END, FCRAM_PADDR);
        CheckRegion(NEW_LINEAR_HEAP_VADDR, NEW_LINEAR_HEAP_VADDR_END, FCRAM_PADDR);
        CheckRegion(VRAM_VADDR, VRAM_VADDR_END, VRAM_PADDR);
        if (plugin_fb_address) {
            CheckRegion(PLUGIN_3GX_FB_VADDR, PLUGIN_3GX_FB_VADDR_END, plugin_fb_address);
        }
    }

private:
    friend class boost::serialization::access;
    template <class Archive>
    void serialize(Archive& ar, const unsigned int file_version) {
        bool save_n3ds_ram = Settings::values.is_new_3ds.GetValue();
        ar & save_n3ds_ram;
        ar& boost::serialization::make_binary_object(vram.get(), Memory::VRAM_SIZE);
        ar& boost::serialization::make_binary_object(
            fcram.get(), save_n3ds_ram ? Memory::FCRAM_N3DS_SIZE : Memory::FCRAM_SIZE);
        ar& boost::serialization::make_binary_object(
            n3ds_extra_ram.get(), save_n3ds_ram ? Memory::N3DS_EXTRA_RAM_SIZE : 0);
        ar& boost::serialization::make_binary_object(dsp_ram.get(), Memory::DSP_RAM_SIZE);
        ar & cache_marker;
        ar & page_table_list;
        // dsp is set from Core::System at startup
        ar & current_page_table;
        ar & fcram_mem;
        ar & vram_mem;
        ar & n3ds_extra_ram_mem;
        ar & dsp_mem;
        ar & plugin_fb_address;
    }
};

// We use this rather than BufferMem because we don't want new objects to be allocated when
// deserializing. This avoids unnecessary memory thrashing.
template <Region R>
class MemorySystem::BackingMemImpl : public BackingMem {
public:
    BackingMemImpl() : impl(*Core::Global<Core::System>().Memory().impl) {}
    explicit BackingMemImpl(MemorySystem::Impl& impl_) : impl(impl_) {}
    u8* GetPtr() override {
        return impl.GetPtr(R);
    }
    const u8* GetPtr() const override {
        return impl.GetPtr(R);
    }
    std::size_t GetSize() const override {
        return impl.GetSize(R);
    }

private:
    MemorySystem::Impl& impl;

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar& boost::serialization::base_object<BackingMem>(*this);
    }
    friend class boost::serialization::access;
};

MemorySystem::Impl::Impl(Core::System& system_)
    : system{system_}, fcram_mem(std::make_shared<BackingMemImpl<Region::FCRAM>>(*this)),
      vram_mem(std::make_shared<BackingMemImpl<Region::VRAM>>(*this)),
      n3ds_extra_ram_mem(std::make_shared<BackingMemImpl<Region::N3DS>>(*this)),
      dsp_mem(std::make_shared<BackingMemImpl<Region::DSP>>(*this)) {}

MemorySystem::MemorySystem(Core::System& system) : impl(std::make_unique<Impl>(system)) {
    phys_regions = {PhysMemRegionInfo{&impl->vram_mem, VRAM_PADDR, VRAM_SIZE},
                    PhysMemRegionInfo{&impl->dsp_mem, DSP_RAM_PADDR, DSP_RAM_SIZE},
                    PhysMemRegionInfo{&impl->fcram_mem, FCRAM_PADDR, FCRAM_N3DS_SIZE},
                    PhysMemRegionInfo{&impl->n3ds_extra_ram_mem, N3DS_EXTRA_RAM_PADDR,
                                      N3DS_EXTRA_RAM_SIZE}};
}
MemorySystem::~MemorySystem() = default;

template <class Archive>
void MemorySystem::serialize(Archive& ar, const unsigned int file_version) {
    ar&* impl.get();
}

SERIALIZE_IMPL(MemorySystem)

void MemorySystem::SetCurrentPageTable(std::shared_ptr<PageTable> page_table) {
    impl->current_page_table = page_table;
    Fastmem::Rebuild(page_table.get());
}

std::shared_ptr<PageTable> MemorySystem::GetCurrentPageTable() const {
    return impl->current_page_table;
}

void MemorySystem::RasterizerFlushVirtualRegion(VAddr start, u32 size, FlushMode mode) {
    impl->RasterizerFlushVirtualRegion(start, size, mode);
}

PAddr& Memory::MemorySystem::Plugin3GXFramebufferAddress() {
    return impl->plugin_fb_address;
}

void MemorySystem::RegisterWatchpoint(const Kernel::Process& process, VAddr addr, u32 size) {
    auto& page_table = *process.vm_manager.page_table;

    VAddr current = addr;
    VAddr end = addr + size;

    while (current < end) {
        const VAddr page_base = (current & ~CITRA_PAGE_MASK);
        const VAddr page_index = page_base >> CITRA_PAGE_BITS;

        auto it = page_table.watchpoint_pages_map.find(page_index);
        if (it != page_table.watchpoint_pages_map.end()) {
            // Nothing to do, only increment count.
            it->second.watchpoint_count++;
        } else {
            MemoryRef mem;
            PageType& type = page_table.attributes[page_index];

            switch (type) {
            case PageType::Memory:
                mem = page_table.pointers.Ref(page_index);
                type = PageType::MemoryWatchpoint;
                page_table.pointers[page_index] = nullptr;
                Fastmem::Touch(&page_table, page_index);
                break;
            case PageType::RasterizerCachedMemory:
                mem = GetPointerForRasterizerCache(page_base);
                type = PageType::RasterizerCachedMemoryWatchpoint;
                break;
            default:
                LOG_ERROR(HW_Memory, "Cannot get pointer to register watchpoint for page 0x{:08X}",
                          page_base);
                continue;
            }

            page_table.watchpoint_pages_map.insert(
                {page_index,
                 PageTable::WatchpointPageInfo{.watchpoint_count = 1, .memory = std::move(mem)}});
        }

        current = page_base + CITRA_PAGE_SIZE;
    }
}

void MemorySystem::UnregisterWatchpoint(const Kernel::Process& process, VAddr addr, u32 size) {
    auto& page_table = *process.vm_manager.page_table;

    VAddr current = addr;
    VAddr end = addr + size;

    while (current < end) {
        const VAddr page_base = (current & ~CITRA_PAGE_MASK);
        const VAddr page_index = page_base >> CITRA_PAGE_BITS;

        auto it = page_table.watchpoint_pages_map.find(page_index);
        if (it != page_table.watchpoint_pages_map.end()) {
            if (--it->second.watchpoint_count == 0) {

                PageType& type = page_table.attributes[page_index];

                switch (type) {
                case PageType::MemoryWatchpoint:
                    type = PageType::Memory;
                    page_table.pointers[page_index] = it->second.memory;
                    Fastmem::Touch(&page_table, page_index);
                    break;
                case PageType::RasterizerCachedMemoryWatchpoint:
                    type = PageType::RasterizerCachedMemory;
                    break;
                default:
                    LOG_ERROR(HW_Memory, "Invalid watchpoint page type for page 0x{:08X}: {}",
                              page_base, static_cast<u8>(type));
                }

                page_table.watchpoint_pages_map.erase(page_index);
            }
        } else {
            LOG_ERROR(HW_Memory, "No watchpoint found on page 0x{:08X}", page_base);
        }

        current = page_base + CITRA_PAGE_SIZE;
    }
}

void MemorySystem::MapPages(PageTable& page_table, u32 base, u32 size, MemoryRef memory,
                            PageType type) {
    LOG_DEBUG(HW_Memory, "Mapping {} onto {:08X}-{:08X}", (void*)memory.GetPtr(),
              base * CITRA_PAGE_SIZE, (base + size) * CITRA_PAGE_SIZE);

    if (impl->system.IsPoweredOn()) {
        RasterizerFlushVirtualRegion(base << CITRA_PAGE_BITS, size * CITRA_PAGE_SIZE,
                                     FlushMode::FlushAndInvalidate);
    }

    VideoCore::GpuThread::PredDrainIfPending(VideoCore::GpuThread::DrainOther);
    impl->guard_epoch++; // vtxguard: remapped pages lose their marks
    u32 end = base + size;
    const u32 fm_first = base;
    while (base != end) {
        ASSERT_MSG(base < PAGE_TABLE_NUM_ENTRIES, "out of range mapping at {:08X}", base);

        page_table.attributes[base] = type;
        page_table.pointers[base] = memory;

        // If the memory to map is already rasterizer-cached, mark the page
        if (type == PageType::Memory && impl->cache_marker.IsCached(base * CITRA_PAGE_SIZE)) {
            page_table.attributes[base] = PageType::RasterizerCachedMemory;
            page_table.pointers[base] = nullptr;
        }

        base += 1;
        if (memory != nullptr && memory.GetSize() > CITRA_PAGE_SIZE)
            memory += CITRA_PAGE_SIZE;
    }
    for (u32 p = fm_first & ~31u; p < end; p += 32)
        Fastmem::Touch(&page_table, p);
}

void MemorySystem::MapMemoryRegion(PageTable& page_table, VAddr base, u32 size, MemoryRef target) {
    ASSERT_MSG((size & CITRA_PAGE_MASK) == 0, "non-page aligned size: {:08X}", size);
    ASSERT_MSG((base & CITRA_PAGE_MASK) == 0, "non-page aligned base: {:08X}", base);
    MapPages(page_table, base / CITRA_PAGE_SIZE, size / CITRA_PAGE_SIZE, target, PageType::Memory);
}

void MemorySystem::UnmapRegion(PageTable& page_table, VAddr base, u32 size) {
    ASSERT_MSG((size & CITRA_PAGE_MASK) == 0, "non-page aligned size: {:08X}", size);
    ASSERT_MSG((base & CITRA_PAGE_MASK) == 0, "non-page aligned base: {:08X}", base);
    MapPages(page_table, base / CITRA_PAGE_SIZE, size / CITRA_PAGE_SIZE, nullptr,
             PageType::Unmapped);
}

MemoryRef MemorySystem::GetPointerForRasterizerCache(VAddr addr) const {
    return impl->GetPointerForRasterizerCache(addr);
}

void MemorySystem::RegisterPageTable(std::shared_ptr<PageTable> page_table) {
    impl->page_table_list.push_back(page_table);
}

void MemorySystem::UnregisterPageTable(std::shared_ptr<PageTable> page_table) {
    auto it = std::find(impl->page_table_list.begin(), impl->page_table_list.end(), page_table);
    if (it != impl->page_table_list.end()) {
        impl->page_table_list.erase(it);
    }
}

template <typename T>
void MemorySystem::UnmappedAccess(const VAddr vaddr, const T value, bool read) {
    const std::string mode = (read ? "Read" : "Write");
    const std::string value_str = read ? std::string("") : fmt::format(" 0x{:08X}", value);
    const std::string message = fmt::format("unmapped {}{}{} @ 0x{:08X} at PC 0x{:08X}", mode,
                                            sizeof(T) * 8, value_str, vaddr, impl->GetPC());
#ifdef ENABLE_GDBSTUB
    if (GDBStub::IsConnected()) {
        GDBStub::Break(SIGSEGV);
    }
#endif
    LOG_ERROR(HW_Memory, "{}", message);
    if (Settings::values.enable_exception_handler) {
        Core::LogException(impl->system, read ? Core::ExceptionType::UnmappedRead
                                              : Core::ExceptionType::UnmappedWrite);
    }
}

template <typename T>
T MemorySystem::Read(const std::shared_ptr<PageTable>& page_table, const VAddr vaddr) {
    constexpr bool is_optional = is_optional_type<T>;
    using ReadType = optional_inner_or_type<T>;

    constexpr size_t read_size = sizeof(ReadType);

    const u8* page_pointer = page_table->pointers[vaddr >> CITRA_PAGE_BITS];
    if (page_pointer) {
        // NOTE: Avoid adding any extra logic to this fast-path block
        ReadType value;
        std::memcpy(&value, &page_pointer[vaddr & CITRA_PAGE_MASK], read_size);
        return value;
    }

    // Custom Luma3ds mapping (bit 31 set) Bypasses page tables for FCRAM/MMIO
    constexpr VAddr LUMA_ALIAS_BIT = 0x80000000u;

    if (vaddr & LUMA_ALIAS_BIT) [[unlikely]] {
        const PAddr paddr = vaddr & ~LUMA_ALIAS_BIT;

        // FCRAM (0x2xxxxxxx)
        if ((paddr & 0xF0000000) == Memory::FCRAM_PADDR) {
            ReadType value;
            std::memcpy(&value, GetFCRAMPointer(paddr - Memory::FCRAM_PADDR), read_size);
            return value;
        }

        // MMIO (0x1xxxxxxx, >= IO_AREA_PADDR) - Strictly 32-bit
        if ((paddr & 0xF0000000) == 0x10000000 && paddr >= Memory::IO_AREA_PADDR) [[unlikely]] {
            return static_cast<ReadType>(impl->system.GPU().ReadReg(
                static_cast<VAddr>(paddr) - Memory::IO_AREA_PADDR + 0x1EC00000));
        }
        // Fallthrough: Standard page table lookup
    }

    PageType type = page_table->attributes[vaddr >> CITRA_PAGE_BITS];
    switch (type) {
    case PageType::Unmapped: {

        UnmappedAccess<ReadType>(vaddr, 0, true);

        if constexpr (is_optional) {
            return std::nullopt;
        } else {
            return T{};
        }
    }
    case PageType::Memory:
        if (impl->DspTrapHit(vaddr))
            return Read<T>(page_table, vaddr);
        ASSERT_MSG(false, "Mapped memory page without a pointer @ {:08X}", vaddr);
        break;
    case PageType::MemoryWatchpoint: {
        auto it = page_table->watchpoint_pages_map.find(vaddr >> CITRA_PAGE_BITS);
        ASSERT_MSG(it != page_table->watchpoint_pages_map.end(),
                   "Missing memory for watchpoint page");

        ReadType value;
        std::memcpy(&value, it->second.memory.GetPtr() + (vaddr & CITRA_PAGE_MASK), read_size);

#ifdef ENABLE_GDBSTUB
        if (GDBStub::CheckBreakpoint(vaddr, read_size, GDBStub::BreakpointType::Read)) {
            GDBStub::Break(SIGTRAP);
        }
#endif

        return value;
    }
    [[likely]] case PageType::RasterizerCachedMemory: {
        if (!impl->GuardAccess(vaddr, false))
            RasterizerFlushVirtualRegion(vaddr, read_size, FlushMode::Flush);

        ReadType value;
        std::memcpy(&value, GetPointerForRasterizerCache(vaddr), read_size);
        return value;
    }
    case PageType::RasterizerCachedMemoryWatchpoint: {
        RasterizerFlushVirtualRegion(vaddr, read_size, FlushMode::Flush);

        ReadType value;
        std::memcpy(&value, GetPointerForRasterizerCache(vaddr), read_size);

#ifdef ENABLE_GDBSTUB
        if (GDBStub::CheckBreakpoint(vaddr, read_size, GDBStub::BreakpointType::Read)) {
            GDBStub::Break(SIGTRAP);
        }
#endif

        return value;
    }
    default:
        UNREACHABLE();
    }

    if constexpr (is_optional) {
        return std::nullopt;
    } else {
        return T{};
    }
}

template <typename T>
void MemorySystem::Write(const std::shared_ptr<PageTable>& page_table, const VAddr vaddr,
                         const T data) {
    if (GuestProf::g_on) [[unlikely]]
        GuestProf::Store(vaddr, sizeof(T));
    u8* page_pointer = page_table->pointers[vaddr >> CITRA_PAGE_BITS];
    if (page_pointer) {
        // NOTE: Avoid adding any extra logic to this fast-path block
        std::memcpy(&page_pointer[vaddr & CITRA_PAGE_MASK], &data, sizeof(T));
        return;
    }

    // Custom Luma3ds mapping (bit 31 set) Bypasses page tables for FCRAM/MMIO
    constexpr VAddr LUMA_ALIAS_BIT = 0x80000000u;

    if (vaddr & LUMA_ALIAS_BIT) [[unlikely]] {
        const PAddr paddr = vaddr & ~LUMA_ALIAS_BIT;

        // FCRAM (0x2xxxxxxx)
        if ((paddr & 0xF0000000) == Memory::FCRAM_PADDR) {
            std::memcpy(GetFCRAMPointer(paddr - Memory::FCRAM_PADDR), &data, sizeof(T));
            return;
        }

        // MMIO (0x1xxxxxxx, >= IO_AREA_PADDR) - Strictly 32-bit
        if ((paddr & 0xF0000000) == 0x10000000 && paddr >= Memory::IO_AREA_PADDR) [[unlikely]] {
            ASSERT(sizeof(data) == sizeof(u32));
            impl->system.GPU().WriteReg(static_cast<VAddr>(paddr) - Memory::IO_AREA_PADDR +
                                            0x1EC00000,
                                        static_cast<u32>(data));
            return;
        }
        // Fallthrough: Standard page table lookup
    }

    PageType type = page_table->attributes[vaddr >> CITRA_PAGE_BITS];
    switch (type) {
    case PageType::Unmapped:
        (void)UnmappedAccess<T>(vaddr, data, false);
        return;
    case PageType::Memory:
        if (impl->DspTrapHit(vaddr, 1)) {
            Write<T>(page_table, vaddr, data);
            return;
        }
        ASSERT_MSG(false, "Mapped memory page without a pointer @ {:08X}", vaddr);
        break;
    case PageType::MemoryWatchpoint: {
        auto it = page_table->watchpoint_pages_map.find(vaddr >> CITRA_PAGE_BITS);
        ASSERT_MSG(it != page_table->watchpoint_pages_map.end(),
                   "Missing memory for watchpoint page");

        std::memcpy(it->second.memory.GetPtr() + (vaddr & CITRA_PAGE_MASK), &data, sizeof(T));

#ifdef ENABLE_GDBSTUB
        if (GDBStub::CheckBreakpoint(vaddr, sizeof(T), GDBStub::BreakpointType::Write)) {
            GDBStub::Break(SIGTRAP);
        }
#endif

        break;
    }
    [[likely]] case PageType::RasterizerCachedMemory: {
        if (!impl->GuardAccess(vaddr, true))
            RasterizerFlushVirtualRegion(vaddr, sizeof(T), FlushMode::Invalidate);
        std::memcpy(GetPointerForRasterizerCache(vaddr), &data, sizeof(T));
        break;
    }
    case PageType::RasterizerCachedMemoryWatchpoint: {
        RasterizerFlushVirtualRegion(vaddr, sizeof(T), FlushMode::Invalidate);
        std::memcpy(GetPointerForRasterizerCache(vaddr), &data, sizeof(T));

#ifdef ENABLE_GDBSTUB
        if (GDBStub::CheckBreakpoint(vaddr, sizeof(T), GDBStub::BreakpointType::Write)) {
            GDBStub::Break(SIGTRAP);
        }
#endif

        break;
    }
    default:
        UNREACHABLE();
    }
}

// Compare-and-swap on the stored representation, so little-endian wrapper types work too
template <typename T>
static bool AtomicCompareAndSwapRaw(volatile T* pointer, const T& value, const T& expected) {
    using Raw = std::conditional_t<
        sizeof(T) == 1, u8,
        std::conditional_t<sizeof(T) == 2, u16, std::conditional_t<sizeof(T) == 4, u32, u64>>>;
    return Common::AtomicCompareAndSwap(reinterpret_cast<volatile Raw*>(pointer),
                                        std::bit_cast<Raw>(value), std::bit_cast<Raw>(expected));
}

template <typename T>
bool MemorySystem::WriteExclusive(const VAddr vaddr, const T data, const T expected) {
    u8* page_pointer = impl->current_page_table->pointers[vaddr >> CITRA_PAGE_BITS];

    if (page_pointer) {
        const auto volatile_pointer =
            reinterpret_cast<volatile T*>(&page_pointer[vaddr & CITRA_PAGE_MASK]);
        return AtomicCompareAndSwapRaw(volatile_pointer, data, expected);
    }

    PageType type = impl->current_page_table->attributes[vaddr >> CITRA_PAGE_BITS];
    switch (type) {
    case PageType::Unmapped:
        (void)UnmappedAccess<T>(vaddr, data, false);
        return true;
    case PageType::Memory:
        if (impl->DspTrapHit(vaddr, 1))
            return WriteExclusive<T>(vaddr, data, expected);
        ASSERT_MSG(false, "Mapped memory page without a pointer @ {:08X}", vaddr);
        return true;
    case PageType::MemoryWatchpoint: {
        auto it = impl->current_page_table->watchpoint_pages_map.find(vaddr >> CITRA_PAGE_BITS);
        ASSERT_MSG(it != impl->current_page_table->watchpoint_pages_map.end(),
                   "Missing memory for watchpoint page");

        const auto volatile_pointer =
            reinterpret_cast<volatile T*>(it->second.memory.GetPtr() + (vaddr & CITRA_PAGE_MASK));

        bool ret = AtomicCompareAndSwapRaw(volatile_pointer, data, expected);

#ifdef ENABLE_GDBSTUB
        if (GDBStub::CheckBreakpoint(vaddr, sizeof(T), GDBStub::BreakpointType::Write)) {
            GDBStub::Break(SIGTRAP);
        }
#endif

        return ret;
    }
    [[likely]] case PageType::RasterizerCachedMemory: {
        if (!impl->GuardAccess(vaddr, true))
            RasterizerFlushVirtualRegion(vaddr, sizeof(T), FlushMode::Invalidate);
        const auto volatile_pointer =
            reinterpret_cast<volatile T*>(GetPointerForRasterizerCache(vaddr).GetPtr());
        return AtomicCompareAndSwapRaw(volatile_pointer, data, expected);
    }
    case PageType::RasterizerCachedMemoryWatchpoint: {
        RasterizerFlushVirtualRegion(vaddr, sizeof(T), FlushMode::Invalidate);
        const auto volatile_pointer =
            reinterpret_cast<volatile T*>(GetPointerForRasterizerCache(vaddr).GetPtr());

#ifdef ENABLE_GDBSTUB
        if (GDBStub::CheckBreakpoint(vaddr, sizeof(T), GDBStub::BreakpointType::Write)) {
            GDBStub::Break(SIGTRAP);
        }
#endif

        return AtomicCompareAndSwapRaw(volatile_pointer, data, expected);
    }
    default:
        UNREACHABLE();
    }
    return true;
}

bool MemorySystem::IsValidVirtualAddress(const Kernel::Process& process, const VAddr vaddr) {
    auto& page_table = *process.vm_manager.page_table;

    auto page_pointer = page_table.pointers[vaddr >> CITRA_PAGE_BITS];
    if (page_pointer) {
        return true;
    }

    if (page_table.attributes[vaddr >> CITRA_PAGE_BITS] != PageType::Unmapped) {
        return true;
    }

    return false;
}

bool MemorySystem::IsValidPhysicalAddress(const PAddr paddr) {
    return GetPhysicalRef(paddr);
}

u8* MemorySystem::GetPointer(const VAddr vaddr) {
    u8* page_pointer = impl->current_page_table->pointers[vaddr >> CITRA_PAGE_BITS];
    if (page_pointer) {
        return page_pointer + (vaddr & CITRA_PAGE_MASK);
    }

    if (impl->current_page_table->attributes[vaddr >> CITRA_PAGE_BITS] ==
            PageType::RasterizerCachedMemory ||
        impl->current_page_table->attributes[vaddr >> CITRA_PAGE_BITS] ==
            PageType::RasterizerCachedMemoryWatchpoint) {
        return GetPointerForRasterizerCache(vaddr);
    }

    if (impl->DspTrapHit(vaddr, 2))
        return static_cast<u8*>(impl->current_page_table->pointers[vaddr >> CITRA_PAGE_BITS]) +
               (vaddr & CITRA_PAGE_MASK);
    LOG_ERROR(HW_Memory, "unknown GetPointer @ 0x{:08x} at PC 0x{:08X}", vaddr, impl->GetPC());
    return nullptr;
}

const u8* MemorySystem::GetPointer(const VAddr vaddr) const {
    const u8* page_pointer = impl->current_page_table->pointers[vaddr >> CITRA_PAGE_BITS];
    if (page_pointer) {
        return page_pointer + (vaddr & CITRA_PAGE_MASK);
    }

    if (impl->current_page_table->attributes[vaddr >> CITRA_PAGE_BITS] ==
            PageType::RasterizerCachedMemory ||
        impl->current_page_table->attributes[vaddr >> CITRA_PAGE_BITS] ==
            PageType::RasterizerCachedMemoryWatchpoint) {
        return GetPointerForRasterizerCache(vaddr);
    }

    if (impl->DspTrapHit(vaddr, 2))
        return static_cast<u8*>(impl->current_page_table->pointers[vaddr >> CITRA_PAGE_BITS]) +
               (vaddr & CITRA_PAGE_MASK);
    LOG_ERROR(HW_Memory, "unknown GetPointer @ 0x{:08x}", vaddr);
    return nullptr;
}

std::string MemorySystem::ReadCString(VAddr vaddr, std::size_t max_length) {
    std::string string;
    string.reserve(max_length);
    for (std::size_t i = 0; i < max_length; ++i) {
        char c = Read8(vaddr);
        if (c == '\0') {
            break;
        }

        string.push_back(c);
        ++vaddr;
    }

    string.shrink_to_fit();
    return string;
}

MemorySystem::PhysMemRegionInfo MemorySystem::GetPhysMemRegionInfo(PAddr address) {
    if (const auto* last = phys_region_last.load(std::memory_order_relaxed);
        last && address >= last->region_start && address < last->region_end) {
        return *last;
    }
    // Note: the region end check is inclusive because the user can pass in an address that
    // represents an open right bound
    for (const auto& region : phys_regions) {
        if (address >= region.region_start && address <= region.region_end) {
            phys_region_last.store(&region, std::memory_order_relaxed);
            return region;
        }
    }
    LOG_ERROR(HW_Memory, "Unknown GetPhysMemRegionInfo @ {:#08X} at PC {:#08X}", address,
              impl->GetPC());
    return PhysMemRegionInfo();
}

u8* MemorySystem::GetPhysicalPointer(PAddr address) {
    // vtxguard: the GPU thread reads what a queued draw saw before the CPU overwrote it
    if (VideoCore::GpuThread::g_overlay_live.load(std::memory_order_relaxed)) [[unlikely]] {
        if (u8* copy = VideoCore::GpuThread::OverlayPointer(address))
            return copy;
    }
    auto target_mem = GetPhysMemRegionInfo(address);

    if (!target_mem.valid()) [[unlikely]] {
        return {nullptr};
    }

    u32 offset_into_region = address - target_mem.region_start;
    return target_mem.backing_mem->get()->GetPtr() + offset_into_region;
}

MemoryRef MemorySystem::GetPhysicalRef(PAddr address) {
    const auto& target_mem = GetPhysMemRegionInfo(address);

    if (!target_mem.valid()) [[unlikely]] {
        return {nullptr};
    }

    u32 offset_into_region = address - target_mem.region_start;
    return {*target_mem.backing_mem, offset_into_region};
}

std::vector<VAddr> MemorySystem::PhysicalToVirtualAddressForRasterizer(PAddr addr) {
    if (addr >= VRAM_PADDR && addr < VRAM_PADDR_END) {
        return {addr - VRAM_PADDR + VRAM_VADDR};
    }
    // NOTE: Order matters here.
    PAddr plg_fb_addr = Plugin3GXFramebufferAddress();
    if (plg_fb_addr && addr >= plg_fb_addr && addr < plg_fb_addr + PLUGIN_3GX_FB_SIZE) {
        return {addr - plg_fb_addr + PLUGIN_3GX_FB_VADDR};
    }
    if (addr >= FCRAM_PADDR && addr < FCRAM_PADDR_END) {
        return {addr - FCRAM_PADDR + LINEAR_HEAP_VADDR, addr - FCRAM_PADDR + NEW_LINEAR_HEAP_VADDR};
    }
    if (addr >= FCRAM_PADDR_END && addr < FCRAM_N3DS_PADDR_END) {
        return {addr - FCRAM_PADDR + NEW_LINEAR_HEAP_VADDR};
    }
    // While the physical <-> virtual mapping is 1:1 for the regions supported by the cache,
    // some games (like Pokemon Super Mystery Dungeon) will try to use textures that go beyond
    // the end address of VRAM, causing the Virtual->Physical translation to fail when flushing
    // parts of the texture.
    LOG_ERROR(HW_Memory,
              "Trying to use invalid physical address for rasterizer: {:08X} at PC 0x{:08X}", addr,
              impl->GetPC());
    return {};
}

void MemorySystem::DspTrap(bool on) {
    impl->DspTrapSet(on);
}

void MemorySystem::SetDspJoin(void (*join)(void*), void* ctx) {
    impl->dsp_join = join;
    impl->dsp_join_ctx = ctx;
}

u32 MemorySystem::GuardEpoch() const {
    return impl->guard_epoch;
}

bool MemorySystem::GuardGpuRead(PAddr start, u32 size, u32 seq) {
    if (size == 0 || seq == 0)
        return false;
    // Marked before, nothing unmarked since, not hot then: every page is still marked
    struct RangeMark {
        PAddr start;
        u32 size, epoch;
    };
    static std::array<RangeMark, 8192> marks{};
    RangeMark& m = marks[((start >> 4) ^ (size * 40503u)) & (marks.size() - 1)];
    if (m.start == start && m.size == size && m.epoch == impl->guard_epoch) {
        VideoCore::GpuThread::g_guard.range_hits++;
        return false;
    }
    // One pass: mark, and note whether a page is hot (still marked then: a CPU write finds the
    // range copied, no wait, and keeps it hot) or can't be guarded
    constexpr u32 HotItems = 64;
    bool hot = false, guardable = true;
    const u64 end = static_cast<u64>(start) + size;
    auto& g = VideoCore::GpuThread::g_guard;
    g.ranges++;
    std::scoped_lock lock{impl->mark_mutex};
    for (u64 p = start & ~CITRA_PAGE_MASK; p < end; p += CITRA_PAGE_SIZE) {
        const int i = Impl::GuardIndex(static_cast<PAddr>(p));
        if (i < 0) {
            guardable = false;
            continue;
        }
        if (impl->guard_hot[i] != 0 && seq - impl->guard_hot[i] < HotItems)
            hot = true;
        u32& last = impl->guard_seq[i];
        const bool marked = last != 0;
        last = seq;
        if (VideoCore::GpuThread::g_guard_time) [[unlikely]]
            impl->guard_marked_at[i] = Impl::NowUs();
        if (marked)
            continue;
        g.pages_marked++;
        VAddr aliases[2];
        const int n = Impl::GuardAliases(i, aliases);
        for (int a = 0; a < n; a++) {
            for (auto& page_table : impl->page_table_list) {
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
    if (!hot && guardable)
        m = {start, size, impl->guard_epoch};
    return hot;
}

u32 MemorySystem::GuardGeneration(PAddr start, u32 size) {
    const u64 end = static_cast<u64>(start) + size;
    u32 sum = 0;
    for (u64 p = start & ~CITRA_PAGE_MASK; p < end; p += CITRA_PAGE_SIZE) {
        const int i = Impl::GuardIndex(static_cast<PAddr>(p));
        if (i < 0 || impl->guard_seq[i] == 0)
            return ~0u; // unguarded: writes would go unseen
        sum += impl->guard_gen[i] * 2654435761u + static_cast<u32>(i);
    }
    return sum == ~0u ? 0 : sum;
}

bool MemorySystem::GuardWritten(PAddr start, u32 size) {
    if (!impl->guard_any_written.load(std::memory_order_relaxed))
        return false; // no guarded page written yet (MK7): skip the walk over big spans
    const u64 end = static_cast<u64>(start) + size;
    for (u64 p = start & ~CITRA_PAGE_MASK; p < end; p += CITRA_PAGE_SIZE) {
        const int i = Impl::GuardIndex(static_cast<PAddr>(p));
        if (i >= 0 && impl->guard_written[i])
            return true;
    }
    return false;
}

void MemorySystem::RasterizerMarkRegionCached(PAddr start, u32 size, bool cached) {
    if (start == 0) {
        return;
    }

    u32 num_pages = ((start + size - 1) >> CITRA_PAGE_BITS) - (start >> CITRA_PAGE_BITS) + 1;
    PAddr paddr = start;
    std::scoped_lock lock{impl->mark_mutex};

    for (unsigned i = 0; i < num_pages; ++i, paddr += CITRA_PAGE_SIZE) {
        const int guard = Impl::GuardIndex(paddr);
        const bool guarded = guard >= 0 && impl->guard_seq[guard] != 0;
        for (VAddr vaddr : PhysicalToVirtualAddressForRasterizer(paddr)) {
            impl->cache_marker.Mark(vaddr, cached);
            for (auto& page_table : impl->page_table_list) {
                PageType& page_type = page_table->attributes[vaddr >> CITRA_PAGE_BITS];

                if (cached) {
                    // Switch page type to cached if now cached
                    switch (page_type) {
                    case PageType::Unmapped:
                        // It is not necessary for a process to have this region mapped into its
                        // address space, for example, a system module need not have a VRAM mapping.
                        break;
                    case PageType::Memory:
                    case PageType::MemoryWatchpoint:
                        page_type = (page_type == PageType::Memory)
                                        ? PageType::RasterizerCachedMemory
                                        : PageType::RasterizerCachedMemoryWatchpoint;
                        std::atomic_thread_fence(std::memory_order_release);
                        page_table->pointers[vaddr >> CITRA_PAGE_BITS] = nullptr;
                        Fastmem::Touch(page_table.get(), vaddr >> CITRA_PAGE_BITS);
                        break;
                    case PageType::RasterizerCachedMemory:
                        // Already without a pointer: guarded (vtxguard)
                        break;
                    default:
                        UNREACHABLE();
                    }
                } else {
                    // Switch page type to uncached if now uncached
                    switch (page_type) {
                    case PageType::Unmapped:
                        // It is not necessary for a process to have this region mapped into its
                        // address space, for example, a system module need not have a VRAM mapping.
                        break;
                    case PageType::RasterizerCachedMemory:
                    case PageType::RasterizerCachedMemoryWatchpoint: {
                        if (guarded && page_type == PageType::RasterizerCachedMemory)
                            break; // stays without a pointer until the guard lets go
                        // Pointer before type: with the GPU thread on, the emulation thread
                        // may read both meanwhile and must never see Memory without a pointer
                        if (page_type == PageType::RasterizerCachedMemory) {
                            page_table->pointers[vaddr >> CITRA_PAGE_BITS] =
                                GetPointerForRasterizerCache(vaddr & ~CITRA_PAGE_MASK);
                            std::atomic_thread_fence(std::memory_order_release);
                        }
                        page_type = (page_type == PageType::RasterizerCachedMemory)
                                        ? PageType::Memory
                                        : PageType::MemoryWatchpoint;
                        Fastmem::Touch(page_table.get(), vaddr >> CITRA_PAGE_BITS);
                        break;
                    }
                    default:
                        UNREACHABLE();
                    }
                }
            }
        }
    }
}

u8 MemorySystem::Read8(const VAddr addr) {
    return Read<u8>(impl->current_page_table, addr);
}

u8 MemorySystem::Read8(const Kernel::Process& process, VAddr addr) {
    return Read<u8>(process.vm_manager.page_table, addr);
}

u16 MemorySystem::Read16(const VAddr addr) {
    return Read<u16_le>(impl->current_page_table, addr);
}

u16 MemorySystem::Read16(const Kernel::Process& process, VAddr addr) {
    return Read<u16_le>(process.vm_manager.page_table, addr);
}

u32 MemorySystem::Read32(const VAddr addr) {
    return Read<u32_le>(impl->current_page_table, addr);
}

u32 MemorySystem::Read32(const Kernel::Process& process, VAddr addr) {
    return Read<u32_le>(process.vm_manager.page_table, addr);
}

u64 MemorySystem::Read64(const VAddr addr) {
    return Read<u64_le>(impl->current_page_table, addr);
}

u64 MemorySystem::Read64(const Kernel::Process& process, VAddr addr) {
    return Read<u64_le>(process.vm_manager.page_table, addr);
}

std::optional<u32> MemorySystem::Read32OrNullopt(VAddr addr) {
    return Read<std::optional<u32_le>>(impl->current_page_table, addr);
}

std::optional<u32> MemorySystem::Read32OrNullopt(const Kernel::Process& process, VAddr addr) {
    return Read<std::optional<u32_le>>(process.vm_manager.page_table, addr);
}

void MemorySystem::ReadBlock(const Kernel::Process& process, const VAddr src_addr,
                             void* dest_buffer, const std::size_t size) {
    return impl->ReadBlockImpl<false>(process, src_addr, dest_buffer, size);
}

void MemorySystem::ReadBlock(VAddr src_addr, void* dest_buffer, std::size_t size) {
    const auto& process = *impl->system.Kernel().GetCurrentProcess();
    return impl->ReadBlockImpl<false>(process, src_addr, dest_buffer, size);
}

void MemorySystem::Write8(const VAddr addr, const u8 data) {
    Write<u8>(impl->current_page_table, addr, data);
}

void MemorySystem::Write8(const Kernel::Process& process, const VAddr addr, const u8 data) {
    Write<u8>(process.vm_manager.page_table, addr, data);
}

void MemorySystem::Write16(const VAddr addr, const u16 data) {
    Write<u16_le>(impl->current_page_table, addr, data);
}

void MemorySystem::Write16(const Kernel::Process& process, const VAddr addr, const u16 data) {
    Write<u16_le>(process.vm_manager.page_table, addr, data);
}

void MemorySystem::Write32(const VAddr addr, const u32 data) {
    Write<u32_le>(impl->current_page_table, addr, data);
}

void MemorySystem::Write32(const Kernel::Process& process, const VAddr addr, const u32 data) {
    Write<u32_le>(process.vm_manager.page_table, addr, data);
}

void MemorySystem::Write64(const VAddr addr, const u64 data) {
    Write<u64_le>(impl->current_page_table, addr, data);
}

void MemorySystem::Write64(const Kernel::Process& process, const VAddr addr, const u64 data) {
    Write<u64_le>(process.vm_manager.page_table, addr, data);
}

bool MemorySystem::WriteExclusive8(const VAddr addr, const u8 data, const u8 expected) {
    return WriteExclusive<u8>(addr, data, expected);
}

bool MemorySystem::WriteExclusive16(const VAddr addr, const u16 data, const u16 expected) {
    return WriteExclusive<u16_le>(addr, data, expected);
}

bool MemorySystem::WriteExclusive32(const VAddr addr, const u32 data, const u32 expected) {
    return WriteExclusive<u32_le>(addr, data, expected);
}

bool MemorySystem::WriteExclusive64(const VAddr addr, const u64 data, const u64 expected) {
    return WriteExclusive<u64_le>(addr, data, expected);
}

void MemorySystem::WriteBlock(const Kernel::Process& process, const VAddr dest_addr,
                              const void* src_buffer, const std::size_t size) {
    return impl->WriteBlockImpl<false>(process, dest_addr, src_buffer, size);
}

void MemorySystem::WriteBlock(const VAddr dest_addr, const void* src_buffer,
                              const std::size_t size) {
    auto& process = *impl->system.Kernel().GetCurrentProcess();
    return impl->WriteBlockImpl<false>(process, dest_addr, src_buffer, size);
}

void MemorySystem::ZeroBlock(const Kernel::Process& process, const VAddr dest_addr,
                             const std::size_t size) {
    auto& page_table = *process.vm_manager.page_table;
    std::size_t remaining_size = size;
    std::size_t page_index = dest_addr >> CITRA_PAGE_BITS;
    std::size_t page_offset = dest_addr & CITRA_PAGE_MASK;

    while (remaining_size > 0) {
        const std::size_t copy_amount = std::min(CITRA_PAGE_SIZE - page_offset, remaining_size);
        const VAddr current_vaddr =
            static_cast<VAddr>((page_index << CITRA_PAGE_BITS) + page_offset);

        switch (page_table.attributes[page_index]) {
        case PageType::Unmapped: {
            LOG_ERROR(HW_Memory,
                      "unmapped ZeroBlock @ 0x{:08X} (start address = 0x{:08X}, size = {}) at PC "
                      "0x{:08X}",
                      current_vaddr, dest_addr, size, impl->GetPC());
            break;
        }
        case PageType::Memory: {
            if (!page_table.pointers[page_index])
                impl->DspTrapHit(current_vaddr, 4);
            DEBUG_ASSERT(page_table.pointers[page_index]);

            u8* dest_ptr = page_table.pointers[page_index] + page_offset;
            std::memset(dest_ptr, 0, copy_amount);
            break;
        }
        case PageType::MemoryWatchpoint: {
            auto it = page_table.watchpoint_pages_map.find(page_index);
            ASSERT_MSG(it != page_table.watchpoint_pages_map.end(),
                       "Missing memory for watchpoint page");

            u8* dest_ptr = it->second.memory.GetPtr() + page_offset;
            std::memset(dest_ptr, 0, copy_amount);
            break;
        }
        case PageType::RasterizerCachedMemory:
        case PageType::RasterizerCachedMemoryWatchpoint: {
            RasterizerFlushVirtualRegion(current_vaddr, static_cast<u32>(copy_amount),
                                         FlushMode::Invalidate);
            std::memset(GetPointerForRasterizerCache(current_vaddr), 0, copy_amount);
            break;
        }
        default:
            UNREACHABLE();
        }

        page_index++;
        page_offset = 0;
        remaining_size -= copy_amount;
    }
}

void MemorySystem::CopyBlock(const Kernel::Process& process, VAddr dest_addr, VAddr src_addr,
                             const std::size_t size) {
    CopyBlock(process, process, dest_addr, src_addr, size);
}

void MemorySystem::CopyBlock(const Kernel::Process& dest_process,
                             const Kernel::Process& src_process, VAddr dest_addr, VAddr src_addr,
                             std::size_t size) {
    auto& page_table = *src_process.vm_manager.page_table;
    std::size_t remaining_size = size;
    std::size_t page_index = src_addr >> CITRA_PAGE_BITS;
    std::size_t page_offset = src_addr & CITRA_PAGE_MASK;

    while (remaining_size > 0) {
        const std::size_t copy_amount = std::min(CITRA_PAGE_SIZE - page_offset, remaining_size);
        const VAddr current_vaddr =
            static_cast<VAddr>((page_index << CITRA_PAGE_BITS) + page_offset);

        switch (page_table.attributes[page_index]) {
        case PageType::Unmapped: {
            LOG_ERROR(HW_Memory,
                      "unmapped CopyBlock @ 0x{:08X} (start address = 0x{:08X}, size = {}) at PC "
                      "0x{:08X}",
                      current_vaddr, src_addr, size, impl->GetPC());
            ZeroBlock(dest_process, dest_addr, copy_amount);
            break;
        }
        case PageType::Memory: {
            if (!page_table.pointers[page_index])
                impl->DspTrapHit(current_vaddr, 3);
            DEBUG_ASSERT(page_table.pointers[page_index]);
            const u8* src_ptr = page_table.pointers[page_index] + page_offset;
            WriteBlock(dest_process, dest_addr, src_ptr, copy_amount);
            break;
        }
        case PageType::MemoryWatchpoint: {
            auto it = page_table.watchpoint_pages_map.find(page_index);
            ASSERT_MSG(it != page_table.watchpoint_pages_map.end(),
                       "Missing memory for watchpoint page");

            const u8* src_ptr = it->second.memory.GetPtr() + page_offset;
            WriteBlock(dest_process, dest_addr, src_ptr, copy_amount);
            break;
        }
        case PageType::RasterizerCachedMemory:
        case PageType::RasterizerCachedMemoryWatchpoint: {
            RasterizerFlushVirtualRegion(current_vaddr, static_cast<u32>(copy_amount),
                                         FlushMode::Flush);
            WriteBlock(dest_process, dest_addr, GetPointerForRasterizerCache(current_vaddr),
                       copy_amount);
            break;
        }
        default:
            UNREACHABLE();
        }

        page_index++;
        page_offset = 0;
        dest_addr += static_cast<VAddr>(copy_amount);
        src_addr += static_cast<VAddr>(copy_amount);
        remaining_size -= copy_amount;
    }
}

u32 MemorySystem::GetFCRAMOffset(const u8* pointer) const {
    ASSERT(pointer >= impl->fcram.get() && pointer <= impl->fcram.get() + Memory::FCRAM_N3DS_SIZE);
    return static_cast<u32>(pointer - impl->fcram.get());
}

u8* MemorySystem::GetFCRAMPointer(std::size_t offset) {
    ASSERT(offset <= Memory::FCRAM_N3DS_SIZE);
    return impl->fcram.get() + offset;
}

const u8* MemorySystem::GetFCRAMPointer(std::size_t offset) const {
    ASSERT(offset <= Memory::FCRAM_N3DS_SIZE);
    return impl->fcram.get() + offset;
}

MemoryRef MemorySystem::GetFCRAMRef(std::size_t offset) const {
    ASSERT(offset <= Memory::FCRAM_N3DS_SIZE);
    return MemoryRef(impl->fcram_mem, offset);
}

u8* MemorySystem::GetDspMemory(std::size_t offset) const {
    ASSERT(offset <= Memory::DSP_RAM_SIZE);
    return impl->dsp_ram.get() + offset;
}

} // namespace Memory
