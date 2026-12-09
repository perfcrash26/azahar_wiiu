// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <vector>
#include <sstream>
#include "common/archives.h"
#include "common/hash.h"
#include "common/settings.h"
#include "common/swap.h"
#include <bit>
#include <chrono>
#include <cstring>
#include "common/wiiu_perf.h"
#include "common/hacks/hack_manager.h"
#include "common/microprofile.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/service/gsp/gsp_gpu.h"
#include "core/hle/service/plgldr/plgldr.h"
#include "core/loader/loader.h"
#include "video_core/debug_utils/debug_utils.h"
#include "video_core/gpu.h"
#include "video_core/list_pool.h"
#include "core/arm/dyncom/guest_prof.h"
#include "video_core/gpu_debugger.h"
#include "video_core/gpu_impl.h"
#include "video_core/gpu_copy_delay.h"
#include "video_core/gpu_irq_predictor.h"
#include "video_core/gpu_thread.h"
#include "video_core/gpu_write_map.h"
#include "video_core/wiiu_meas.h"
#include "video_core/pica/pica_core.h"
#include "video_core/pica/regs_lcd.h"
#include "video_core/renderer_base.h"
#include "video_core/renderer_software/sw_blitter.h"
#include "video_core/right_eye_disabler.h"
#include "video_core/video_core.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#ifdef __WIIU__
#include <coreinit/thread.h>
#include <coreinit/time.h>
namespace WiiUPerf {
extern volatile std::uint32_t g_pred_stage, g_pred_seq, g_pred_since_ms; // watchdog (wiiu_perf.cpp)
}
#endif

namespace VideoCore {

namespace {
IrqPredictor irq_predictor; // the one GPU's (emulation thread; predasync=1: the worker)
IrqPredictor fill_predictor; // predasync=2: the worker's (copies, vtxguard, write map; posts nothing)

// ---- predasync (bet G): MarkGpuWrites + Predict on a worker on core 0 ----
struct PredJob {
    Service::GSP::Command command;
    std::shared_ptr<GpuThread::PredSlot> slot;
    bool stale;      // resync the predictor first (a direct register write or a state load before it)
    u64 list_hash;   // predasyncchk: the submitted list's bytes at submit (0: not checked)
    bool check;      // predasync=2 + predasyncchk: compare the walks' hashes
    u64 hash_list, hash_data; // (the emulation thread's lean walk at submit)
};
struct PredWorker {
    std::mutex m;
    std::condition_variable job_cv, done_cv;
    std::deque<PredJob> jobs;
    u64 done_seq = 0;
    bool quit = false, started = false;
    std::function<void(PredJob&)> run; // GPU::Execute's: MarkGpuWrites + Predict into the slot
#ifdef __WIIU__
    OSThread thread;
    alignas(16) std::array<u8, 256 * 1024> stack;
#else
    std::thread thread;
#endif
    // emulation thread: the queued slots not yet drained, in queue order
    std::vector<std::shared_ptr<GpuThread::PredSlot>> pending;
    // stats (worker: atomics; emulation thread: plain), logged every 300 vblanks
    std::atomic<u64> busy_ns{0}, jobs_done{0}, failed{0}, races{0}, checked{0}, max_ns{0};
    u64 drains[GpuThread::DrainWhyCount] = {}, drain_waits[GpuThread::DrainWhyCount] = {},
        drain_wait_ns[GpuThread::DrainWhyCount] = {};
};
PredWorker pw;
bool pred_stale = true; // emulation thread: MarkStale requested since the last command (the predictor starts stale)

// predasyncchk without predasync: commands walked (dry) at submit, walked again at the next drain
struct CheckJob {
    Service::GSP::Command command;
    IrqPredictor start; // the predictor state the walk starts from
    u64 hash_list, hash_data, seq;
};
std::deque<CheckJob> checks;
GPU* check_gpu = nullptr;
Pica::PicaCore* check_pica = nullptr;
Memory::MemorySystem* check_memory = nullptr;

void PredWorkerLoop() {
    std::unique_lock lock{pw.m};
    for (;;) {
        pw.job_cv.wait(lock, [] { return !pw.jobs.empty() || pw.quit; });
        if (pw.jobs.empty())
            return;
        PredJob job = std::move(pw.jobs.front());
        pw.jobs.pop_front();
        lock.unlock();
        const auto t0 = std::chrono::steady_clock::now();
#ifdef __WIIU__
        WiiUPerf::g_pred_seq = static_cast<u32>(job.slot->seq);
        WiiUPerf::g_pred_since_ms = static_cast<u32>(OSTicksToMilliseconds(OSGetSystemTime()));
        WiiUPerf::g_pred_stage = 1;
#endif
        pw.run(job);
#ifdef __WIIU__
        WiiUPerf::g_pred_stage = 0;
#endif
        if (GpuThread::g_pred_stall_us) { // predstall (test): a forced long job, no yield
            const auto until = std::chrono::steady_clock::now() +
                               std::chrono::microseconds(GpuThread::g_pred_stall_us);
            while (std::chrono::steady_clock::now() < until) {
            }
        }
        const u64 job_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now() - t0)
                                                .count());
        pw.busy_ns += job_ns;
        if (job_ns > pw.max_ns.load(std::memory_order_relaxed))
            pw.max_ns.store(job_ns, std::memory_order_relaxed);
        pw.jobs_done++;
        const u64 seq = job.slot->seq;
        GpuThread::SlotFilled(*job.slot);
        job.slot.reset();
        lock.lock();
        pw.done_seq = seq;
        pw.done_cv.notify_all();
    }
}

#ifdef __WIIU__
int PredWorkerMain(int, const char**) {
    PredWorkerLoop();
    return 0;
}
#endif

void StartPredWorker() {
    if (pw.started)
        return;
    pw.started = true;
#ifdef __WIIU__
    // Core 0, like the DSP worker (the emulation thread and the GPU thread have cores 1 and 2)
    if (!OSCreateThread(&pw.thread, PredWorkerMain, 0, nullptr, pw.stack.data() + pw.stack.size(),
                        pw.stack.size(), GpuThread::g_pred_prio, static_cast<OSThreadAttributes>(WiiUPerf::Core0Affinity()))) {
        LOG_ERROR(HW_GPU, "predasync: worker not created, predictions stay on the emulation thread");
        GpuThread::g_pred_async = false;
        pw.started = false;
        return;
    }
    OSSetThreadName(&pw.thread, "Citra predict");
    OSResumeThread(&pw.thread);
#else
    pw.thread = std::thread(PredWorkerLoop);
#endif
    LOG_INFO(HW_GPU, "predasync: GSP command predictions on core 0 (priority {})", GpuThread::g_pred_prio);
}

void StopPredWorker() {
    if (!pw.started)
        return;
    GpuThread::PredDrainIfPending(GpuThread::DrainOther);
    {
        std::scoped_lock lock{pw.m};
        pw.quit = true;
    }
    pw.job_cv.notify_all();
#ifdef __WIIU__
    int result = 0;
    OSJoinThread(&pw.thread, &result);
#else
    pw.thread.join();
#endif
    pw.started = false;
    pw.quit = false;
}

