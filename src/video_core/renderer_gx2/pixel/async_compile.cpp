// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// A CafeGLSL compile takes 45-90 ms for a typical 3DS fragment shader and ~340 ms for procedural
// textures, a visible hitch each time a game meets a new shader. With async compiles the draw
// is skipped until its shader is ready; the compile runs on core 0, which the emulator leaves idle.

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <utility>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include "common/wiiu_perf.h"
#include "common/logging/log.h"
#include "video_core/renderer_gx2/pixel/async_compile.h"

namespace GX2::AsyncCompile {

bool g_pixel_first = false;

namespace {


bool enabled = false;
std::mutex mutex;
std::condition_variable wake;
std::deque<std::function<void()>> vertex_jobs, jobs; // see g_pixel_first
std::vector<Done> done;
std::atomic<bool> have_done{false};
OSThread thread;
alignas(16) u8 stack[2 * 1024 * 1024]; // CafeGLSL (Mesa) recurses deeply
bool started = false;

int Main(int, const char**) {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock{mutex};
            wake.wait(lock, [] { return !vertex_jobs.empty() || !jobs.empty(); });
            auto& queue = vertex_jobs.empty() || (g_pixel_first && !jobs.empty()) ? jobs : vertex_jobs;
            job = std::move(queue.front());
            queue.pop_front();
        }
        job();
    }
    return 0;
}

void CompilePair(u64 key, const std::string& vs, const std::string& ps) {
    const OSTime start = OSGetSystemTime();
    Done result{key, {}, {}};
    CompileShaders(vs, ps, result.program, result.log);
    LOG_INFO(Render, "GX2 async compile {:016x}: {:.1f} ms{}", key,
             OSTicksToMicroseconds(OSGetSystemTime() - start) / 1000.0,
             result.program ? "" : " FAILED");
    std::scoped_lock lock{mutex};
    done.push_back(std::move(result));
    have_done.store(true, std::memory_order_release);
}

void Start() {
    if (started)
        return;
    started = true;
    OSCreateThread(&thread, Main, 0, nullptr, stack + sizeof(stack), sizeof(stack), 20,
                   static_cast<OSThreadAttributes>(WiiUPerf::Core0Affinity()));
    OSSetThreadName(&thread, "GX2 compile");
    OSResumeThread(&thread);
}

} // namespace

void SetEnabled(bool on) {
    enabled = on;
    LOG_INFO(Render, "GX2 async shader compile {}", on ? "on" : "off");
}

bool Enabled() {
    return enabled;
}

void Submit(u64 key, std::string vertex_source, std::string pixel_source) {
    SubmitStage(false, [key, vs = std::move(vertex_source), ps = std::move(pixel_source)] {
        CompilePair(key, vs, ps);
    });
}

void SubmitStage(bool vertex, std::function<void()> job) {
    Start();
    {
        std::scoped_lock lock{mutex};
        (vertex ? vertex_jobs : jobs).push_back(std::move(job));
    }
    wake.notify_one();
}

bool OnThread() {
    return started && OSGetCurrentThread() == &thread;
}

std::vector<Done> Collect() {
    if (!have_done.load(std::memory_order_acquire))
        return {};
    std::scoped_lock lock{mutex};
    have_done.store(false, std::memory_order_relaxed);
    return std::exchange(done, {});
}

} // namespace GX2::AsyncCompile
