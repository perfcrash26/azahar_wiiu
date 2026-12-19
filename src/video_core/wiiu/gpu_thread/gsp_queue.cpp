// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <fmt/format.h>
#include "common/hash.h"
#include "common/logging/log.h"
#include "common/wiiu_perf.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/memory.h"
#include "core/wiiu/pagemarks/write_map.h"
#include "video_core/pica/pica_core.h"
#include "video_core/wiiu/diag/gpu_diag.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"
#include "video_core/wiiu/gpu_thread/gsp_queue.h"
#include "video_core/wiiu/gpu_thread/list_pool.h"
#include "video_core/wiiu/irq/irq_predictor.h"
#include "video_core/wiiu/irq/irq_rules.h"
#include "video_core/wiiu_meas.h"
#ifdef __WIIU__
#include <coreinit/thread.h>
#include <coreinit/time.h>
namespace WiiUPerf {
extern volatile std::uint32_t g_pred_stage, g_pred_seq, g_pred_since_ms; // watchdog (wiiu_perf.cpp)
}
#endif

namespace VideoCore::GspQueue {

using Service::GSP::Command;
using Service::GSP::CommandId;

namespace {

Binding bound;
IrqPredictor irq_predictor;  // the one GPU's (emulation thread; predasync=1: the worker)
IrqPredictor fill_predictor; // predasync=2: the worker's (copies, vtxguard, write map; posts nothing)

// ---- predasync (bet G): marks + Predict on a worker on core 0 ----
struct PredJob {
    Command command;
    std::shared_ptr<GpuThread::PredSlot> slot;
    bool stale;    // resync the predictor first (a direct register write or a state load before it)
    u64 list_hash; // predasyncchk: the submitted list's bytes at submit (0: not checked)
    bool check;    // predasync=2 + predasyncchk: compare the walks' hashes
    u64 hash_list, hash_data; // (the emulation thread's lean walk at submit)
};
struct PredWorker {
    std::mutex m;
    std::condition_variable job_cv, done_cv;
    std::deque<PredJob> jobs;
    u64 done_seq = 0;
    bool quit = false, started = false;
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
    u64 copy_waits = 0, copy_waited = 0, copy_wait_ns = 0; // predcopywait
    u64 drains[GpuThread::DrainWhyCount] = {}, drain_waits[GpuThread::DrainWhyCount] = {},
        drain_wait_ns[GpuThread::DrainWhyCount] = {};
};
PredWorker pw;
bool pred_stale = true; // emulation thread: MarkStale requested since the last command (the predictor starts stale)

// predasyncchk without predasync: commands walked (dry) at submit, walked again at the next drain
struct CheckJob {
    Command command;
    IrqPredictor start; // the predictor state the walk starts from
    u64 hash_list, hash_data, seq;
};
std::deque<CheckJob> checks;

u64 NsSince(std::chrono::steady_clock::time_point t0) {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count());
}

u64 HashGuest(const u8* p, u32 size) {
    return p && size ? Common::ComputeHash64<Common::HashAlgo64::CityHash>(p, size) | 1 : 1;
}

const u8* ListPointer(const Command& command) {
    return bound.memory->GetPhysicalPointer(bound.to_physical(command.submit_gpu_cmdlist.address));
}

bool Predict(IrqPredictor& predictor, const Command& command) {
    return predictor.Predict(command, *bound.gpu, *bound.pica, *bound.memory);
}

void LogRace(const char* when, u64 seq, const Command& command, bool list, bool data) {
    if (pw.races++ < 40)
        LOG_ERROR(HW_GPU, "PREDASYNC RACE item {} command {}: written between submit and {}:{}{}", seq,
                  static_cast<u32>(command.id.Value()), when, list ? " list words" : "",
                  data ? " vertex/index data" : "");
}

// Emulation thread, as a GSP command is queued for the GPU thread: the FCRAM it will write
void MarkGpuWrites(const Command& command) {
    const auto& pa = bound.to_physical;
    switch (command.id) {
    case CommandId::RequestDma:
        GpuWriteMap::Mark(pa(command.dma_request.dest_address), command.dma_request.size, "dma");
        break;
    case CommandId::SubmitCmdList:
        GpuWriteMap::MarkTargets(); // vrammap: the list may draw to the targets without setting them
        GpuWriteMap::ScanCommandList(
            pa(command.submit_gpu_cmdlist.address), command.submit_gpu_cmdlist.size,
            [](PAddr addr, u32) {
                return reinterpret_cast<const u32*>(bound.memory->GetPhysicalPointer(addr));
            });
        break;
    case CommandId::MemoryFill: {
        const auto& p = command.memory_fill;
        if (p.start1 && p.end1 > p.start1)
            GpuWriteMap::Mark(pa(p.start1), p.end1 - p.start1, "fill");
        if (p.start2 && p.end2 > p.start2)
            GpuWriteMap::Mark(pa(p.start2), p.end2 - p.start2, "fill");
        break;
    }
    case CommandId::DisplayTransfer: {
        const auto& p = command.display_transfer;
        const u32 width = static_cast<u32>(p.out_buffer_size) & 0xFFFF,
                  height = static_cast<u32>(p.out_buffer_size) >> 16; // u32_le: explicit (big-endian builds)
        GpuWriteMap::Mark(pa(p.out_buffer_address),
                          width * height * GpuWriteMap::TransferBytesPerPixel(static_cast<u32>(p.flags)),
                          "display transfer");
        break;
    }
    case CommandId::TextureCopy: {
        const auto& p = command.texture_copy;
        // the output may be strided: generous (gaps up to as much again, plus 1 MB)
        GpuWriteMap::Mark(pa(p.out_buffer_address), p.size * 2 + (1u << 20), "texture copy");
        break;
    }
    default:
        break;
    }
}

/// GPU thread: the list as the emulation thread (or the worker) read it, instead of guest memory
void Preload(PAddr addr, std::vector<u32>&& words,
             std::vector<std::pair<PAddr, std::vector<u32>>>&& subs) {
    bound.pica->preloaded.Set(addr, std::move(words), std::move(subs));
}

// ---- the worker ----

// Worker: MarkGpuWrites + Predict into the job's slot
void RunPredJob(PredJob& job) {
    const bool is_submit = job.command.id == CommandId::SubmitCmdList;
    auto& slot = *job.slot;
    const u8* list = nullptr;
    u32 list_size = 0;
    if (job.list_hash) {
        list_size = job.command.submit_gpu_cmdlist.size;
        list = ListPointer(job.command);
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
    if (fold && marks)
        GpuWriteMap::MarkTargets(); // the walk marks only targets the list sets
    if (!fold && marks)
        MarkGpuWrites(job.command);
    const bool ok = Predict(pr, job.command);
    if (fold && !ok && marks)
        MarkGpuWrites(job.command);
    pr.slot = nullptr;
    if (job.check) {
        pw.checked++;
        const bool l = pr.hash_list != job.hash_list, d = pr.hash_data != job.hash_data;
        if (l || d)
            LogRace("the worker's walk", slot.seq, job.command, l, d);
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
}

void RunTimedJob(PredJob& job) {
    const auto t0 = std::chrono::steady_clock::now();
#ifdef __WIIU__
    WiiUPerf::g_pred_seq = static_cast<u32>(job.slot->seq);
    WiiUPerf::g_pred_since_ms = static_cast<u32>(OSTicksToMilliseconds(OSGetSystemTime()));
    WiiUPerf::g_pred_stage = 1;
#endif
    RunPredJob(job);
#ifdef __WIIU__
    WiiUPerf::g_pred_stage = 0;
#endif
    if (GpuThread::g_pred_stall_us) { // predstall (test): a forced long job, no yield
        const auto until = std::chrono::steady_clock::now() +
                           std::chrono::microseconds(GpuThread::g_pred_stall_us);
        while (std::chrono::steady_clock::now() < until) {
        }
    }
    const u64 job_ns = NsSince(t0);
    pw.busy_ns += job_ns;
    if (job_ns > pw.max_ns.load(std::memory_order_relaxed))
        pw.max_ns.store(job_ns, std::memory_order_relaxed);
    pw.jobs_done++;
}

void PredWorkerLoop() {
    std::unique_lock lock{pw.m};
    for (;;) {
        pw.job_cv.wait(lock, [] { return !pw.jobs.empty() || pw.quit; });
        if (pw.jobs.empty())
            return;
        PredJob job = std::move(pw.jobs.front());
        pw.jobs.pop_front();
        lock.unlock();
        RunTimedJob(job);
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

void RunChecks() {
    for (auto& c : checks) {
        IrqPredictor again = c.start;
        Predict(again, c.command);
        pw.checked++;
        const bool list = again.hash_list != c.hash_list, data = again.hash_data != c.hash_data;
        if (list || data)
            LogRace("the drain", c.seq, c.command, list, data);
    }
    checks.clear();
}

// ---- submit ----

/// predasync=2: the emulation thread predicts the interrupts (lean walk); -1 with predasync=1
struct LeanWalk {
    int predicted = -1;
    bool resync = false;
    u64 hash_list = 0, hash_data = 0;
};

LeanWalk WalkLean(const Command& command) {
    LeanWalk walk;
    if (!GpuThread::g_pred_lean)
        return walk;
    if (GpuThread::g_pred_emu_marks)
        MarkGpuWrites(command); // predmark=1: CPU reads never wait for the worker
    walk.resync = irq_predictor.IsStale();
    irq_predictor.lean = true;
    irq_predictor.hashing = GpuThread::g_pred_check;
    irq_predictor.hash_list = irq_predictor.hash_data = 0;
    walk.predicted = Predict(irq_predictor, command) ? 1 : 0;
    walk.hash_list = irq_predictor.hash_list;
    walk.hash_data = irq_predictor.hash_data;
    return walk;
}

/// predasync: queues the item at once, its slot filled by the worker
void QueueWithSlot(const Command& command, bool stale, GpuDiag::ExecMeas& meas) {
    const bool submit = command.id == CommandId::SubmitCmdList;
    auto process = bound.kernel->GetCurrentProcess();
    auto slot = std::make_shared<GpuThread::PredSlot>();
    const LeanWalk walk = WalkLean(command);
    u64 list_hash = 0;
    if (GpuThread::g_pred_check && submit && !GpuThread::g_pred_lean)
        list_hash = HashGuest(ListPointer(command), command.submit_gpu_cmdlist.size);
    meas.Lap(0);
    const u64 seq = GpuThread::PushSlot(
        [command, process, slot] {
            if (slot->predicted && command.id == CommandId::SubmitCmdList) {
                Preload(slot->addr, std::move(slot->words), std::move(slot->subs));
                slot->subs.clear();
            }
            bound.execute(command, *process);
        },
        slot, submit, walk.predicted);
    pw.pending.push_back(slot);
    {
        std::scoped_lock lock{pw.m};
        pw.jobs.push_back({command, std::move(slot), stale || walk.resync, list_hash,
                           GpuThread::g_pred_lean && GpuThread::g_pred_check, walk.hash_list,
                           walk.hash_data});
    }
    pw.job_cv.notify_one();
    if (!GpuThread::g_pred_first_pending)
        GpuThread::g_pred_first_pending = seq;
    meas.Lap(1);
}

/// predasync: true when queued (false: the worker could not be started, synchronous from here on)
bool SubmitAsync(const Command& command, GpuDiag::ExecMeas& meas) {
    const bool stale = std::exchange(pred_stale, false) && !GpuThread::g_pred_lean;
    if (stale) {
        // As the synchronous predictor's resync: wait for the GPU thread here (acks)
        GpuThread::PredDrainIfPending(GpuThread::DrainStale);
        GpuThread::WaitIdle();
    }
    StartPredWorker();
    if (GpuThread::g_pred_async) {
        QueueWithSlot(command, stale, meas);
        return true;
    }
    if (stale)
        irq_predictor.MarkStale();
    return false;
}

/// predasyncchk (synchronous predictions): walk dry now, again at the next drain point
void CheckAtSubmit(const Command& command, GpuDiag::ExecMeas& meas) {
    if (std::exchange(pred_stale, false))
        GpuThread::PredDrainIfPending(GpuThread::DrainStale);
    IrqPredictor start = irq_predictor.DryCopy(*bound.pica); // (resyncs it first if stale)
    IrqPredictor now = start;
    Predict(now, command);
    const u64 seq = GpuThread::NextSeq();
    checks.push_back({command, std::move(start), now.hash_list, now.hash_data, seq});
    if (!GpuThread::g_pred_first_pending)
        GpuThread::g_pred_first_pending = seq;
    meas.Restart();
}

void SubmitSync(const Command& command, GpuDiag::ExecMeas& meas) {
    const bool is_list = command.id == CommandId::SubmitCmdList;
    // listfold (N3): a predicted list gets its write-map marks during the predictor's walk
    const bool fold = g_list_fold && is_list && GpuThread::Predicting();
    if (fold)
        GpuWriteMap::MarkTargets(); // the walk marks only targets the list sets
    if (!fold)
        MarkGpuWrites(command);
    meas.Lap(0);
    // DMA copies through the process that queued it
    auto process = bound.kernel->GetCurrentProcess();
    const bool predicted = GpuThread::Predicting() && Predict(irq_predictor, command);
    if (fold && !predicted)
        MarkGpuWrites(command); // the walk failed: the full scan, as before
    meas.Lap(1);
    meas.ListDone();
    if (predicted && is_list) {
        // The GPU thread may run this after the game has rewritten the list
        GpuThread::Push(
            [command, process, words = std::move(irq_predictor.first_list),
             subs = std::move(irq_predictor.sub_lists), addr = irq_predictor.first_addr]() mutable {
                GpuDiag::ListChanged(*bound.memory, addr, words);
                Preload(addr, std::move(words), std::move(subs));
                bound.execute(command, *process);
            },
            false, false, true);
    } else {
        GpuThread::Push([command, process] { bound.execute(command, *process); }, false,
                        !predicted, is_list);
    }
    meas.Lap(2);
}

} // namespace

void Bind(Binding binding) {
    bound = std::move(binding);
}

void Submit(const Command& command) {
    GpuDiag::ExecMeas meas(command, *bound.memory, bound.to_physical);
    if (GpuThread::g_pred_async && SubmitAsync(command, meas))
        return;
    if (GpuThread::g_pred_check)
        CheckAtSubmit(command, meas);
    SubmitSync(command, meas);
}

void DirectRegWrite(u32 offset, u32 data, bool lcd) {
    // Direct writes to the fill/transfer engines or the PICA registers (command lists) can
    // start GPU writes the write map can't see: stop trusting it
    if (!lcd && ((offset >= 0x10 && offset < 0x30) || (offset >= 0xC00 && offset < 0xC40) ||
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
                GpuWriteMap::MarkTarget(id, data << 3);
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
    MarkStale();
}

void MarkStale() {
    pred_stale = true; // (predasync=1: the worker resyncs at the next command)
    if (!GpuThread::g_pred_async || GpuThread::g_pred_lean)
        irq_predictor.MarkStale(); // (=2: the worker follows when this one resyncs)
}

void Stop() {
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

void LogStats() {
    if (!GpuThread::g_pred_async && !GpuThread::g_pred_check)
        return;
    static const char* const why[] = {"deliver", "idle", "fence", "read", "write", "stale", "other"};
    std::string text;
    for (u32 w = 0; w < GpuThread::DrainWhyCount; w++)
        if (pw.drains[w])
            text += fmt::format(" {}={}/{}w/{:.2f}ms", why[w], pw.drains[w], pw.drain_waits[w],
                                pw.drain_wait_ns[w] / 1e6);
    LOG_INFO(HW_GPU,
             "PREDASYNC per 300 vblanks: jobs={} worker busy={:.1f}ms max job={:.2f}ms failed={} "
             "bound={}; GPU slot waits={} ({:.2f}ms); drains (count/waited/wait):{}; race checks={} races={}; "
             "copy waits={}/{}w/{:.2f}ms; FCRAM waits={}; in-place waits={}",
             pw.jobs_done.exchange(0), pw.busy_ns.exchange(0) / 1e6, pw.max_ns.exchange(0) / 1e6,
             pw.failed.exchange(0), g_pred_bound_hits.load(),
             GpuThread::g_slot_waits.exchange(0), GpuThread::g_slot_wait_ns.exchange(0) / 1e6,
             text.empty() ? std::string(" none") : text, pw.checked.exchange(0), pw.races.load(),
             std::exchange(pw.copy_waits, 0), std::exchange(pw.copy_waited, 0), std::exchange(pw.copy_wait_ns, 0) / 1e6,
             GpuThread::g_fcram_waits.exchange(0), GpuThread::g_inplace_waits.exchange(0));
    for (u32 w = 0; w < GpuThread::DrainWhyCount; w++)
        pw.drains[w] = pw.drain_waits[w] = pw.drain_wait_ns[w] = 0;
}

} // namespace VideoCore::GspQueue

// ---- GpuThread's drain points for the worker (gpu_thread.h) ----

namespace VideoCore {

using GspQueue::pw;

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
                const u64 ns = GspQueue::NsSince(t0);
                pw.drain_waits[why]++;
                pw.drain_wait_ns[why] += ns;
                WiiUMeas::EmuWait(8, ns / 1000);
            }
        }
        for (auto& s : pw.pending)
            IntegrateSlot(*s);
        pw.pending.clear();
    }
    if (g_pred_check && !GspQueue::checks.empty()) {
        pw.drains[why]++;
        GspQueue::RunChecks();
    }
    g_pred_first_pending = 0;
}

void GpuThread::PredWaitCopied(u64 seq) {
    // the newest queued slot up to seq (not every item has one)
    const u64 last = IrqRules::NewestSlotUpTo(pw.pending, seq, [](const auto& s) { return s->seq; });
    if (!g_pred_async || !last)
        return;
    pw.copy_waits++;
    std::unique_lock lock{pw.m};
    if (pw.done_seq >= last)
        return;
    const auto t0 = std::chrono::steady_clock::now();
    {
        WiiUPerf::Scope scope{WiiUPerf::Sub::GpuWait};
        pw.done_cv.wait(lock, [last] { return pw.done_seq >= last; });
    }
    pw.copy_waited++;
    pw.copy_wait_ns += GspQueue::NsSince(t0);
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

} // namespace VideoCore