u64 HashGuest(const u8* p, u32 size) {
    return p && size ? Common::ComputeHash64<Common::HashAlgo64::CityHash>(p, size) | 1 : 1;
}

void MarkPredictorStale() {
    pred_stale = true; // (predasync=1: the worker resyncs at the next command)
    if (!GpuThread::g_pred_async || GpuThread::g_pred_lean)
        irq_predictor.MarkStale(); // (=2: the worker follows when this one resyncs)
}

void RunChecks() {
    for (auto& c : checks) {
        IrqPredictor again = c.start;
        again.Predict(c.command, *check_gpu, *check_pica, *check_memory);
        pw.checked++;
        const bool list = again.hash_list != c.hash_list, data = again.hash_data != c.hash_data;
        if (list || data) {
            if (pw.races++ < 40)
                LOG_ERROR(HW_GPU, "PREDASYNC RACE item {} command {}: written between submit and the drain:{}{}",
                          c.seq, static_cast<u32>(c.command.id.Value()), list ? " list words" : "",
                          data ? " vertex/index data" : "");
        }
    }
    checks.clear();
}
} // namespace

void GpuThread::PredDrain(u32 why) {
    if (why >= DrainWhyCount)
        why = DrainOther;
    if (g_pred_async && !pw.pending.empty()) {
        const u64 last = pw.pending.back()->seq;
        pw.drains[why]++;
        {
            std::unique_lock lock{pw.m};
            if (pw.done_seq < last) {
                const auto t0 = std::chrono::steady_clock::now();
                {
                    WiiUPerf::Scope scope{WiiUPerf::Sub::GpuWait};
                    pw.done_cv.wait(lock, [last] { return pw.done_seq >= last; });
                }
                const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                    std::chrono::steady_clock::now() - t0)
                                                    .count());
                pw.drain_waits[why]++;
                pw.drain_wait_ns[why] += ns;
                WiiUMeas::EmuWait(8, ns / 1000);
            }
        }
        for (auto& s : pw.pending)
            IntegrateSlot(*s);
        pw.pending.clear();
    }
    if (g_pred_check && !checks.empty()) {
        pw.drains[why]++;
        RunChecks();
    }
    g_pred_first_pending = 0;
}

void GpuThread::PredReap() {
    std::size_t n = 0;
    while (n < pw.pending.size() && pw.pending[n]->ready.load(std::memory_order_acquire))
        IntegrateSlot(*pw.pending[n++]);
    if (n == 0)
        return;
    pw.pending.erase(pw.pending.begin(), pw.pending.begin() + n);
    g_pred_first_pending = pw.pending.empty() ? 0 : pw.pending.front()->seq;
}

constexpr VAddr VADDR_LCD = 0x1ED02000;
constexpr VAddr VADDR_GPU = 0x1EF00000;


MICROPROFILE_DEFINE(GPU_DisplayTransfer, "GPU", "DisplayTransfer", MP_RGB(100, 100, 255));
MICROPROFILE_DEFINE(GPU_CmdlistProcessing, "GPU", "Cmdlist Processing", MP_RGB(100, 255, 100));

GPU::GPU(Core::System& system, Frontend::EmuWindow& emu_window,
         Frontend::EmuWindow* secondary_window)
    : right_eye_disabler{std::make_unique<RightEyeDisabler>(*this)},
      impl{std::make_unique<Impl>(system, emu_window, secondary_window)} {
    impl->vblank_event = impl->timing.RegisterEvent(
        "GPU::VBlankCallback",
        [this](uintptr_t user_data, s64 cycles_late) { VBlankCallback(user_data, cycles_late); });
    impl->timing.ScheduleEvent(FRAME_TICKS, impl->vblank_event);

    // Bind the rasterizer to the PICA GPU (D6: the draw thread's instance; the other one only
    // decodes command lists)
    DrawPica().BindRasterizer(impl->rasterizer);
    if (GpuThread::g_d6)
        GpuThread::D6Start(impl->pica, impl->pica_draw);
}

Pica::PicaCore& GPU::DrawPica() {
    return GpuThread::g_d6 ? impl->pica_draw : impl->pica;
}

Pica::PicaCore& GPU::ExecPica() {
    return GpuThread::g_d6 && !GpuThread::OnDecodeThread() ? impl->pica_draw : impl->pica;
}

GPU::~GPU() {
    StopPredWorker();
}

PAddr GPU::VirtualToPhysicalAddress(VAddr addr) {
    if (addr == 0) {
        return 0;
    }

    if (addr >= Memory::VRAM_VADDR && addr <= Memory::VRAM_VADDR_END) {
        return addr - Memory::VRAM_VADDR + Memory::VRAM_PADDR;
    }
    if (addr >= Memory::LINEAR_HEAP_VADDR && addr <= Memory::LINEAR_HEAP_VADDR_END) {
        return addr - Memory::LINEAR_HEAP_VADDR + Memory::FCRAM_PADDR;
    }
    if (addr >= Memory::NEW_LINEAR_HEAP_VADDR && addr <= Memory::NEW_LINEAR_HEAP_VADDR_END) {
        return addr - Memory::NEW_LINEAR_HEAP_VADDR + Memory::FCRAM_PADDR;
    }
    PAddr plg_fb_addr;
    if (addr >= Memory::PLUGIN_3GX_FB_VADDR && addr <= Memory::PLUGIN_3GX_FB_VADDR_END &&
        (plg_fb_addr = impl->system.Memory().Plugin3GXFramebufferAddress())) {
        return addr - Memory::PLUGIN_3GX_FB_VADDR + plg_fb_addr;
    }

    LOG_ERROR(HW_Memory, "Unknown virtual address @ 0x{:08X}", addr);
    return addr;
}

std::atomic<u32> p3_calls[8];
std::atomic<u64> present_ticks{0};

namespace {
std::function<void()> vblank_hook;
}


void SetVBlankHook(std::function<void()> hook) {
    vblank_hook = std::move(hook);
}

void GPU::SetInterruptHandler(Service::GSP::InterruptHandler handler) {
    // With the GPU thread on, interrupts raised there go to the emulation thread's mailbox
    GpuThread::SetInterruptTarget(handler);
    auto routed = [handler](Service::GSP::InterruptId id, u64 delay) {
        if (GpuThread::Enabled() && (GpuThread::OnGpuThread() || GpuThread::OnDecodeThread()))
            GpuThread::PostInterrupt(id, delay);
        else
            handler(id, delay);
    };
    impl->signal_interrupt = routed;
    impl->pica.SetInterruptHandler(impl->signal_interrupt);
    impl->pica_draw.SetInterruptHandler(impl->signal_interrupt);
}

void GPU::FlushRegion(PAddr addr, u32 size) {
    WiiUMeas::GpuFlush(size);
    GpuThread::RunSync([&] { impl->rasterizer->FlushRegion(addr, size); });
}

void GPU::InvalidateRegion(PAddr addr, u32 size) {
    WiiUMeas::GpuInvalidate(size);
    GpuThread::RunSync([&] { impl->rasterizer->InvalidateRegion(addr, size); });
}

