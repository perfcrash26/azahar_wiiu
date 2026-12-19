// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// P3: the emulation thread (ARM, HLE, kernel, timing) on its own core; GX2, SDL and the PICA work
// stay on the calling thread, which serves the GPU thread's queue meanwhile (GX2 runs on the core
// that set it up)

#include <atomic>
#include <coreinit/thread.h>
#include "azahar_wiiu/app/app.h"
#include "azahar_wiiu/output/gx2_output.h"
#include "azahar_wiiu/storage/settings.h"
#include "common/wiiu/perf.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"

namespace App::EmuThread {

u32 core = 2;

namespace {
OSThread thread;
alignas(16) u8 stack[1024 * 1024];
std::function<void()> body;
std::atomic<bool> done{false};

int Main(int, const char**) {
    WiiUPerf::SetEmuThread();
    body();
    VideoCore::GpuThread::WaitIdle();
    done = true;
    VideoCore::GpuThread::Wake();
    return 0;
}
} // namespace

void Run(std::function<void()> loop) {
    body = std::move(loop);
    const OSThreadAttributes affinity = core == 0   ? OS_THREAD_ATTRIB_AFFINITY_CPU0
                                        : core == 1 ? OS_THREAD_ATTRIB_AFFINITY_CPU1
                                                    : OS_THREAD_ATTRIB_AFFINITY_CPU2;
    OSCreateThread(&thread, Main, 0, nullptr, stack + sizeof(stack), sizeof(stack), 16, affinity);
    OSSetThreadName(&thread, "Azahar emulation");
    OSResumeThread(&thread);
    // homeidle (default 1): HOME / POWER are answered without a new frame when a game has stopped drawing
    if (AppStorage::KeyOn("homeidle", true))
        VideoCore::GpuThread::g_idle_hook = [] { GX2Output::ProcessMessages(); };
    VideoCore::GpuThread::Serve(done);
    int result = 0;
    OSJoinThread(&thread, &result);
}

} // namespace App::EmuThread
