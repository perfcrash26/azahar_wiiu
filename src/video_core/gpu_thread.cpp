#include <atomic>
// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>
#include "common/logging/log.h"
#include "common/wiiu_perf.h"
#include "video_core/gpu_thread.h"
#include "video_core/pica/pica_core.h"
#include "video_core/wiiu_meas.h"
#include <chrono>
#ifdef __WIIU__
#include <coreinit/thread.h>
#else
#include <pthread.h>
#endif

namespace VideoCore::GpuThread {
namespace {

struct Item {
    std::function<void()> work;
    bool swap;
    bool predicted; // its interrupts were posted by PostPredicted
    u64 seq; // 1, 2, ... in queue order
};

struct Pending {
    Service::GSP::InterruptId id;
    u64 delay;
    u64 seq; // the item that raised it
    u64 info = 0; // predictirq: commands << 32 | triangles
};

bool enabled = false;
std::uintptr_t gpu_thread_id = 0;
std::mutex mutex;
std::condition_variable work_ready; // GPU thread waits on it
std::condition_variable work_done;  // emulation thread waits on it
std::deque<Item> queue;
bool running = false; // the GPU thread is inside an item
u32 queued_swaps = 0;
u64 pushed = 0, synced = 0; // written by the emulation thread under the mutex
u64 completed = 0;          // seq of the last finished item (under the mutex)

// Emulation thread only. Interrupts go out at points that depend only on the emulation thread's
// own history, never on how far the GPU thread got, so runs stay deterministic. acked is the
// last item the emulation thread waited for: its interrupts and all earlier ones are in the
// mailbox, and they are delivered at the next RunLoop or idle.
u64 acked = 0;
u64 frame_marks[2] = {0, 0}; // pushed at the last two vblanks
bool predict = false;      // predictirq=1
u64 last_unpredicted = 0; // seq of the last item pushed without predictions

// GPU thread only
u64 current_seq = 0;
bool current_predicted = false;

// Predicted interrupts in queue order, for the GPU thread to check its own against
std::deque<Pending> verify;
u64 mismatches = 0;

std::mutex mailbox_mutex;
std::deque<Pending> mailbox; // in GPU execution order, so seq never decreases
std::atomic<bool> mailbox_full{false};
Service::GSP::InterruptHandler interrupt_target;

std::uintptr_t CurrentThread() {
#ifdef __WIIU__
    return reinterpret_cast<std::uintptr_t>(OSGetCurrentThread());
#else
    return (std::uintptr_t)pthread_self();
#endif
}

// Times one blocking wait of the emulation thread (meas=1)
struct WaitTimer {
    u32 site;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~WaitTimer() {
        WiiUMeas::EmuWait(site, std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() - start)
                                    .count());
    }
};

void Ack(u64 seq) {
    acked = std::max(acked, seq);
}

// Waits until item seq (and so everything queued before it) has run
void WaitFor(u64 seq, u32 site) {
    if (seq <= acked)
        return;
    {
        WiiUPerf::Scope scope{WiiUPerf::Sub::GpuWait};
        WaitTimer timer{site};
        std::unique_lock lock{mutex};
        work_done.wait(lock, [seq] { return completed >= seq; });
    }
    Ack(seq);
}

} // namespace

void Enable(bool on) {
    enabled = on;
    gpu_thread_id = CurrentThread();
    LOG_INFO(HW_GPU, "GPU thread {}", on ? "on" : "off");
}

bool Enabled() {
    return enabled;
}

bool OnGpuThread() {
    return CurrentThread() == gpu_thread_id;
}

void Push(std::function<void()> work, bool swap, bool unpredicted) {
    if (!enabled || OnGpuThread()) {
        work();
        return;
    }
    {
        std::scoped_lock lock{mutex};
        const u64 seq = ++pushed;
        if (unpredicted)
            last_unpredicted = seq;
        queue.push_back({std::move(work), swap, predict && !unpredicted, seq});
        queued_swaps += swap;
    }
    work_ready.notify_one();
}

void WaitIdle() {
    if (!enabled || OnGpuThread())
        return;
    u64 seq;
    {
        WiiUPerf::Scope scope{WiiUPerf::Sub::GpuWait};
        WaitTimer timer{3};
        std::unique_lock lock{mutex};
        work_done.wait(lock, [] { return queue.empty() && !running; });
        seq = pushed;
    }
    Ack(seq);
}

void RunSync(const std::function<void()>& work, u32 site) {
    if (!enabled || OnGpuThread()) {
        work();
        return;
    }
    std::atomic<bool> done{false}; // set on the GPU thread, which takes the mutex only afterwards
    u64 seq;
    {
        std::scoped_lock lock{mutex};
        seq = ++pushed;
        // Rasterizer flushes and register reads raise no interrupts
        queue.push_back({[&work, &done] {
                             work();
                             done = true;
                         },
                         false, predict, seq});
        synced++;
    }
    work_ready.notify_one();
    {
        WiiUPerf::Scope scope{WiiUPerf::Sub::GpuWait};
        WaitTimer timer{site};
        std::unique_lock lock{mutex};
        work_done.wait(lock, [&done] { return done.load(); });
    }
    Ack(seq); // FIFO: everything queued before it has run too
}

void ThrottleSwaps() {
    if (!enabled || OnGpuThread())
        return;
    WiiUPerf::Scope scope{WiiUPerf::Sub::GpuWait};
    std::unique_lock lock{mutex};
    if (queued_swaps < 2)
        return;
    WaitTimer timer{2};
    work_done.wait(lock, [] { return queued_swaps < 2; });
}