void GPU::ClearAll(bool flush) {
    GpuThread::RunSync([&] { impl->rasterizer->ClearAll(flush); });
}

void GPU::Execute(const Service::GSP::Command& command) {
    p3_calls[3]++;
    if (GpuThread::Enabled() && !GpuThread::OnGpuThread()) {
        static const char* const kPhase[] = {"mark", "predict", "push"};
        auto t0 = WiiUMeas::g_on ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
        const auto lap = [&](u32 phase) {
            if (!WiiUMeas::g_on)
                return;
            const auto t1 = std::chrono::steady_clock::now();
            WiiUMeas::Service(kPhase, "gpu.exec", kPhase[phase], phase * 16 + static_cast<u32>(command.id.Value()),
                              std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            t0 = t1;
        };
        // listmemo measurement (meas=1, pa28): is this list byte-identical to the last one at its address,
        // and what do mark + predict cost for repeated vs new lists
        const bool list_meas = WiiUMeas::g_on && command.id == Service::GSP::CommandId::SubmitCmdList;
        auto lm0 = std::chrono::steady_clock::time_point{};
        bool list_same = false;
        u32 list_bytes = 0;
        if (list_meas) {
            struct Seen {
                u32 addr, size;
                u64 hash;
            };
            static std::array<Seen, 32> seen{};
            static u32 seen_next = 0;
            const u32 a = command.submit_gpu_cmdlist.address, sz = command.submit_gpu_cmdlist.size;
            list_bytes = sz;
            if (const u8* p = impl->memory.GetPhysicalPointer(VirtualToPhysicalAddress(a)); p && sz) {
                const u64 h = Common::ComputeHash64<Common::HashAlgo64::CityHash>(p, sz);
                Seen* hit = nullptr;
                for (auto& s : seen)
                    if (s.addr == a && s.size == sz)
                        hit = &s;
                list_same = hit && hit->hash == h;
                if (hit)
                    hit->hash = h;
                else
                    seen[seen_next++ % seen.size()] = {a, sz, h};
            }
            lm0 = std::chrono::steady_clock::now(); // the hash is not part of the measured cost
            t0 = lm0;                                // (nor of the mark lap)
        }
        if (GpuThread::g_pred_async) {
            // predasync (bet G): queue the item now, its slot filled by the worker on core 0
            const bool submit = command.id == Service::GSP::CommandId::SubmitCmdList;
            const bool stale = std::exchange(pred_stale, false) && !GpuThread::g_pred_lean;
            if (stale) {
                // As the synchronous predictor's resync: wait for the GPU thread here (acks)
                GpuThread::PredDrainIfPending(GpuThread::DrainStale);
                GpuThread::WaitIdle();
            }
            if (!pw.started) {
                pw.run = [this](PredJob& job) {
                    const bool is_submit = job.command.id == Service::GSP::CommandId::SubmitCmdList;
                    auto& slot = *job.slot;
                    const u8* list = nullptr;
                    u32 list_size = 0;
                    if (job.list_hash) {
                        list_size = job.command.submit_gpu_cmdlist.size;
                        list = impl->memory.GetPhysicalPointer(
                            VirtualToPhysicalAddress(job.command.submit_gpu_cmdlist.address));
                        if (HashGuest(list, list_size) != job.list_hash && pw.races++ < 40)
                            LOG_ERROR(HW_GPU, "PREDASYNC RACE item {}: list rewritten before the worker read it", slot.seq);
                    }
                    IrqPredictor& pr = GpuThread::g_pred_lean ? fill_predictor : irq_predictor;
                    if (job.stale)
                        pr.MarkStale();
                    pr.slot = &slot;
                    pr.quiet = GpuThread::g_pred_lean;
                    pr.hashing = job.check;
                    pr.hash_list = pr.hash_data = 0;
                    const bool marks = !GpuThread::g_pred_emu_marks; // predmark=1: done at submit
                    const bool fold = g_list_fold && is_submit;
                    if (!fold && marks)
                        MarkGpuWrites(job.command);
                    const bool ok = pr.Predict(job.command, *this, impl->pica, impl->memory);
                    if (fold && !ok && marks)
                        MarkGpuWrites(job.command);
                    pr.slot = nullptr;
                    if (job.check) {
                        pw.checked++;
                        const bool l = pr.hash_list != job.hash_list, d = pr.hash_data != job.hash_data;
                        if ((l || d) && pw.races++ < 40)
                            LOG_ERROR(HW_GPU, "PREDASYNC RACE item {} command {}: written between submit and the worker's walk:{}{}",
                                      slot.seq, static_cast<u32>(job.command.id.Value()), l ? " list words" : "",
                                      d ? " vertex/index data" : "");
                    }
                    if (job.list_hash) {
                        pw.checked++;
                        if (HashGuest(list, list_size) != job.list_hash && pw.races++ < 40)
                            LOG_ERROR(HW_GPU, "PREDASYNC RACE item {}: list rewritten while the worker read it", slot.seq);
                    }
                    if (!ok)
                        pw.failed++;
                    if (ok && is_submit) {
                        slot.addr = pr.first_addr;
                        slot.words = std::move(pr.first_list);
                        slot.subs = std::move(pr.sub_lists);
                    }
                    slot.predicted = ok;
                };
                StartPredWorker();
            }
            if (GpuThread::g_pred_async) {
                auto process = impl->system.Kernel().GetCurrentProcess();
                auto slot = std::make_shared<GpuThread::PredSlot>();
                u64 list_hash = 0;
                // predasync=2: the interrupts are predicted here, as without predasync (lean walk)
                int emu_predicted = -1;
                bool resync = false;
                u64 hash_list = 0, hash_data = 0;
                if (GpuThread::g_pred_lean) {
                    if (GpuThread::g_pred_emu_marks)
                        MarkGpuWrites(command); // predmark=1: CPU reads never wait for the worker
                    resync = irq_predictor.IsStale();
                    irq_predictor.lean = true;
                    irq_predictor.hashing = GpuThread::g_pred_check;
                    irq_predictor.hash_list = irq_predictor.hash_data = 0;
                    emu_predicted = irq_predictor.Predict(command, *this, impl->pica, impl->memory) ? 1 : 0;
                    hash_list = irq_predictor.hash_list;
                    hash_data = irq_predictor.hash_data;
                }
                if (GpuThread::g_pred_check && submit && !GpuThread::g_pred_lean)
                    list_hash = HashGuest(impl->memory.GetPhysicalPointer(
                                              VirtualToPhysicalAddress(command.submit_gpu_cmdlist.address)),
                                          command.submit_gpu_cmdlist.size);
                lap(0);
                const u64 seq = GpuThread::PushSlot(
                    [this, command, process, slot] {
                        if (slot->predicted && command.id == Service::GSP::CommandId::SubmitCmdList) {
                            ListPool::Give(std::move(impl->pica.preloaded)); // predpool
                            impl->pica.preloaded = std::move(slot->words);
                            impl->pica.preloaded_addr = slot->addr;
                            for (auto& left : impl->pica.preloaded_sub)
                                ListPool::Give(std::move(left.second));
                            impl->pica.preloaded_sub.assign(std::make_move_iterator(slot->subs.begin()),
                                                            std::make_move_iterator(slot->subs.end()));
                            slot->subs.clear();
                        }
                        ExecuteOn(command, *process);
                    },
                    slot, submit, emu_predicted);
                pw.pending.push_back(slot);
                {
                    std::scoped_lock lock{pw.m};
                    pw.jobs.push_back({command, std::move(slot), stale || resync, list_hash,
                                       GpuThread::g_pred_lean && GpuThread::g_pred_check, hash_list, hash_data});
                }
                pw.job_cv.notify_one();
                if (!GpuThread::g_pred_first_pending)
                    GpuThread::g_pred_first_pending = seq;
                lap(1);
                return;
            }
            // (the worker could not be started: synchronous from here on)
            if (stale)
                irq_predictor.MarkStale();
        }
        if (GpuThread::g_pred_check) {
            // predasyncchk (synchronous predictions): walk dry now, again at the next drain point
            if (std::exchange(pred_stale, false))
                GpuThread::PredDrainIfPending(GpuThread::DrainStale);
            check_gpu = this;
            check_pica = &impl->pica;
            check_memory = &impl->memory;
            IrqPredictor start = irq_predictor.DryCopy(impl->pica); // (resyncs it first if stale)
            IrqPredictor now = start;
            now.Predict(command, *this, impl->pica, impl->memory);
            const u64 seq = GpuThread::NextSeq();
            checks.push_back({command, std::move(start), now.hash_list, now.hash_data, seq});
            if (!GpuThread::g_pred_first_pending)
                GpuThread::g_pred_first_pending = seq;
            t0 = WiiUMeas::g_on ? std::chrono::steady_clock::now() : t0;
        }
        // listfold (N3): a predicted list gets its write-map marks during the predictor's walk
        const bool fold = g_list_fold && command.id == Service::GSP::CommandId::SubmitCmdList &&
                          GpuThread::Predicting();
        if (!fold)
            MarkGpuWrites(command);
        lap(0);
        // DMA copies through the process that queued it
        auto process = impl->system.Kernel().GetCurrentProcess();
        const bool predicted = GpuThread::Predicting() && irq_predictor.Predict(command, *this, impl->pica, impl->memory);
        if (fold && !predicted)
            MarkGpuWrites(command); // the walk failed: the full scan, as before
        lap(1);
        if (list_meas) {
            static u64 n[2], bytes[2], ns[2];
            static u32 calls = 0;
            const u32 k = list_same ? 1 : 0;
            n[k]++;
            bytes[k] += list_bytes;
            ns[k] += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now() - lm0).count());
            if (++calls % 600 == 0) {
                LOG_INFO(HW_GPU,
                         "LISTMEMO per 600 lists: same as the last list at that address {} ({} KB, mark+predict {:.0f} us each); "
                         "new {} ({} KB, {:.0f} us each)",
                         n[1], bytes[1] / 1024, n[1] ? ns[1] / 1e3 / n[1] : 0.0, n[0], bytes[0] / 1024,
                         n[0] ? ns[0] / 1e3 / n[0] : 0.0);
                n[0] = n[1] = bytes[0] = bytes[1] = ns[0] = ns[1] = 0;
            }
        }
        if (predicted && command.id == Service::GSP::CommandId::SubmitCmdList) {
            // The GPU thread may run this after the game has rewritten the list
            GpuThread::Push(
                [this, command, process, words = std::move(irq_predictor.first_list),
                 subs = std::move(irq_predictor.sub_lists),
                 addr = irq_predictor.first_addr]() mutable {
                    if (WiiUMeas::g_on && !words.empty()) {
                        // BB1 step 2 measurement: did the game rewrite the list after submitting it?
                        static u64 lists = 0, changed = 0, bytes = 0;
                        const u8* now = impl->memory.GetPhysicalPointer(addr);
                        lists++;
                        bytes += words.size() * 4;
                        if (now) {
                            for (std::size_t w = 0; w < words.size(); w++) {
                                u32 v;
                                std::memcpy(&v, now + 4 * w, 4);
                                if ((std::endian::native == std::endian::big ? Common::swap32(v) : v) != words[w]) {
                                    changed++;
                                    break;
                                }
                            }
                        }
                        if (lists % 600 == 0)
                            LOG_INFO(HW_GPU, "LISTCHANGE {} lists ({:.0f} KB avg {:.1f} KB): {} rewritten before the GPU thread ran them",
                                     lists, bytes / 1024.0, bytes / 1024.0 / lists, changed);
                    }
                    ListPool::Give(std::move(impl->pica.preloaded)); // predpool
                    impl->pica.preloaded = std::move(words);
                    impl->pica.preloaded_addr = addr;
                    for (auto& left : impl->pica.preloaded_sub)
                        ListPool::Give(std::move(left.second));
                    impl->pica.preloaded_sub.assign(std::make_move_iterator(subs.begin()),
                                                    std::make_move_iterator(subs.end()));
                    ExecuteOn(command, *process);
                },
                false, false, true);
            lap(2);
            return;
        }
        GpuThread::Push([this, command, process] { ExecuteOn(command, *process); }, false,
                        !predicted, command.id == Service::GSP::CommandId::SubmitCmdList);
        lap(2);
        return;
    }
    ExecuteOn(command, *impl->system.Kernel().GetCurrentProcess());
}


