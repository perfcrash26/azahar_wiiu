// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>
#include "common/wiiu_perf.h"
#include "common/logging/log.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"
#include "video_core/wiiu/vsh/vertex_workers.h"

#ifdef __WIIU__
#include <coreinit/thread.h>
#endif

namespace Pica::VertexWorkers {
namespace {

constexpr u32 MaxHelpers = 2;

u32 helper_count = 0;
// Never destroyed: a destroyed condition variable with waiters blocks exit on Linux
std::mutex& mutex = *new std::mutex;
std::condition_variable& wake = *new std::condition_variable;
// A new job bumps generation. Helpers spin on it for a short while after each job (draws come in
// bursts, and waking a sleeping thread for every draw is slow: 0.1 fps in a Cemu MK7 race), then
// sleep. Run notifies only when a helper sleeps (seq_cst on generation and sleepers: no lost wake)
// 32-bit: the Espresso has no 64-bit atomics, so a u64 one takes a global lock with interrupts
// off on every spin iteration (408k calls per MK7 frame on the console, p10). Wrap is harmless:
// helpers only compare for change.
std::atomic<u32> generation{0};
std::atomic<u32> sleepers{0};
std::atomic<bool> quit{false};
constexpr auto SpinTime = std::chrono::microseconds(300);
const std::function<void(u32, u32, u32)>* job = nullptr;
u32 job_count = 0;
std::atomic<u32> remaining{0};

void Part(u32 part, u32 parts, u32 count, const std::function<void(u32, u32, u32)>& fn) {
    const u32 begin = static_cast<u32>(static_cast<u64>(count) * part / parts);
    const u32 end = static_cast<u32>(static_cast<u64>(count) * (part + 1) / parts);
    if (begin < end)
        fn(part, begin, end);
}

void HelperLoop(u32 part) {
    u32 seen = 0;
    for (;;) {
        u32 g = generation.load();
        const auto spin_start = std::chrono::steady_clock::now();
        while (g == seen && !quit.load(std::memory_order_relaxed) &&
               std::chrono::steady_clock::now() - spin_start < SpinTime) {
            g = generation.load();
        }
        if (g == seen && !quit.load()) {
            std::unique_lock lock{mutex};
            sleepers++;
            wake.wait(lock, [&] { return generation.load() != seen || quit.load(); });
            sleepers--;
            g = generation.load();
        }
        if (quit.load())
            return;
        seen = g;
        Part(part, helper_count + 1, job_count, *job);
        remaining.fetch_sub(1, std::memory_order_release);
    }
}

#ifdef __WIIU__
OSThread threads[MaxHelpers];
alignas(16) u8 stacks[MaxHelpers][64 * 1024];

int HelperMain(int part, const char**) {
    VideoCore::GpuThread::AddReader();
    HelperLoop(static_cast<u32>(part));
    return 0;
}
#else
std::vector<std::thread>& std_threads = *new std::vector<std::thread>;
#endif

} // namespace

void Start(u32 helpers, u32 gpu_core) {
    if (helper_count || helpers == 0)
        return;
    helpers = helpers > MaxHelpers ? MaxHelpers : helpers;
    helper_count = helpers; // before the helpers run: they split the work by it
#ifdef __WIIU__
    // The two cores without the PICA work (cores 0 and 2 when it is on core 1; with gx2core2 the
    // GPU thread is on core 2, so 0 and 1). Priority 15 (above the emulation thread's 16) so a
    // helper finishes its range without waiting for the core
    static const OSThreadAttributes core_attr[3] = {OS_THREAD_ATTRIB_AFFINITY_CPU0,
                                                    OS_THREAD_ATTRIB_AFFINITY_CPU1,
                                                    OS_THREAD_ATTRIB_AFFINITY_CPU2};
    const OSThreadAttributes affinity[MaxHelpers] = {core_attr[gpu_core == 0 || WiiUPerf::g_core0_off ? 1 : 0],
                                                     core_attr[gpu_core == 2 ? 1 : 2]};
    LOG_INFO(HW_GPU, "Parallel vertex shading: {} helpers, PICA work on core {}", helpers, gpu_core);
    for (u32 i = 0; i < helpers; i++) {
        if (!OSCreateThread(&threads[i], HelperMain, static_cast<int>(i + 1), nullptr,
                            stacks[i] + sizeof(stacks[i]), sizeof(stacks[i]), 15, affinity[i])) {
            LOG_ERROR(HW_GPU, "Parallel vertex shading: helper {} not created", i);
            helpers = i;
            break;
        }
        OSSetThreadName(&threads[i], "Citra vertex shading");
        OSResumeThread(&threads[i]);
    }
    if (helpers != helper_count) { // a failed helper would leave its range undone: run alone
        helper_count = helpers;
        Stop();
        return;
    }
#else
    for (u32 i = 0; i < helpers; i++)
        std_threads.emplace_back([i] { HelperLoop(i + 1); });
#endif
    LOG_INFO(HW_GPU, "Parallel vertex shading: {} helper thread(s)", helpers);
}

void Stop() {
    if (!helper_count)
        return;
    {
        std::lock_guard lock{mutex};
        quit = true;
    }
    wake.notify_all();
#ifdef __WIIU__
    for (u32 i = 0; i < helper_count; i++) {
        int result = 0;
        OSJoinThread(&threads[i], &result);
    }
#else
    for (auto& t : std_threads)
        t.join();
    std_threads.clear();
#endif
    helper_count = 0;
    quit = false;
}

u32 Count() {
    return helper_count + 1;
}

void Run(u32 count, const std::function<void(u32 part, u32 begin, u32 end)>& fn) {
    if (helper_count == 0) {
        fn(0, 0, count);
        return;
    }
    remaining.store(helper_count, std::memory_order_relaxed);
    job = &fn;
    job_count = count;
    generation.fetch_add(1); // publishes job and job_count (seq_cst)
    if (sleepers.load() != 0) {
        { std::lock_guard lock{mutex}; }
        wake.notify_all();
    }
    Part(0, helper_count + 1, count, fn);
    while (remaining.load(std::memory_order_acquire) != 0) {
    }
}

} // namespace Pica::VertexWorkers