void FrameFence() {
    if (!enabled || OnGpuThread())
        return;
    if (predict) {
        // Only items without predictions need the GPU thread to have run them
        WaitFor(std::min(frame_marks[0], last_unpredicted), 1);
        Ack(frame_marks[0]);
    } else {
        WaitFor(frame_marks[0], 1);
    }
    frame_marks[0] = frame_marks[1];
    frame_marks[1] = pushed;
}

bool SyncForIdle() {
    if (!enabled)
        return false;
    if (pushed > acked) {
        if (predict) {
            WaitFor(last_unpredicted, 0);
            Ack(pushed);
        } else {
            WaitFor(pushed, 0);
        }
        DeliverInterrupts();
        return true;
    }
    return DeliverInterrupts();
}

bool Busy() {
    if (!enabled)
        return false;
    std::scoped_lock lock{mutex};
    return !queue.empty() || running;
}

void Serve(const std::atomic<bool>& stop) {
    u64 items = 0;
    for (;;) {
        Item item;
        {
            std::unique_lock lock{mutex};
            work_ready.wait(lock, [&stop] { return !queue.empty() || stop.load(); });
            if (queue.empty())
                break;
            item = std::move(queue.front());
            queue.pop_front();
            running = true;
        }
        current_seq = item.seq;
        current_predicted = item.predicted;
        item.work();
        items++;
        if (item.predicted) {
            // Predicted interrupts this item did not raise
            std::scoped_lock lock{mailbox_mutex};
            while (!verify.empty() && verify.front().seq <= item.seq) {
                if (mismatches++ < 20)
                    LOG_ERROR(HW_GPU, "predictirq MISMATCH item {}: predicted id {} delay {} not raised",
                              item.seq, static_cast<u32>(verify.front().id), verify.front().delay);
                verify.pop_front();
            }
        }
        {
            std::scoped_lock lock{mutex};
            running = false;
            queued_swaps -= item.swap;
            completed = item.seq;
        }
        work_done.notify_all();
    }
    std::scoped_lock lock{mutex};
    LOG_INFO(HW_GPU, "GPU thread done: {} items, {} queued, {} synchronous; predictirq {} ({} mismatches)",
             items, pushed, synced, predict ? "on" : "off", mismatches);
}

void Wake() {
    { std::scoped_lock lock{mutex}; }
    work_ready.notify_all();
}

void PostInterrupt(Service::GSP::InterruptId id, u64 delay_ns) {
    if (current_predicted) {
        const u64 actual_info = Pica::g_last_irq_counts;
        // Already posted by the emulation thread: check that it predicted this one
        std::scoped_lock lock{mailbox_mutex};
        const bool ok = !verify.empty() && verify.front().id == id &&
                        verify.front().delay == delay_ns && verify.front().seq == current_seq;
        if (!ok && mismatches++ < 20)
            LOG_ERROR(HW_GPU, "predictirq MISMATCH item {}: actual id {} delay {} (cmds {} tris {}), predicted {}",
                      current_seq, static_cast<u32>(id), delay_ns, actual_info >> 32, actual_info & 0xFFFFFFFF,
                      verify.empty() ? std::string("none")
                                     : fmt::format("id {} delay {} item {} (cmds {} tris {})", static_cast<u32>(verify.front().id),
                                                   verify.front().delay, verify.front().seq, verify.front().info >> 32, verify.front().info & 0xFFFFFFFF));
        if (!verify.empty() && verify.front().seq <= current_seq)
            verify.pop_front();
        return;
    }
    std::scoped_lock lock{mailbox_mutex};
    // Kept in seq order (predicted entries of later items may already be there)
    auto pos = mailbox.end();
    while (pos != mailbox.begin() && std::prev(pos)->seq > current_seq)
        --pos;
    mailbox.insert(pos, {id, delay_ns, current_seq});
    mailbox_full.store(true, std::memory_order_release);
}

void SetPredict(bool on) {
    predict = on;
    LOG_INFO(HW_GPU, "GPU interrupts {}", on ? "predicted on the emulation thread (predictirq)" : "from the GPU thread");
}

bool Predicting() {
    return enabled && predict;
}

void PostPredicted(Service::GSP::InterruptId id, u64 delay_ns, u64 info) {
    // Emulation thread, before the Push of the item that raises it (seq pushed + 1)
    std::scoped_lock lock{mailbox_mutex};
    const u64 seq = pushed + 1;
    mailbox.push_back({id, delay_ns, seq});
    verify.push_back({id, delay_ns, seq, info});
    mailbox_full.store(true, std::memory_order_release);
}

u64 MismatchCount() {
    std::scoped_lock lock{mailbox_mutex};
    return mismatches;
}

bool DeliverInterrupts() {
    if (!mailbox_full.load(std::memory_order_acquire))
        return false;
    std::vector<std::pair<Service::GSP::InterruptId, u64>> ready;
    {
        std::scoped_lock lock{mailbox_mutex};
        while (!mailbox.empty() && mailbox.front().seq <= acked) {
            ready.emplace_back(mailbox.front().id, mailbox.front().delay);
            mailbox.pop_front();
        }
        mailbox_full.store(!mailbox.empty(), std::memory_order_relaxed);
    }
    for (const auto& [id, delay] : ready)
        interrupt_target(id, delay);
    return !ready.empty();
}

void SetInterruptTarget(Service::GSP::InterruptHandler handler) {
    interrupt_target = std::move(handler);
}

} // namespace VideoCore::GpuThread