// Emulation thread, as a GSP command is queued for the GPU thread: the FCRAM it will write
void GPU::MarkGpuWrites(const Service::GSP::Command& command) {
    using Service::GSP::CommandId;
    switch (command.id) {
    case CommandId::RequestDma:
        GpuWriteMap::Mark(VirtualToPhysicalAddress(command.dma_request.dest_address),
                          command.dma_request.size);
        break;
    case CommandId::SubmitCmdList:
        GpuWriteMap::ScanCommandList(
            VirtualToPhysicalAddress(command.submit_gpu_cmdlist.address),
            command.submit_gpu_cmdlist.size, [this](PAddr addr, u32) {
                return reinterpret_cast<const u32*>(impl->memory.GetPhysicalPointer(addr));
            });
        break;
    case CommandId::MemoryFill: {
        const auto& p = command.memory_fill;
        if (p.start1 && p.end1 > p.start1)
            GpuWriteMap::Mark(VirtualToPhysicalAddress(p.start1), p.end1 - p.start1);
        if (p.start2 && p.end2 > p.start2)
            GpuWriteMap::Mark(VirtualToPhysicalAddress(p.start2), p.end2 - p.start2);
        break;
    }
    case CommandId::DisplayTransfer: {
        const auto& p = command.display_transfer;
        const u32 width = p.out_buffer_size & 0xFFFF, height = p.out_buffer_size >> 16;
        GpuWriteMap::Mark(VirtualToPhysicalAddress(p.out_buffer_address), width * height * 4);
        break;
    }
    case CommandId::TextureCopy: {
        const auto& p = command.texture_copy;
        // the output may be strided: generous (gaps up to as much again, plus 1 MB)
        GpuWriteMap::Mark(VirtualToPhysicalAddress(p.out_buffer_address), p.size * 2 + (1u << 20));
        break;
    }
    default:
        break;
    }
}

