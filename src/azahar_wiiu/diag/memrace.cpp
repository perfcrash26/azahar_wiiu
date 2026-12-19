// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <array>
#include <atomic>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include "azahar_wiiu/diag/memrace.h"
#include "common/logging/log.h"
#include "core/core.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/memory.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"

namespace FastmemTools {

namespace {
std::atomic<bool> race_stop{false};
std::atomic<u32> race_toggles{0};
Memory::MemorySystem* race_memory = nullptr;
PAddr race_page = 0;
OSThread race_thread;
alignas(16) u8 race_stack[32 * 1024];

int RaceToggler(int, const char**) {
    while (!race_stop.load(std::memory_order_relaxed)) {
        race_memory->RasterizerMarkRegionCached(race_page, Memory::CITRA_PAGE_SIZE, true);
        for (volatile int i = 0; i < 40; i = i + 1) {
        }
        race_memory->RasterizerMarkRegionCached(race_page, Memory::CITRA_PAGE_SIZE, false);
        race_toggles++;
    }
    return 0;
}
} // namespace

void MemRace(Core::System& system) {
    VideoCore::GpuThread::WaitIdle();
    auto& mem = system.Memory();
    const auto table = mem.GetCurrentPageTable();
    const auto process = system.Kernel().GetCurrentProcess();
    VAddr page = 0;
    for (VAddr v = Memory::LINEAR_HEAP_VADDR; v < Memory::LINEAR_HEAP_VADDR_END && !page; v += 0x1000)
        if (table->attributes[v >> Memory::CITRA_PAGE_BITS] == Memory::PageType::Memory)
            page = v, race_page = v - Memory::LINEAR_HEAP_VADDR + Memory::FCRAM_PADDR;
    for (VAddr v = Memory::NEW_LINEAR_HEAP_VADDR; v < Memory::NEW_LINEAR_HEAP_VADDR_END && !page; v += 0x1000)
        if (table->attributes[v >> Memory::CITRA_PAGE_BITS] == Memory::PageType::Memory)
            page = v, race_page = v - Memory::NEW_LINEAR_HEAP_VADDR + Memory::FCRAM_PADDR;
    if (!page) {
        LOG_INFO(Frontend, "MEMRACE no plain linear-heap page at this frame");
        return;
    }
    std::array<u8, 64> block{}, again{};
    mem.ReadBlock(*process, page, block.data(), block.size());
    const u32 word = mem.Read32(page);
    race_memory = &mem;
    race_stop = false;
    race_toggles = 0;
    const u32 changes = Memory::g_page_changes;
    OSCreateThread(&race_thread, RaceToggler, 0, nullptr, race_stack + sizeof(race_stack),
                   sizeof(race_stack), 16, OS_THREAD_ATTRIB_AFFINITY_CPU0);
    OSResumeThread(&race_thread);
    u32 n = 0, wrong = 0;
    const auto until = OSGetSystemTime() + OSSecondsToTicks(5);
    while (OSGetSystemTime() < until) {
        for (int i = 0; i < 200; i++, n++) { // the same values are written back
            wrong += mem.Read32(page) != word;
            mem.Write32(page, word);
            wrong += !mem.WriteExclusive32(page, word, word);
            mem.ReadBlock(*process, page, again.data(), again.size());
            wrong += again != block;
            mem.WriteBlock(*process, page, block.data(), block.size());
            mem.CopyBlock(*process, page, page, block.size());
        }
    }
    race_stop = true;
    int result = 0;
    OSJoinThread(&race_thread, &result);
    LOG_INFO(Frontend, "MEMRACE page {:08x}: {} x 6 accesses, {} toggles, {} wrong, {} done again: {}", page, n,
             race_toggles.load(), wrong, Memory::g_page_changes - changes, wrong ? "FAIL" : "PASS");
}

} // namespace FastmemTools