void GPU::ExecuteOn(const Service::GSP::Command& command, Kernel::Process& process) {
    using Service::GSP::CommandId;
    auto& regs = ExecPica().regs;

    switch (command.id) {
    case CommandId::RequestDma: {
        impl->system.Memory().RasterizerFlushVirtualRegion(
            command.dma_request.source_address, command.dma_request.size, Memory::FlushMode::Flush);
        impl->system.Memory().RasterizerFlushVirtualRegion(command.dma_request.dest_address,
                                                           command.dma_request.size,
                                                           Memory::FlushMode::Invalidate);

        // TODO(Subv): These memory accesses should not go through the application's memory mapping.
        // They should go through the GSP module's memory mapping.
        impl->memory.CopyBlock(process, command.dma_request.dest_address,
                               command.dma_request.source_address, command.dma_request.size);

        auto is_vram = [&](u32 addr) {
            return addr >= Memory::VRAM_VADDR && addr <= Memory::VRAM_VADDR_END;
        };

        u64 delay = DelayGenerator::CalculateDelayNanoseconds(
            DelayGenerator::GetCopyMode(is_vram(command.dma_request.source_address),
                                        is_vram(command.dma_request.dest_address)),
            false, command.dma_request.size);

        impl->signal_interrupt(Service::GSP::InterruptId::DMA, delay);
        break;
    }
    case CommandId::SubmitCmdList: {
        auto& params = command.submit_gpu_cmdlist;
        auto& cmdbuffer = regs.internal.pipeline.command_buffer;
        if (GuestProf::g_on) [[unlikely]]
            GuestProf::List(params.address, params.size);

        // Write to the command buffer GPU registers
        cmdbuffer.addr[0].Assign(VirtualToPhysicalAddress(params.address) >> 3);
        cmdbuffer.size[0].Assign(params.size >> 3);
        cmdbuffer.trigger[0] = 1;

        // Trigger processing of the command list
        SubmitCmdList(0);
        break;
    }
    case CommandId::MemoryFill: {
        auto& params = command.memory_fill;
        auto& memfill = regs.memory_fill_config;

        // Write to the memory fill GPU registers.
        // If both buffers are set GSP dispatches PSC0 only.
        const bool has_both_bufs = params.start1 != 0 && params.start2 != 0;
        if (params.start1 != 0) {
            memfill[0].address_start = VirtualToPhysicalAddress(params.start1) >> 3;
            memfill[0].address_end = VirtualToPhysicalAddress(params.end1) >> 3;
            memfill[0].value_32bit = params.value1;
            memfill[0].control = params.control1;
            MemoryFill(0, has_both_bufs ? std::numeric_limits<u32>::max() : 0);
        }
        if (params.start2 != 0) {
            memfill[1].address_start = VirtualToPhysicalAddress(params.start2) >> 3;
            memfill[1].address_end = VirtualToPhysicalAddress(params.end2) >> 3;
            memfill[1].value_32bit = params.value2;
            memfill[1].control = params.control2;
            MemoryFill(1, has_both_bufs ? 0 : 1);
        }
        break;
    }
    case CommandId::DisplayTransfer: {
        auto& params = command.display_transfer;
        auto& display_transfer = regs.display_transfer_config;

        // Write to the transfer engine GPU registers.
        display_transfer.input_address = VirtualToPhysicalAddress(params.in_buffer_address) >> 3;
        display_transfer.output_address = VirtualToPhysicalAddress(params.out_buffer_address) >> 3;
        display_transfer.input_size = params.in_buffer_size;
        display_transfer.output_size = params.out_buffer_size;
        display_transfer.flags = params.flags;
        display_transfer.trigger.Assign(1);

        // Trigger the display transfer.
        MemoryTransfer();
        break;
    }
    case CommandId::TextureCopy: {
        auto& params = command.texture_copy;
        auto& texture_copy = regs.display_transfer_config;

        // Write to the transfer engine GPU registers.
        texture_copy.input_address = VirtualToPhysicalAddress(params.in_buffer_address) >> 3;
        texture_copy.output_address = VirtualToPhysicalAddress(params.out_buffer_address) >> 3;
        texture_copy.texture_copy.size = params.size;
        texture_copy.texture_copy.input_size = params.in_width_gap;
        texture_copy.texture_copy.output_size = params.out_width_gap;
        texture_copy.flags = params.flags;
        texture_copy.trigger.Assign(1);

        // Trigger the texture copy.
        MemoryTransfer();
        break;
    }
    case CommandId::CacheFlush: {
        // Rasterizer flushing handled elsewhere in CPU read/write and other GPU handlers
        // Use command.cache_flush.regions to implement this handler
        break;
    }
    default:
        LOG_ERROR(HW_GPU, "Unknown command {:#08X}", command.id.Value());
    }

    // Notify debugger that a GSP command was processed.
    if (impl->debug_context) {
        impl->debug_context->OnEvent(Pica::DebugContext::Event::GSPCommandProcessed, &command);
    }
}

void GPU::SetBufferSwap(u32 screen_id, const Service::GSP::FrameBufferInfo& info) {
    p3_calls[6]++;
    if (GpuThread::Enabled() && !GpuThread::OnGpuThread()) {
        GpuThread::Push([this, screen_id, info] { SetBufferSwap(screen_id, info); });
        return;
    }
    const PAddr phys_address_left = VirtualToPhysicalAddress(info.address_left);
    const PAddr phys_address_right = VirtualToPhysicalAddress(info.address_right);
    {
        // What the game asks for, once per distinct screen setup (the 180-pixel-stride RGBA8
        // framebuffer question)
        static std::vector<std::array<u32, 4>> seen;
        const std::array<u32, 4> key{screen_id, phys_address_left, info.format, info.stride};
        if (seen.size() < 64 && std::find(seen.begin(), seen.end(), key) == seen.end()) {
            seen.push_back(key);
            LOG_INFO(HW_GPU, "FBINFO screen {} fb {} {:08x} format {:08x} stride {} shown {}",
                     screen_id, info.active_fb, phys_address_left, info.format, info.stride,
                     info.shown_fb);
        }
    }

    // Update framebuffer properties.
    auto& framebuffer = ExecPica().regs.framebuffer_config[screen_id];
    if (info.active_fb == 0) {
        framebuffer.address_left1 = phys_address_left;
        framebuffer.address_right1 = phys_address_right;
    } else {
        framebuffer.address_left2 = phys_address_left;
        framebuffer.address_right2 = phys_address_right;
    }

    framebuffer.stride = info.stride;
    framebuffer.format = info.format;
    framebuffer.active_fb = info.shown_fb;

    if (screen_id == 0 && WiiUMeas::g_on) {
        static PAddr meas_last = 0;
        const PAddr shown =
            framebuffer.active_fb == 0 ? framebuffer.address_left1 : framebuffer.address_left2;
        if (shown != meas_last) {
            meas_last = shown;
            WiiUMeas::Frame();
        }
    }

    // Wii U frameskip: a top-screen swap ends a game frame (games at 30 fps swap every other
    // VBlank, so counting VBlanks would skip none or all of their draws). Only a swap to another
    // buffer counts: some games re-swap the same one every VBlank.
    auto& pica = ExecPica();
    if (screen_id == 0 && pica.frameskip != 0) {
        static PAddr last_shown = 0;
        const PAddr shown =
            framebuffer.active_fb == 0 ? framebuffer.address_left1 : framebuffer.address_left2;
        if (shown != last_shown) {
            last_shown = shown;
            pica.shown_frame_skipped = pica.skip_draws;
            pica.skip_draws = (++pica.game_frames % (pica.frameskip + 1)) != 0;
        }
    }

    // Notify debugger about the buffer swap.
    if (impl->debug_context) {
        impl->debug_context->OnEvent(Pica::DebugContext::Event::BufferSwapped, nullptr);
    }

    if (screen_id == 0) {
        MicroProfileFlip();
        impl->system.perf_stats->EndGameFrame();
        right_eye_disabler->ReportEndFrame();
    }
}

void GPU::SetColorFill(const Pica::ColorFill& fill) {
    p3_calls[6]++;
    if (GpuThread::Enabled() && !GpuThread::OnGpuThread()) {
        GpuThread::Push([this, fill] { SetColorFill(fill); });
        return;
    }
    ExecPica().regs_lcd.color_fill_top = fill;
    ExecPica().regs_lcd.color_fill_bottom = fill;
}

u32 GPU::ReadReg(VAddr addr) {
    p3_calls[5]++;
    GpuThread::WaitIdle();
    switch (addr & 0xFFFFF000) {
    case VADDR_LCD: {
        const u32 offset = addr - VADDR_LCD;
        const u32 index = offset / sizeof(u32);
        ASSERT(addr % sizeof(u32) == 0);
        ASSERT(index < Pica::RegsLcd::NumIds());
        return ExecPica().regs_lcd[index];
    }
    case VADDR_GPU:
    case VADDR_GPU + 0x1000: {
        const u32 offset = addr - VADDR_GPU;
        const u32 index = offset / sizeof(u32);
        ASSERT(addr % sizeof(u32) == 0);
        ASSERT(index < Pica::PicaCore::Regs::NUM_REGS);
        return ExecPica().regs.reg_array[index];
    }
    default:
        UNREACHABLE_MSG("Read from unknown GPU address {:#08X}", addr);
    }
}

void GPU::WriteReg(VAddr addr, u32 data) {
    p3_calls[4]++;
    if (GpuThread::Enabled() && !GpuThread::OnGpuThread()) {
        // Direct writes to the fill/transfer engines or the PICA registers (command lists) can
        // start GPU writes the write map can't see: stop trusting it
        const u32 offset = addr - VADDR_GPU;
        if ((addr & 0xFFFFF000) != VADDR_LCD &&
            ((offset >= 0x10 && offset < 0x30) || (offset >= 0xC00 && offset < 0xC40) ||
             offset >= 0x1000)) {
            // Only writes that start GPU work the map can't see turn it off (Pokemon OR's boot
            // writes zeros to the fill/transfer controls and a few PICA control registers: those
            // start nothing). Fill controls 0x1C/0x2C and the transfer control 0xC18 start on bit
            // 0; PICA draws (0x22E/0x22F) and command-list jumps (0x23C/0x23D) always do; a new
            // colour/depth buffer address (0x11C/0x11D) is marked like a command list's
            bool starts = false;
            if (offset == 0x1C || offset == 0x2C || offset == 0xC18) {
                starts = (data & 1) != 0;
            } else if (offset >= 0x1000) {
                const u32 id = (offset - 0x1000) / 4;
                if (id == 0x11C || id == 0x11D)
                    GpuWriteMap::Mark(data << 3, 4u << 20);
                starts = id == 0x22E || id == 0x22F || id == 0x23C || id == 0x23D;
            }
            static int logged = 0;
            if (logged < 64) { // which registers a game writes directly
                logged++;
                LOG_INFO(HW_GPU, "DIRECTREG offset {:04x} = {:08x}{}", offset, data,
                         starts ? " (starts GPU work: write map off)" : "");
            }
            if (starts)
                GpuWriteMap::Disable("direct GPU register write");
        }
        // Fills, transfers and command lists started this way are not predicted (predictirq):
        // wait for them, and resync the predictor's registers before the next prediction
        MarkPredictorStale();
        GpuThread::Push([this, addr, data] { WriteReg(addr, data); }, false, true);
        return;
    }
    switch (addr & 0xFFFFF000) {
    case VADDR_LCD: {
        const u32 offset = addr - VADDR_LCD;
        const u32 index = offset / sizeof(u32);
        ASSERT(addr % sizeof(u32) == 0);
        ASSERT(index < Pica::RegsLcd::NumIds());
        ExecPica().regs_lcd[index] = data;
        break;
    }
    case VADDR_GPU:
    case VADDR_GPU + 0x1000: {
        const u32 offset = addr - VADDR_GPU;
        const u32 index = offset / sizeof(u32);

        ASSERT(addr % sizeof(u32) == 0);
        ASSERT(index < Pica::PicaCore::Regs::NUM_REGS);
        ExecPica().regs.reg_array[index] = data;
        {
            // Direct writes to the screen format/stride/address (the FBINFO question)
            static u32 logged = 0;
            for (u32 s = 0; s < 2; s++) {
                const u32 f = GPU_REG_INDEX(framebuffer_config[0].format) +
                              s * (GPU_REG_INDEX(framebuffer_config[1].format) -
                                   GPU_REG_INDEX(framebuffer_config[0].format));
                const u32 st = f + (GPU_REG_INDEX(framebuffer_config[0].stride) -
                                    GPU_REG_INDEX(framebuffer_config[0].format));
                const u32 a = f + (GPU_REG_INDEX(framebuffer_config[0].address_left1) -
                                   GPU_REG_INDEX(framebuffer_config[0].format));
                if ((index == f || index == st || index == a || index == a + 1) && logged < 64) {
                    logged++;
                    LOG_INFO(HW_GPU, "FBREG screen {} {} = {:08x}", s,
                             index == f ? "format" : index == st ? "stride" : "address", data);
                }
            }
        }

        // Handle registers that trigger GPU actions
        switch (index) {
        case GPU_REG_INDEX(memory_fill_config[0].trigger):
            MemoryFill(0, 0);
            break;
        case GPU_REG_INDEX(memory_fill_config[1].trigger):
            MemoryFill(1, 1);
            break;
        case GPU_REG_INDEX(display_transfer_config.trigger):
            MemoryTransfer();
            break;
        case GPU_REG_INDEX(internal.pipeline.command_buffer.trigger[0]):
            SubmitCmdList(0);
            break;
        case GPU_REG_INDEX(internal.pipeline.command_buffer.trigger[1]):
            SubmitCmdList(1);
            break;
        default:
            break;
        }
        break;
    }
    default:
        UNREACHABLE_MSG("Write to unknown GPU address {:#08X}", addr);
    }
}

VideoCore::RendererBase& GPU::Renderer() {
    return *impl->renderer;
}

Pica::PicaCore& GPU::PicaCore() {
    return DrawPica(); // D6: the rasterizer's (frameskip / ffwd flags, renderer state)
}

const Pica::PicaCore& GPU::PicaCore() const {
    return GpuThread::g_d6 ? impl->pica_draw : impl->pica;
}

GraphicsDebugger& GPU::Debugger() {
    return impl->gpu_debugger;
}

void GPU::ApplyPerProgramSettings(u64 program_ID) {
    auto hack = Common::Hacks::hack_manager.GetHack(
        Common::Hacks::HackType::ACCURATE_MULTIPLICATION, program_ID);
    bool use_accurate_mul = Settings::values.shaders_accurate_mul.GetValue();
    if (hack) {
        switch (hack->mode) {
        case Common::Hacks::HackAllowMode::DISALLOW:
            use_accurate_mul = false;
            break;
        case Common::Hacks::HackAllowMode::FORCE:
            use_accurate_mul = true;
            break;
        case Common::Hacks::HackAllowMode::ALLOW:
        default:
            break;
        }
    }
    impl->rasterizer->SetAccurateMul(use_accurate_mul);
}

void GPU::SubmitCmdList(u32 index) {
    // Check if a command list was triggered.
    auto& config = ExecPica().regs.internal.pipeline.command_buffer;
    if (!config.trigger[index]) {
        return;
    }

    MICROPROFILE_SCOPE(GPU_CmdlistProcessing);
    p3_calls[7]++;
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Gpu);

    // Forward command list processing to the PICA core.
    const PAddr addr = config.GetPhysicalAddress(index);
    const u32 size = config.GetSize(index);
    ExecPica().ProcessCmdList(addr, size,
                              !right_eye_disabler->ShouldAllowCmdQueueTrigger(addr, size));
    config.trigger[index] = 0;
}

// xferlog=<first>,<last> (NSMB2 wipe strip): XFER lines for every fill / display transfer /
// texture copy between those vblanks: addresses, sizes, accelerated or software
u32 g_xfer_first = 0, g_xfer_last = 0;
static u32 xfer_vblank = 0;
static bool XferLog() {
    return g_xfer_last && xfer_vblank >= g_xfer_first && xfer_vblank <= g_xfer_last;
}
bool g_wipe_log = false;
bool WipeLogActive() {
    return g_wipe_log && XferLog();
}
u32 XferVblank() {
    return xfer_vblank;
}

void GPU::MemoryFill(u32 index, u32 intr_index) {
    // Check if a memory fill was triggered.
    auto& config = ExecPica().regs.memory_fill_config[index];
    if (!config.trigger) {
        return;
    }

    // Perform memory fill.
    const bool fill_hw = impl->rasterizer->AccelerateFill(config);
    if (!fill_hw) {
        impl->sw_blitter->MemoryFill(config);
    }
    if (XferLog())
        LOG_INFO(HW_GPU, "XFER vblank {} fill {} {:08x}-{:08x} value {:08x} width {}", xfer_vblank,
                 fill_hw ? "hw" : "sw", config.GetStartAddress(), config.GetEndAddress(),
                 config.value_32bit, config.fill_24bit ? 24 : config.fill_32bit ? 32 : 16);

    // Treat fill as texture transfer from VRAM
    u64 delay = DelayGenerator::CalculateDelayNanoseconds(
        DelayGenerator::GetCopyMode(true, config.IsVRAM()), true,
        config.GetEndAddress() - config.GetStartAddress());

    // It seems that it won't signal interrupt if "address_start" is zero.
    // TODO: hwtest this
    if (config.GetStartAddress() != 0) {
        if (intr_index == 0) {
            impl->signal_interrupt(Service::GSP::InterruptId::PSC0, delay);
        } else if (intr_index == 1) {
            impl->signal_interrupt(Service::GSP::InterruptId::PSC1, delay);
        }
    }

    // Reset "trigger" flag and set the "finish" flag
    // This was confirmed to happen on hardware even if "address_start" is zero.
    config.trigger.Assign(0);
    config.finished.Assign(1);
}

void GPU::MemoryTransfer() {
    // Check if a transfer was triggered.
    auto& config = ExecPica().regs.display_transfer_config;
    if (!config.trigger.Value()) {
        return;
    }

    MICROPROFILE_SCOPE(GPU_DisplayTransfer);
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Transfer);

    // Notify debugger about the display transfer.
    if (impl->debug_context) {
        impl->debug_context->OnEvent(Pica::DebugContext::Event::IncomingDisplayTransfer, nullptr);
    }

    u64 delay{};
    // Perform memory transfer
    if (config.is_texture_copy) {
        const bool copy_hw = impl->rasterizer->AccelerateTextureCopy(config);
        if (!copy_hw) {
            if (GpuThread::SnapshotApplies(config.GetPhysicalInputAddress(), config.texture_copy.size * 2)) [[unlikely]]
                GpuThread::g_snap_misses.fetch_add(1, std::memory_order_relaxed);
            impl->sw_blitter->TextureCopy(config);
        }
        if (XferLog())
            LOG_INFO(HW_GPU, "XFER vblank {} texcopy {} {:08x} -> {:08x} size {} in {}/{} out {}/{}",
                     xfer_vblank, copy_hw ? "hw" : "sw", config.GetPhysicalInputAddress(),
                     config.GetPhysicalOutputAddress(), config.texture_copy.size,
                     config.texture_copy.input_width.Value(), config.texture_copy.input_gap.Value(),
                     config.texture_copy.output_width.Value(), config.texture_copy.output_gap.Value());
        delay = DelayGenerator::CalculateDelayNanoseconds(
            DelayGenerator::GetCopyMode(config.IsInputVRAM(), config.IsOutputVRAM()), true,
            config.texture_copy.size);
    } else {
        if (right_eye_disabler->ShouldAllowDisplayTransfer(config.GetPhysicalInputAddress(),
                                                           config.input_height)) {
            const bool xfer_hw = impl->rasterizer->AccelerateDisplayTransfer(config);
            if (!xfer_hw) {
                if (GpuThread::SnapshotApplies(config.GetPhysicalInputAddress(),
                                               config.input_width * config.input_height * 4)) [[unlikely]]
                    GpuThread::g_snap_misses.fetch_add(1, std::memory_order_relaxed);
                impl->sw_blitter->DisplayTransfer(config);
            }
            if (XferLog())
                LOG_INFO(HW_GPU, "XFER vblank {} display {} {:08x} {}x{} fmt {} -> {:08x} {}x{} fmt {} flip {} scale {}",
                         xfer_vblank, xfer_hw ? "hw" : "sw", config.GetPhysicalInputAddress(),
                         config.input_width.Value(), config.input_height.Value(),
                         static_cast<u32>(config.input_format.Value()), config.GetPhysicalOutputAddress(),
                         config.output_width.Value(), config.output_height.Value(),
                         static_cast<u32>(config.output_format.Value()), config.flip_vertically.Value(),
                         static_cast<u32>(config.scaling.Value()));
        }
        delay = DelayGenerator::CalculateDelayNanoseconds(
            DelayGenerator::GetCopyMode(config.IsInputVRAM(), config.IsOutputVRAM()), true,
            config.input_width * config.input_height * BytesPerPixel(config.input_format));
    }

    // Complete transfer.
    config.trigger.Assign(0);
    impl->signal_interrupt(Service::GSP::InterruptId::PPF, delay);
}

void GPU::VBlankCallback(std::uintptr_t user_data, s64 cycles_late) {
    xfer_vblank++;
    if (vblank_hook)
        vblank_hook();
    // Signal to GSP that GPU interrupt has occurred
    impl->signal_interrupt(Service::GSP::InterruptId::PDC0, 0);
    impl->signal_interrupt(Service::GSP::InterruptId::PDC1, 0);

    // Present renderered frame. With the GPU thread on, the emulation runs at most two
    // presents ahead of it. The fence makes the interrupts of the work queued two frames back
    // deliverable at a fixed emulated time, whatever the GPU thread's speed.
    GpuThread::FrameFence();
    GpuThread::ThrottleSwaps();
    // The frame limiter's emulated time, read here: on the GPU thread it would race the timers
    const auto now_us = impl->timing.GetGlobalTimeUs();
    const u64 now_ticks = impl->timing.GetGlobalTicks();
    GpuThread::Push([this, now_us, now_ticks] {
        present_ticks = now_ticks;
        impl->renderer->SetFrameTime(now_us);
        impl->renderer->SwapBuffers();
    }, true);
    static u32 vblanks = 0;
    if (++vblanks % 300 == 0) {
        LOG_INFO(HW_GPU,
                 "P3CALLS per 300 vblanks: flush={} invalidate={} flush+inv={} execute={} "
                 "writereg={} readreg={} swap/fill={} cmdlists={}",
                 p3_calls[0].load(), p3_calls[1].load(), p3_calls[2].load(), p3_calls[3].load(),
                 p3_calls[4].load(), p3_calls[5].load(), p3_calls[6].load(), p3_calls[7].load());
        for (auto& c : p3_calls)
            c = 0;
        if (GpuThread::g_pred_async || GpuThread::g_pred_check) {
            static const char* const why[] = {"deliver", "idle", "fence", "read", "write", "stale", "other"};
            std::string text;
            for (u32 w = 0; w < GpuThread::DrainWhyCount; w++)
                if (pw.drains[w])
                    text += fmt::format(" {}={}/{}w/{:.2f}ms", why[w], pw.drains[w], pw.drain_waits[w],
                                        pw.drain_wait_ns[w] / 1e6);
            LOG_INFO(HW_GPU,
                     "PREDASYNC per 300 vblanks: jobs={} worker busy={:.1f}ms max job={:.2f}ms failed={} "
                     "bound={}; GPU slot waits={} ({:.2f}ms); drains (count/waited/wait):{}; race checks={} races={}",
                     pw.jobs_done.exchange(0), pw.busy_ns.exchange(0) / 1e6, pw.max_ns.exchange(0) / 1e6,
                     pw.failed.exchange(0), g_pred_bound_hits.load(),
                     GpuThread::g_slot_waits.exchange(0), GpuThread::g_slot_wait_ns.exchange(0) / 1e6,
                     text.empty() ? std::string(" none") : text, pw.checked.exchange(0), pw.races.load());
            for (u32 w = 0; w < GpuThread::DrainWhyCount; w++)
                pw.drains[w] = pw.drain_waits[w] = pw.drain_wait_ns[w] = 0;
        }
    }

    // Reschedule recurrent event
    impl->timing.ScheduleEvent(FRAME_TICKS - cycles_late, impl->vblank_event);
}

void GPU::RecreateRenderer(Frontend::EmuWindow& emu_window, Frontend::EmuWindow* secondary_window) {
    // Reset the renderer (this will destroy OpenGL resources)
    impl->renderer.reset();

    // Create a new renderer
    impl->renderer =
        VideoCore::CreateRenderer(emu_window, secondary_window, DrawPica(), impl->system);
    impl->rasterizer = impl->renderer->Rasterizer();

    // Rebind the rasterizer to the PICA GPU
    DrawPica().BindRasterizer(impl->rasterizer);

    // Update the sw_blitter with the new rasterizer
    impl->sw_blitter = std::make_unique<SwRenderer::SwBlitter>(impl->memory, impl->rasterizer);

    // Re-apply per-game configuration and reload disk shader cache
    u64 program_id{};
    impl->system.GetAppLoader().ReadProgramId(program_id);
    ApplyPerProgramSettings(program_id);
    if (Settings::values.use_disk_shader_cache) {
        impl->renderer->Rasterizer()->LoadDefaultDiskResources(false, nullptr);
    }

    // Mark ALL GPU registers as dirty so current state gets uploaded to new renderer
    DrawPica().dirty_regs.SetAllDirty();
    DrawPica().fs_memo_dirty = true;

    // Also mark shader setups as dirty so uniforms get re-uploaded and
    // stale pointers to the old rasterizer's JIT cache are cleared.
    DrawPica().vs_setup.uniforms_dirty = true;
    DrawPica().vs_setup.f_dirty = {~u64{0}, ~u64{0}};
    DrawPica().vs_setup.cached_shader = nullptr;
    DrawPica().gs_setup.uniforms_dirty = true;
    DrawPica().gs_setup.cached_shader = nullptr;

    // Mark all cached LUT/table state in pica as dirty
    DrawPica().lighting.lut_dirty = DrawPica().lighting.LutAllDirty;
    DrawPica().fog.lut_dirty = true;
    DrawPica().proctex.table_dirty = DrawPica().proctex.TableAllDirty;
}

void GPU::ReleaseRenderer() {
    // Just reset the renderer to release OpenGL resources
    // Don't null out rasterizer pointer as it will become dangling
    impl->renderer.reset();
    impl->sw_blitter.reset();
    LOG_INFO(HW_GPU, "Renderer released for context destroy");
}

template <class Archive>
void GPU::serialize(Archive& ar, const u32 file_version) {
    GpuThread::PredDrainIfPending(GpuThread::DrainOther);
    ar & impl->pica;
    MarkPredictorStale();
    if constexpr (Archive::is_loading::value) {
        if (GpuThread::g_d6) {
            // D6: the draw thread's instance starts from the same state (a copy through the same
            // serializer), and the first packet brings every register over again
            std::ostringstream os(std::ios::binary);
            {
                oarchive out{os};
                out & impl->pica;
            }
            std::istringstream is(os.str(), std::ios::binary);
            {
                iarchive in{is};
                in & impl->pica_draw;
            }
            impl->pica.dirty_regs.SetAllDirty();
        }
    }
}

SERIALIZE_IMPL(GPU)

} // namespace VideoCore
