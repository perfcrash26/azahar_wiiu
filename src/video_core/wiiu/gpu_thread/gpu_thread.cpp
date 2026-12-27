// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <atomic>
#include <sstream>
#include "common/archives.h"
#include "common/assert.h"
#include <array>
#include <bit>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <optional>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>
#include "common/logging/log.h"
#include "common/wiiu_perf.h"
#include "common/feature_keys.h"
#include "video_core/wiiu/irq/irq_predictor.h"
#include "video_core/wiiu/gpu_thread/idle_rules.h"
#include "video_core/wiiu/irq/irq_rules.h"
#include "video_core/wiiu/gpu_thread/overlay_rules.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"
#include "video_core/wiiu/gpu_thread/list_pool.h"
#include "core/wiiu/pagemarks/write_map.h"
#include "video_core/pica/pica_core.h"
#include "video_core/wiiu_meas.h"
#include <chrono>
#ifdef __WIIU__
#include <coreinit/thread.h>
#include <coreinit/core.h>
#else
#include <pthread.h>
#endif

namespace VideoCore::GpuThread {

// vtxguard: a range an item reads, copied before the CPU overwrote it. A list, newest first:
// the emulation thread may prepend to the running item's list while the GPU thread reads it
struct Copy {
    PAddr origin, start, end;
    std::unique_ptr<u8[]> data; // the bytes of [start, end)
    Copy* next;
};

bool g_pred_async = false;
bool g_pred_check = false;
std::atomic<u64> g_slot_wait_ns{0}, g_slot_waits{0};

namespace {

struct Item {
    std::function<void()> work;
    bool swap;
    bool predicted; // its interrupts were posted by PostPredicted
    u64 seq; // 1, 2, ... in queue order
    Copy* copies = nullptr; // vtxguard (added under the mutex until it runs; freed after it)
    u32 draws = 0;          // vtxguard: draws the predictor counted in it (checked when it ran)
    bool decodable = false; // D6: a command-list item (run on the decode thread)
    std::shared_ptr<PredSlot> slot; // predasync: filled by the predictor worker before it runs
};

// vtxguard, emulation thread: the ranges of the items the GPU thread hasn't finished
std::deque<std::pair<u64, std::vector<ReadRange>>> read_ranges;
u32 next_item_draws = 0; // emulation thread: the predictor's count for the next Push
Copy* next_item_copies = nullptr; // emulation thread: CopyAtQueue's copies for the next Push

// predasync: the GPU thread (and nobody else) waits here for a slot the worker fills
std::mutex slot_mutex;
std::condition_variable slot_cv;

// The running item: its copies (prepended by the emulation thread under draw_lock) and how
// many of its draws have begun and finished. draw_lock orders "draw k not begun yet, copy its
// ranges" on the emulation thread against "draw k begins" on the GPU thread.
std::atomic<Copy*> running_copies{nullptr};
std::atomic<u64> running_seq{0};
std::atomic<u32> draws_begun{0}, draws_done{0};
std::mutex draw_lock;
u64 draw_mismatches = 0;

struct Pending {
    Service::GSP::InterruptId id;
    u64 delay;
    u64 seq; // the item that raised it
    u64 info = 0; // predictirq: commands << 32 | triangles
};

bool enabled = false;
std::uintptr_t gpu_thread_id = 0;
std::array<std::atomic<std::uintptr_t>, 4> readers{}; // AddReader
std::atomic<u32> reader_count{0};
std::mutex mutex;
std::condition_variable work_ready; // GPU thread waits on it
std::condition_variable work_done;  // emulation thread waits on it
std::deque<Item> queue;
bool running = false; // the GPU thread is inside an item
u32 queued_swaps = 0;
u64 pushed = 0, synced = 0; // written by the emulation thread under the mutex
u64 completed = 0;          // seq of the last finished item (under the mutex)
std::atomic<u64> completed_pub{0}; // the same, for Completed() without the mutex

// Emulation thread only. Interrupts go out at points that depend only on the emulation thread's
// own history, never on how far the GPU thread got, so runs stay deterministic. acked is the
// last item the emulation thread waited for: its interrupts and all earlier ones are in the
// mailbox, and they are delivered at the next RunLoop or idle.
u64 acked = 0;
u64 frame_marks[2] = {0, 0}; // pushed at the last two vblanks
bool predict = false;      // predictirq=1
u64 last_unpredicted = 0; // seq of the last item pushed without predictions
bool idle_poll = false; // PollWhenIdle (under mutex)

// GPU thread only
u64 current_seq = 0;
bool current_predicted = false;
// D6, decode thread only: the item it is decoding (PostInterrupt tags with it on that thread)
u64 decode_seq = 0;
bool decode_predicted = false;

// Predicted interrupts in queue order, for the GPU thread to check its own against. D6: [1]
// holds P3D (raised by the decode thread, checked there), [0] the rest (draw thread)
std::deque<Pending> verify[2];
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

bool d6_batch = true; // d6batch: D6 consumer reads the ring in batches
} // namespace

void ApplyKeys(const Common::FeatureKeys& k, bool on) {
    Enable(on);
    g_d6 = on && k.On("d6", false); // B3: PICA decode on core 0
    d6_batch = k.On("d6batch", true);
    // predictirq=1: interrupts predicted on the emulation thread (no wait for the GPU thread)
    SetPredict(on && (k.On("predictirq", true)));
    // vtxguard=1 (with predictirq): queued draws read their vertex data as it was when queued
    // (Memory::GuardGpuRead). In-place arrays stay on except on pages the CPU writes
    g_guard_on = Predicting() && k.On("vtxguard", true);
    g_guard_time = g_guard_on && k.On("guardtime", false);
    // predasync=1 (bet G): predictions and write-map marks on a core-0 worker (not with D6)
    g_pred_async = Predicting() && !g_d6 && k.On("predasync", true);
    g_pred_check = Predicting() && !g_d6 && k.On("predasyncchk", false);
    // predasync=2: the interrupt walk stays on the emulation thread (lean: no copy, guard, marks)
    g_pred_lean = g_pred_async && k.Num("predasync", 2) == 2;
    g_pred_emu_marks = g_pred_lean && k.On("predmark", true);
    g_pred_prio = std::clamp(std::atoi(k.Get("predprio", "16").c_str()), 0, 31);
    // predstall=<us> (test): the worker spins this long after each job (a forced long job: does the
    // DSP worker on the same core still get its frames done?)
    g_pred_stall_us = static_cast<u32>(std::max(0, std::atoi(k.Get("predstall", "0").c_str())));
    g_gpu_stall_us = static_cast<u32>(std::max(0, std::atoi(k.Get("gpustall", "0").c_str())));
    g_fcram_wait = k.On("fcramwait", true);
    g_copy_src_wait = k.On("copysrcwait", true);
    g_overlay_range = k.On("ovlrange", true);
    g_overlay_helpers = k.On("ovlhelpers", true);
    g_inplace_wait = g_guard_on && k.On("inplacewait", true);
    g_pred_copy_wait = k.On("predcopywait", true);
    if (g_pred_async || g_pred_check)
        LOG_INFO(HW_GPU, "predasync {} (race check {})", g_pred_lean ? "2 (lean)" : g_pred_async ? "1" : "off",
                 g_pred_check ? "on" : "off");
    g_swap_depth = static_cast<u32>(std::clamp(std::atoi(k.Get("swapdepth", "2").c_str()), 1, 4));
    LOG_INFO(HW_GPU, "vtxguard {}", g_guard_on ? "on" : "off");
    VideoCore::g_pred_zero = k.On("predzero", true);
    VideoCore::g_pred_split = k.On("predsplit", false);
    VideoCore::g_list_fold = k.On("listfold", false); // N3 (pa29): write-map marks in the predictor walk
    // p133: MK7 +3.2% (play), +2.2% (steady), NSMB2 +0.4%; hashes unchanged
    VideoCore::ListPool::g_on = k.On("predpool", true);
    VideoCore::GpuWriteMap::clear_after_sync = k.On("flushclear", false); // Pokemon A/B
    VideoCore::GpuWriteMap::inv_log = k.On("invlog", false);
    // exp5: byte spans per FCRAM page. Console A/B: SM3DL 28.5 -> 31.5 fps, ALBW NSMB2 MK7 Pokemon OoT3D
    // +-1 %, all hashes equal; markexact=0 turns it off
    VideoCore::GpuWriteMap::exact = k.On("markexact", true);
    VideoCore::GpuWriteMap::mark_watch = static_cast<PAddr>(std::strtoul(k.Get("markwatch", "0").c_str(), nullptr, 16));
    // exp5: CPU reads of VRAM wait once per page, not once per read. Console A/B: ALBW 17.3/15.8 -> 32.2/32.4
    // fps, NSMB2 MK7 Pokemon SM3DL OoT3D +-1 %, all hashes equal; vrammap=0 turns it off
    if (k.On("vrammap", true))
        VideoCore::GpuWriteMap::EnableVramMap();
    VideoCore::GpuWriteMap::async_inv = k.On("asyncinv", true); // pa24-26: Pokemon +25%, MK7/NSMB2 +-0.3%, exact; Cemu 12/12 race-free
    // exp7 borderfix: asyncinv invalidates only the gap between markexact's spans on the end pages, not
    // the whole pages (Pokemon USUM: whole pages dropped unflushed rows of the screen buffers beside the
    // CPU write: black / shaking edge columns). Off by default until the console A/B
    VideoCore::GpuWriteMap::inv_exact = k.On("invexact", false);
}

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

void Push(std::function<void()> work, bool swap, bool unpredicted, bool decodable) {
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
        queue.back().draws = next_item_draws;
        queue.back().copies = next_item_copies;
        queue.back().decodable = decodable;
        next_item_draws = 0;
        next_item_copies = nullptr;
        queued_swaps += swap;
    }
    work_ready.notify_one();
}

u64 PushSlot(std::function<void()> work, std::shared_ptr<PredSlot> slot, bool decodable,
             int predicted) {
    u64 seq;
    {
        std::scoped_lock lock{mutex};
        seq = ++pushed;
        slot->seq = seq;
        slot->decides = predicted < 0;
        if (predicted == 0)
            last_unpredicted = seq;
        // predicted and draws come from the slot when the GPU thread takes the item;
        // last_unpredicted is set at the drain (IntegrateSlot) if the prediction failed
        queue.push_back({std::move(work), false, predict && predicted > 0, seq});
        queue.back().copies = next_item_copies;
        queue.back().decodable = decodable;
        queue.back().slot = std::move(slot);
        next_item_draws = 0;
        next_item_copies = nullptr;
    }
    work_ready.notify_one();
    return seq;
}

void SlotFilled(PredSlot& slot) {
    {
        std::scoped_lock lock{slot_mutex};
        slot.ready.store(true, std::memory_order_release);
    }
    slot_cv.notify_all();
}

void WaitItemsBefore(u64 seq) {
    std::unique_lock lock{mutex};
    work_done.wait(lock, [seq] { return completed + 1 >= seq; });
}

void IntegrateSlot(PredSlot& slot) {
    // As the synchronous predictor's WaitIdle before a resync did (pushed was seq - 1 then)
    if (slot.decides) {
        if (slot.resynced)
            Ack(slot.seq - 1);
        if (!slot.predicted)
            last_unpredicted = std::max(last_unpredicted, slot.seq);
    }
    if (!slot.ranges.empty()) {
        if (slot.seq > Completed()) {
            for (const auto& r : slot.ranges) {
                AddReadRange(slot.seq, r.draw, r.origin, r.start, r.size);
                read_ranges.back().second.back().copied = r.copied;
            }
        }
        slot.ranges.clear();
    }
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

void LogD6Ring(); // (defined with the D6 ring below)

void ThrottleSwaps() {
    if (!enabled || OnGpuThread())
        return;
    WiiUPerf::Scope scope{WiiUPerf::Sub::GpuWait};
    std::unique_lock lock{mutex};
    if (queued_swaps < g_swap_depth)
        return;
    WaitTimer timer{2};
    const auto t0 = std::chrono::steady_clock::now();
    work_done.wait(lock, [] { return queued_swaps < g_swap_depth; });
    g_throttle_ns += static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    g_throttles++;
    static auto last = std::chrono::steady_clock::now();
    if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(5)) {
        LOG_INFO(HW_GPU, "C2SYNC per 5 s: GPU thread idle {} ms; emulation throttled {} times, {} ms (swapdepth {})",
                 g_gpu_idle_ns / 1000000, g_throttles, g_throttle_ns / 1000000, g_swap_depth);
        if (g_d6)
            LogD6Ring();
        g_gpu_idle_ns = g_throttle_ns = g_throttles = 0;
        last = now;
    }
}

void FrameFence() {
    if (!enabled || OnGpuThread())
        return;
    // predasync: a command queued up to frame_marks[0] may still be predicted (or failed)
    if (g_pred_lean)
        PredReap(); // (no emulated effect: only the vtxguard read ranges)
    else if (g_pred_first_pending && g_pred_first_pending <= frame_marks[0])
        PredDrain(DrainFence);
    if (predict) {
        // Only items without predictions need the GPU thread to have run them
        WaitFor(std::min(frame_marks[0], last_unpredicted), 1);
        Ack(frame_marks[0]);
    } else {
        WaitFor(frame_marks[0], 1);
    }
    frame_marks[0] = frame_marks[1];
    frame_marks[1] = pushed;
    static u32 vblanks = 0;
    ++vblanks;
    if (g_guard_on && vblanks % 300 == 0) {
        const auto& g = g_guard;
        LOG_INFO(HW_GPU,
                 "VTXGUARD per frame: draws={:.1f} ranges={:.1f} pages marked={:.1f} reads={:.1f} "
                 "writes={:.1f} unmarks={:.1f} ranges reused={:.1f} index spans reused={:.1f} marking={:.3f} ms",
                 g.draws / 300.0, g.ranges / 300.0, g.pages_marked / 300.0, g.reads / 300.0,
                 g.writes / 300.0, g.unmarks / 300.0, g.range_hits / 300.0, g.span_hits / 300.0,
                 g.mark_ns / 300e6);
        LOG_INFO(HW_GPU,
                 "VTXGUARD copies per frame: at queue={:.2f} ({:.0f} B) at write={:.2f} ({:.0f} B); "
                 "waits item={:.2f} draw={:.2f} ({:.3f} ms)",
                 g.queue_copies / 300.0, g.queue_bytes / 300.0, g.copies / 300.0, g.copy_bytes / 300.0,
                 g.waits / 300.0, g.draw_waits / 300.0, g.wait_us / 300000.0);
        if (g_guard_time) {
            const auto& w = g.write_after;
            LOG_INFO(HW_GPU,
                     "GUARDTIME writes to guarded pages per 300 frames by time since marked: <100us={} "
                     "<250={} <500={} <1ms={} <2ms={} <4ms={} <8ms={} more={}",
                     w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
        g_guard = {};
    }
}

bool SyncForIdle() {
    if (!enabled)
        return false;
    if (!g_pred_lean)
        PredDrainIfPending(DrainIdle); // acks everything queued: every prediction must be in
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

namespace {
// predasync, GPU thread: wait until the worker has filled the item's slot, then take its
// prediction results (the emulation thread no longer touches the item: it was popped)
void TakeSlot(Item& item) {
    PredSlot& s = *item.slot;
    if (!s.ready.load(std::memory_order_acquire)) {
        const auto t0 = std::chrono::steady_clock::now();
        {
            std::optional<WiiUPerf::Scope> idle_scope; // gpusplit (gd2 D14)
            if (WiiUPerf::g_gpu_split) [[unlikely]]
                idle_scope.emplace(WiiUPerf::Sub::GpuIdle);
            std::unique_lock lock{slot_mutex};
            slot_cv.wait(lock, [&s] { return s.ready.load(std::memory_order_acquire); });
        }
        g_slot_wait_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::steady_clock::now() - t0)
                                               .count());
        g_slot_waits++;
    }
    if (s.decides)
        item.predicted = predict && s.predicted;
    item.draws = s.draws;
    if (Copy* extra = std::exchange(s.copies, nullptr)) {
        // after any CopyBeforeWrite copies: those are newer (as with CopyAtQueue's at Push)
        Copy** tail = &item.copies;
        while (*tail)
            tail = &(*tail)->next;
        *tail = extra;
    }
}

// An item starts on the draw (GPU) thread: vtxguard's running-item state
void ItemBegin(Item& item) {
    current_seq = item.seq;
    current_predicted = item.predicted;
    if (g_guard_on) {
        std::scoped_lock lock{draw_lock};
        draws_begun.store(0, std::memory_order_relaxed);
        draws_done.store(0, std::memory_order_relaxed);
        running_copies.store(item.copies, std::memory_order_relaxed);
        running_seq.store(item.seq, std::memory_order_relaxed);
        if (item.copies)
            g_overlay_live.store(true, std::memory_order_relaxed);
    }
}

// Predicted interrupts of items up to seq that were never raised (list `which`)
void CheckUnraised(u64 seq, u32 which) {
    std::scoped_lock lock{mailbox_mutex};
    auto& v = verify[which];
    while (!v.empty() && v.front().seq <= seq) {
        if (mismatches++ < 20)
            LOG_ERROR(HW_GPU, "predictirq MISMATCH item {}: predicted id {} delay {} not raised", seq,
                      static_cast<u32>(v.front().id), v.front().delay);
        v.pop_front();
    }
}

// An item ends on the draw thread: vtxguard copies freed, unraised predictions, completion
void ItemEnd(Item& item) {
    if (g_guard_on) {
        Copy* list;
        {
            std::scoped_lock lock{draw_lock};
            list = running_copies.exchange(nullptr, std::memory_order_relaxed);
            running_seq.store(0, std::memory_order_relaxed);
            g_overlay_live.store(false, std::memory_order_relaxed);
        }
        if (item.predicted && draws_begun.load(std::memory_order_relaxed) != item.draws &&
            draw_mismatches++ < 10)
            LOG_ERROR(HW_GPU, "vtxguard: item {} ran {} draws, predictor counted {}", item.seq,
                      draws_begun.load(std::memory_order_relaxed), item.draws);
        while (list) {
            Copy* next = list->next;
            delete list;
            list = next;
        }
    }
    if (item.predicted) {
        CheckUnraised(item.seq, 0);
        if (!g_d6)
            CheckUnraised(item.seq, 1);
    }
    {
        std::scoped_lock lock{mutex};
        running = false;
        queued_swaps -= item.swap;
        completed = item.seq;
        completed_pub.store(item.seq, std::memory_order_release);
    }
    work_done.notify_all();
}

// ---- D6: decode thread -> draw thread packets (single producer, single consumer) ----
enum PacketKind : u32 { PItemBegin = 1, PItemEnd, PRunItem, PRegs, PSpecial, PBatch, PDraw, PUniforms, PLut };
constexpr u32 RingWords = 1u << 20; // 4 MB
std::unique_ptr<u32[]> ring;
std::atomic<u32> ring_head{0}; // words written (producer)
std::atomic<u32> ring_tail{0}; // words read (consumer)
std::mutex ring_mutex;
std::condition_variable ring_data, ring_space;
std::atomic<bool> consumer_waiting{false}, producer_waiting{false};
std::atomic<bool> decode_finished{false};
std::atomic<std::uintptr_t> decode_thread_id{0};
Pica::PicaCore* d6_decode_core = nullptr;
Pica::PicaCore* d6_draw_core = nullptr;
const std::atomic<bool>* d6_stop = nullptr;
u64 d6_packets = 0, d6_words = 0, d6_full_waits = 0;
std::atomic<u64> d6_full_ns{0}, d6_empty_ns{0}, d6_empty_waits{0}; // pa11: time each side waits on the ring
} // namespace
void LogD6Ring() {
    LOG_INFO(HW_GPU, "D6RING per 5 s: draw side waited for packets {} times, {} ms; decoder waited for "
             "space {} ms; {} packets",
             d6_empty_waits.load(), d6_empty_ns / 1000000, d6_full_ns / 1000000, d6_packets);
    d6_empty_ns = 0, d6_full_ns = 0, d6_empty_waits = 0;
}
namespace {

// Producer: room for n words (blocks while the draw thread is that far behind)
u32* d6_out = nullptr;
u32 d6_out_n = 0;
u32 d6_staging[0x300 * 2 + 16];
void Publish(const u32* words, u32 n) {
    u32 head = ring_head.load(std::memory_order_relaxed);
    if (head - ring_tail.load(std::memory_order_acquire) + n > RingWords) {
        d6_full_waits++;
        const auto w0 = std::chrono::steady_clock::now();
        std::unique_lock lock{ring_mutex};
        producer_waiting.store(true, std::memory_order_seq_cst);
        ring_space.wait(lock, [&] {
            return head - ring_tail.load(std::memory_order_acquire) + n <= RingWords;
        });
        producer_waiting.store(false, std::memory_order_relaxed);
        d6_full_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now() - w0)
                                           .count());
    }
    for (u32 i = 0; i < n; i++)
        ring[(head + i) & (RingWords - 1)] = words[i];
    ring_head.store(head + n, std::memory_order_release);
    d6_packets++;
    d6_words += n;
    if (consumer_waiting.load(std::memory_order_seq_cst)) {
        std::scoped_lock lock{ring_mutex};
        ring_data.notify_one();
    }
}
void Emit1(u32 kind, u64 seq) {
    const u32 w[3] = {kind | (2u << 8), static_cast<u32>(seq), static_cast<u32>(seq >> 32)};
    Publish(w, 3);
}
// The register words changed since the last packet (the decode instance's dirty bits), plus
// register also (or ~0)
void EmitDirty(Pica::PicaCore& p, u32 also) {
    u32 n = 1;
    bool also_sent = also == ~0u;
    const auto& words = p.regs.internal.reg_array;
    for (u32 q = 0; q < p.dirty_regs.qwords.size(); q++) {
        for (u64 bits = p.dirty_regs.qwords[q]; bits; bits &= bits - 1) {
            const u32 id = q * 64 + static_cast<u32>(std::countr_zero(bits));
            if (id >= Pica::RegsInternal::NUM_REGS)
                continue;
            d6_staging[n++] = id;
            d6_staging[n++] = words[id];
            also_sent |= id == also;
        }
    }
    if (!also_sent) {
        d6_staging[n++] = also;
        d6_staging[n++] = words[also];
    }
    p.dirty_regs.Reset();
    if (n > 1) {
        d6_staging[0] = PRegs | ((n - 1) << 8);
        Publish(d6_staging, n);
    }
    // Stage 2 effects: changed float uniforms (VS, GS written, GS mirrored) and lighting LUTs
    static std::vector<u32> u;
    u.assign(1, 0);
    const auto add_uniforms = [&](u32 which, std::array<u64, 2>& bits, const auto& f) {
        for (u32 q = 0; q < 2; q++) {
            for (u64 b = bits[q]; b; b &= b - 1) {
                const u32 index = q * 64 + static_cast<u32>(std::countr_zero(b));
                if (index >= f.size())
                    continue;
                u32 v[4];
                static_assert(sizeof(f[index]) == sizeof(v));
                std::memcpy(v, &f[index], sizeof(v));
                u.push_back(which << 16 | index);
                u.insert(u.end(), v, v + 4);
            }
            bits[q] = 0;
        }
    };
    add_uniforms(0, p.vs_setup.f_dirty, p.vs_setup.uniforms.f);
    add_uniforms(1, p.gs_setup.f_dirty, p.gs_setup.uniforms.f);
    add_uniforms(2, p.d6_gs_mirror, p.gs_setup.uniforms.f);
    if (u.size() > 1) {
        u[0] = PUniforms | (static_cast<u32>(u.size() - 1) << 8);
        Publish(u.data(), static_cast<u32>(u.size()));
    }
    for (u32 bits = p.lighting.lut_dirty; bits; bits &= bits - 1) {
        const u32 table = static_cast<u32>(std::countr_zero(bits));
        if (table >= p.lighting.luts.size())
            continue;
        const auto& lut = p.lighting.luts[table];
        u.assign(2 + lut.size(), 0);
        u[0] = PLut | (static_cast<u32>(lut.size() + 1) << 8);
        u[1] = table;
        for (u32 i = 0; i < lut.size(); i++)
            u[2 + i] = lut[i].raw;
        Publish(u.data(), static_cast<u32>(u.size()));
    }
    p.lighting.lut_dirty = 0;
}

// Consumer (draw thread). Words are read in batches (pa11: one acquire + release + seq_cst check per
// word cost ~28% of core 2): the head is loaded and the tail published once per batch (d6batch=0: per word)
u32 rd_pos = 0, rd_end = 0;
constexpr u32 ReadBatch = 4096;

bool Refill() {
    ring_tail.store(rd_pos, std::memory_order_release);
    if (producer_waiting.load(std::memory_order_seq_cst)) {
        std::scoped_lock lock{ring_mutex};
        ring_space.notify_one();
    }
    u32 head = ring_head.load(std::memory_order_acquire);
    if (head == rd_pos) {
        const auto w0 = std::chrono::steady_clock::now();
        {
            std::unique_lock lock{ring_mutex};
            consumer_waiting.store(true, std::memory_order_seq_cst);
            ring_data.wait(lock, [&] {
                return ring_head.load(std::memory_order_acquire) != rd_pos ||
                       decode_finished.load(std::memory_order_acquire);
            });
            consumer_waiting.store(false, std::memory_order_relaxed);
        }
        d6_empty_waits++;
        d6_empty_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() - w0)
                                            .count());
        head = ring_head.load(std::memory_order_acquire);
        if (head == rd_pos)
            return false;
    }
    const u32 limit = d6_batch ? ReadBatch : 1;
    rd_end = head - rd_pos > limit ? rd_pos + limit : head;
    return true;
}

// The next word; false once the decode thread is done and all is read
bool Read(u32& w) {
    if (rd_pos == rd_end) [[unlikely]] {
        if (!Refill())
            return false;
    }
    w = ring[rd_pos++ & (RingWords - 1)];
    return true;
}

bool HaveSeq(u64 seq) {
    return !queue.empty() && seq >= queue.front().seq && seq - queue.front().seq < queue.size();
}

// The decode thread (core 0): walks the queue without popping (the draw thread pops at the
// item's marker), runs command-list items here, and sends a marker for every item
int DecodeMain(int, const char**) {
    decode_thread_id.store(CurrentThread(), std::memory_order_release);
    u64 next = 1;
    for (;;) {
        std::function<void()> work;
        bool decodable = false;
        bool predicted = false;
        {
            std::unique_lock lock{mutex};
            work_ready.wait(lock, [&] { return HaveSeq(next) || (d6_stop && d6_stop->load()); });
            if (!HaveSeq(next))
                break;
            Item& item = queue[next - queue.front().seq];
            decodable = item.decodable;
            predicted = item.predicted;
            if (decodable)
                work = std::move(item.work);
        }
        if (decodable) {
            Emit1(PItemBegin, next);
            decode_seq = next;
            decode_predicted = predicted;
            work();
            EmitDirty(*d6_decode_core, ~0u); // the draw side in step at the item's end
            if (predicted)
                CheckUnraised(next, 1);
            Emit1(PItemEnd, next);
        } else {
            Emit1(PRunItem, next);
        }
        next++;
    }
    decode_finished.store(true, std::memory_order_release);
    {
        std::scoped_lock lock{ring_mutex};
        ring_data.notify_all();
    }
    return 0;
}

#ifdef __WIIU__
OSThread decode_thread;
alignas(16) u8 decode_stack[256 * 1024];
#endif

// The draw thread's loop (Serve with D6 on)
// D6 item packets: the queued item begins (and runs, PRunItem) or ends
void D6ItemPacket(u32 kind, Item& current, bool& in_item, u64& items) {
    switch (kind) {
    case PItemBegin:
    case PRunItem: {
        u32 lo, hi;
        Read(lo);
        Read(hi);
        const u64 seq = lo | (static_cast<u64>(hi) << 32);
        {
            std::scoped_lock lock{mutex};
            ASSERT_MSG(!queue.empty() && queue.front().seq == seq, "D6: item {} out of order", seq);
            current = std::move(queue.front());
            queue.pop_front();
            running = true;
        }
        ItemBegin(current);
        if (kind == PRunItem) {
            current.work();
            ItemEnd(current);
            items++;
        } else {
            in_item = true;
        }
        break;
    }
    case PItemEnd: {
        u32 lo, hi;
        Read(lo);
        Read(hi);
        ItemEnd(current);
        in_item = false;
        items++;
        break;
    }
    }
}

// D6 data packets: register words, special writes, draws, uniforms and LUTs for the draw thread's
// PicaCore
void D6DataPacket(u32 w, std::vector<u32>& batch) {
    const u32 kind = w & 0xff, n = w >> 8;
    switch (kind) {
    case PRegs:
        for (u32 i = 0; i < n; i += 2) {
            u32 id, value;
            Read(id);
            Read(value);
            d6_draw_core->D6ApplyReg(id, value);
        }
        break;
    case PSpecial: {
        u32 id, value;
        Read(id);
        Read(value);
        d6_draw_core->D6RunSpecial(id, value);
        break;
    }
    case PBatch: {
        u32 id;
        Read(id);
        batch.resize(n - 1);
        for (u32 i = 0; i + 1 < n; i++)
            Read(batch[i]);
        d6_draw_core->D6RunSpecialBatch(id, batch.data(), n - 1);
        break;
    }
    case PDraw: {
        u32 indexed;
        Read(indexed);
        d6_draw_core->D6RunDraw(indexed != 0);
        break;
    }
    case PUniforms:
        for (u32 i = 0; i < n; i += 5) {
            u32 key, v[4];
            Read(key);
            for (u32& x : v)
                Read(x);
            d6_draw_core->D6ApplyUniform(key >> 16, key & 0xffff, v);
        }
        break;
    case PLut: {
        u32 table;
        Read(table);
        batch.resize(n - 1);
        for (u32 i = 0; i + 1 < n; i++)
            Read(batch[i]);
        d6_draw_core->D6ApplyLut(table, batch.data());
        break;
    }
    default:
        ASSERT_MSG(false, "D6: bad packet {:08x}", w);
    }
}

void ServeD6() {
    u64 items = 0;
    Item current;
    bool in_item = false;
    std::vector<u32> batch;
    u32 w;
    while (Read(w)) {
        const u32 kind = w & 0xff;
        if (kind == PItemBegin || kind == PRunItem || kind == PItemEnd)
            D6ItemPacket(kind, current, in_item, items);
        else
            D6DataPacket(w, batch);
    }
    (void)in_item;
    std::scoped_lock lock{mutex};
    LOG_INFO(HW_GPU, "GPU thread done (D6): {} items, {} queued, {} synchronous; {} packets, {} words, "
             "{} full-ring waits; predictirq {} ({} mismatches)",
             items, pushed, synced, d6_packets, d6_words, d6_full_waits, predict ? "on" : "off",
             mismatches);
}
} // namespace

bool g_d6 = false;

bool OnDecodeThread() {
    const std::uintptr_t id = decode_thread_id.load(std::memory_order_acquire);
    return id && CurrentThread() == id;
}

void D6Start(Pica::PicaCore& decode, Pica::PicaCore& draw) {
    d6_decode_core = &decode;
    d6_draw_core = &draw;
    ring = std::make_unique<u32[]>(RingWords);
    rd_pos = rd_end = ring_tail.load(std::memory_order_relaxed);
    decode.d6_decode = true;
    decode.dirty_regs.SetAllDirty(); // the first packet brings the draw side's registers in step
    LOG_INFO(HW_GPU, "D6: command lists decoded on core 0, drawn on the GPU thread");
}

void D6CopyState(Pica::PicaCore& decode, Pica::PicaCore& draw) {
    std::ostringstream os(std::ios::binary);
    {
        oarchive out{os};
        out & decode;
    }
    std::istringstream is(os.str(), std::ios::binary);
    {
        iarchive in{is};
        in & draw;
    }
    decode.dirty_regs.SetAllDirty();
}

void D6Special(Pica::PicaCore& decode, u32 id, u32 value) {
    EmitDirty(decode, id);
    const u32 w[3] = {PSpecial | (2u << 8), id, value};
    Publish(w, 3);
}

void D6SpecialBatch(Pica::PicaCore& decode, u32 id, const u32* values, u32 count) {
    EmitDirty(decode, id);
    std::vector<u32> w(count + 2);
    w[0] = PBatch | ((count + 1) << 8);
    w[1] = id;
    std::memcpy(&w[2], values, count * 4);
    Publish(w.data(), count + 2);
}

void D6Draw(Pica::PicaCore& decode, bool is_indexed) {
    EmitDirty(decode, ~0u);
    const u32 w[2] = {PDraw | (1u << 8), is_indexed ? 1u : 0u};
    Publish(w, 2);
}

void Serve(const std::atomic<bool>& stop) {
    if (g_d6 && d6_decode_core) {
        d6_stop = &stop;
#ifdef __WIIU__
        OSCreateThread(&decode_thread, DecodeMain, 0, nullptr, decode_stack + sizeof(decode_stack),
                       sizeof(decode_stack), 16, static_cast<OSThreadAttributes>(WiiUPerf::Core0Affinity()));
        OSSetThreadName(&decode_thread, "Citra PICA decode");
        OSResumeThread(&decode_thread);
        ServeD6();
        int result = 0;
        OSJoinThread(&decode_thread, &result);
#else
        std::thread decoder([] { DecodeMain(0, nullptr); }); // x86 reference (TSan)
        ServeD6();
        decoder.join();
#endif
        return;
    }
    u64 items = 0;
    for (;;) {
        Item item;
        {
            std::unique_lock lock{mutex};
            if (queue.empty()) { // pa5: the GPU thread's real idle time (waiting for work)
                const auto i0 = std::chrono::steady_clock::now();
                std::optional<WiiUPerf::Scope> idle_scope; // gpusplit (gd2 D14)
                if (WiiUPerf::g_gpu_split) [[unlikely]]
                    idle_scope.emplace(WiiUPerf::Sub::GpuIdle);
                work_ready.wait(lock, [&stop] { return !queue.empty() || stop.load() || idle_poll; });
                g_gpu_idle_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                       std::chrono::steady_clock::now() - i0)
                                                       .count());
            }
            if (IdleRules::RunsIdleHook(queue.empty(), idle_poll)) {
                idle_poll = false;
                lock.unlock();
                if (g_idle_hook)
                    g_idle_hook();
                continue;
            }
            if (queue.empty())
                break;
            item = std::move(queue.front());
            queue.pop_front();
            running = true;
        }
        if (g_gpu_stall_us) [[unlikely]]
            std::this_thread::sleep_for(std::chrono::microseconds(g_gpu_stall_us));
        if (item.slot)
            TakeSlot(item);
        {
            std::optional<WiiUPerf::Scope> item_scope; // gpusplit (gd2 D14): item work outside finer buckets
            if (WiiUPerf::g_gpu_split) [[unlikely]]
                item_scope.emplace(WiiUPerf::Sub::GpuItem);
            ItemBegin(item);
            item.work();
            ItemEnd(item);
        }
        items++;
    }
    std::scoped_lock lock{mutex};
    LOG_INFO(HW_GPU, "GPU thread done: {} items, {} queued, {} synchronous; predictirq {} ({} mismatches)",
             items, pushed, synced, predict ? "on" : "off", mismatches);
}

void PollWhenIdle() {
    {
        std::scoped_lock lock{mutex};
        idle_poll = true;
    }
    work_ready.notify_all();
}

void Wake() {
    { std::scoped_lock lock{mutex}; }
    work_ready.notify_all();
}

namespace {
u32 VerifyIndex(Service::GSP::InterruptId id) {
    return g_d6 && id == Service::GSP::InterruptId::P3D ? 1 : 0;
}
} // namespace

void PostInterrupt(Service::GSP::InterruptId id, u64 delay_ns) {
    // D6: P3D comes from the decode thread (its item), the rest from the draw thread
    const bool on_decode = g_d6 && OnDecodeThread();
    const u64 current_seq = on_decode ? decode_seq : GpuThread::current_seq;
    const bool current_predicted = on_decode ? decode_predicted : GpuThread::current_predicted;
    auto& verify = GpuThread::verify[VerifyIndex(id)];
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

void PostPredicted(Service::GSP::InterruptId id, u64 delay_ns, u64 info, u64 item) {
    // Emulation thread, before the Push of the item that raises it (seq pushed + 1), or the
    // predasync worker with the item's seq (its slot not yet filled: the GPU thread waits)
    std::scoped_lock lock{mailbox_mutex};
    const u64 seq = item ? item : pushed + 1;
    mailbox.push_back({id, delay_ns, seq});
    verify[VerifyIndex(id)].push_back({id, delay_ns, seq, info});
    mailbox_full.store(true, std::memory_order_release);
}

u64 MismatchCount() {
    std::scoped_lock lock{mailbox_mutex};
    return mismatches;
}

bool DeliverInterrupts() {
    // predasync: an acked item may still be waiting for its prediction (posted by the worker)
    if (g_pred_first_pending && !g_pred_lean && g_pred_first_pending <= acked)
        PredDrain(DrainDeliver);
    if (!mailbox_full.load(std::memory_order_acquire))
        return false;
    u64 last = 0;
    std::vector<std::pair<Service::GSP::InterruptId, u64>> ready;
    {
        std::scoped_lock lock{mailbox_mutex};
        while (!mailbox.empty() && mailbox.front().seq <= acked) {
            ready.emplace_back(mailbox.front().id, mailbox.front().delay);
            last = mailbox.front().seq;
            mailbox.pop_front();
        }
        mailbox_full.store(!mailbox.empty(), std::memory_order_relaxed);
    }
    if (IrqRules::PredDeliveryWaits(g_pred_lean, g_pred_copy_wait, g_pred_first_pending, last))
        PredWaitCopied(last);
    for (const auto& [id, delay] : ready)
        interrupt_target(id, delay);
    return !ready.empty();
}

void SetInterruptTarget(Service::GSP::InterruptHandler handler) {
    interrupt_target = std::move(handler);
}

Service::GSP::InterruptHandler RouteInterrupts(Service::GSP::InterruptHandler handler) {
    SetInterruptTarget(handler);
    return [handler](Service::GSP::InterruptId id, u64 delay) {
        if (Enabled() && (OnGpuThread() || OnDecodeThread()))
            PostInterrupt(id, delay);
        else
            handler(id, delay);
    };
}

GuardStats g_guard;
bool g_guard_on = false;
bool g_guard_time = false;
u32 g_swap_depth = 2; // frames the GPU thread may lag before the emulation thread waits
std::atomic<u64> g_gpu_idle_ns{0}; // pa5
u64 g_throttle_ns = 0, g_throttles = 0;
std::atomic<bool> g_overlay_live{false};

void AddReadRange(u64 seq, u32 draw, PAddr origin, PAddr start, u32 size, PredSlot* slot) {
    if (slot) {
        slot->ranges.push_back({origin, start, size, draw, false});
        return;
    }
    // Finished items' lists are kept for reuse (no allocation per queued item)
    static std::vector<std::vector<ReadRange>> spare;
    const u64 done = Completed();
    while (!read_ranges.empty() && read_ranges.front().first <= done) {
        spare.push_back(std::move(read_ranges.front().second));
        spare.back().clear();
        read_ranges.pop_front();
    }
    if (read_ranges.empty() || read_ranges.back().first != seq) {
        std::vector<ReadRange> list;
        if (!spare.empty()) {
            list = std::move(spare.back());
            spare.pop_back();
        }
        read_ranges.emplace_back(seq, std::move(list));
    }
    read_ranges.back().second.push_back({origin, start, size, draw, false});
}

void CopyAtQueue(u64 seq, u32 draw, PAddr origin, PAddr start, u32 size, const u8* src,
                 PredSlot* slot) {
    if (slot) { // predasync worker: into the slot (the emulation thread takes the ranges at the drain)
        slot->ranges.push_back({origin, start, size, draw, true});
        slot->copies = new Copy{origin, start, start + size, std::make_unique<u8[]>(size), slot->copies};
        std::memcpy(slot->copies->data.get(), src, size);
        return;
    }
    AddReadRange(seq, draw, origin, start, size);
    read_ranges.back().second.back().copied = true;
    Copy* c = new Copy{origin, start, start + size, std::make_unique<u8[]>(size), next_item_copies};
    std::memcpy(c->data.get(), src, size);
    next_item_copies = c;
    g_guard.queue_copies++;
    g_guard.queue_bytes += size;
}

void SetItemDraws(u32 draws, PredSlot* slot) {
    if (slot) {
        slot->draws = draws;
        return;
    }
    next_item_draws = draws;
}

void DrawBegin() {
    if (!g_guard_on || !OnGpuThread())
        return;
    std::scoped_lock lock{draw_lock};
    draws_begun.fetch_add(1, std::memory_order_relaxed);
}

void DrawEnd() {
    if (!g_guard_on || !OnGpuThread())
        return;
    draws_done.fetch_add(1, std::memory_order_release);
}

namespace {
Copy* MakeCopy(const ReadRange& r, const u8* src) {
    Copy* c = new Copy{r.origin, r.start, r.start + r.size, std::make_unique<u8[]>(r.size), nullptr};
    std::memcpy(c->data.get(), src, r.size);
    g_guard.copies++;
    g_guard.copy_bytes += r.size;
    return c;
}
} // namespace

bool HasUnfinishedReads() {
    return !read_ranges.empty() && read_ranges.back().first > Completed();
}

bool CopyBeforeWrite(PAddr start, PAddr end, const u8* (*source)(void* ctx, PAddr), void* ctx) {
    u64 wait_item = 0;
    u32 wait_draw = 0;
    bool conflict = false;
    {
        std::scoped_lock lock{mutex};
        for (auto& [seq, ranges] : read_ranges) {
            if (seq <= completed)
                continue;
            Item* item = nullptr;
            if (!queue.empty() && seq >= queue.front().seq && seq - queue.front().seq < queue.size())
                item = &queue[seq - queue.front().seq];
            for (auto& r : ranges) {
                if (r.start >= end || r.start + r.size <= start)
                    continue;
                conflict = true;
                if (r.copied)
                    continue;
                const u8* src = source(ctx, r.start);
                if (!src)
                    continue;
                if (item) {
                    // Queued: the GPU thread takes the list when it pops the item (this mutex)
                    Copy* c = MakeCopy(r, src);
                    c->next = item->copies;
                    item->copies = c;
                    r.copied = true;
                    continue;
                }
                // Running (popped, not completed): copy only if its draw hasn't begun
                std::scoped_lock dl{draw_lock};
                if (running_seq.load(std::memory_order_relaxed) == seq &&
                    draws_begun.load(std::memory_order_relaxed) < r.draw) {
                    Copy* c = MakeCopy(r, src);
                    c->next = running_copies.load(std::memory_order_relaxed);
                    running_copies.store(c, std::memory_order_release);
                    g_overlay_live.store(true, std::memory_order_relaxed);
                    r.copied = true;
                } else if (running_seq.load(std::memory_order_relaxed) == seq) {
                    // That draw has begun: wait for it to finish (not the whole item)
                    if (draws_done.load(std::memory_order_acquire) < r.draw && r.draw > wait_draw) {
                        wait_item = seq;
                        wait_draw = r.draw;
                    }
                } else {
                    // Between popping and running_seq (or just finished): wait for the item
                    wait_item = std::max(wait_item, seq);
                    wait_draw = 0;
                }
            }
        }
    }
    if (wait_item == 0)
        return conflict;
    if (wait_draw == 0) {
        WaitCompleted(wait_item);
        return true;
    }
    const auto t0 = std::chrono::steady_clock::now();
    while (running_seq.load(std::memory_order_acquire) == wait_item &&
           draws_done.load(std::memory_order_acquire) < wait_draw)
        std::this_thread::yield();
    g_guard.draw_waits++;
    g_guard.wait_us += std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::steady_clock::now() - t0)
                           .count();
    return true;
}

void AddReader() {
    const u32 i = reader_count.fetch_add(1);
    if (i < readers.size())
        readers[i].store(CurrentThread());
}

u8* OverlayPointer(PAddr addr, u32 size) {
    const auto registered = [] {
        const std::uintptr_t self = CurrentThread();
        return std::any_of(readers.begin(), readers.end(), [self](const auto& r) { return r.load(std::memory_order_relaxed) == self; });
    };
    const bool gpu = OnGpuThread();
    if (!gpu && !Overlay::ThreadSeesCopies(gpu, g_overlay_helpers, g_overlay_helpers && registered()))
        return nullptr;
    return Overlay::Find(running_copies.load(std::memory_order_acquire), addr, size, g_overlay_range);
}

u64 NextSeq() {
    return pushed + 1; // pushed changes only on the emulation thread
}

u64 Completed() {
    return completed_pub.load(std::memory_order_acquire);
}

void DrainGpu() {
    if (!enabled || !g_gpu_drain || OnGpuThread())
        return;
    g_inplace_waits.fetch_add(1, std::memory_order_relaxed);
    Push(g_gpu_drain, false, false, false);
    WaitCompleted(pushed);
}

void WaitCompleted(u64 seq) {
    if (Completed() >= seq)
        return;
    const auto start = std::chrono::steady_clock::now();
    {
        WiiUPerf::Scope scope{WiiUPerf::Sub::GpuWait};
        WaitTimer timer{7};
        std::unique_lock lock{mutex};
        work_done.wait(lock, [seq] { return completed >= seq; });
    }
    g_guard.waits++;
    g_guard.wait_us += std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::steady_clock::now() - start)
                           .count();
}

// asyncinv page snapshots: the page as it was before the CPU wrote it, for the items queued up
// to `limit`. An item with seq s uses the snapshot with the smallest limit >= s.
namespace {
struct PageSnap {
    PAddr page;
    u64 limit;
    std::array<u8, 4096> data;
};
std::deque<PageSnap> snaps;
std::mutex snap_mutex;
} // namespace
std::atomic<bool> g_snaps_live{false};

void SnapshotPage(PAddr page, const u8* src) {
    const u64 done = Completed();
    std::scoped_lock lock{snap_mutex};
    while (!snaps.empty() && snaps.front().limit <= done)
        snaps.pop_front();
    snaps.push_back({page, pushed, {}});
    std::memcpy(snaps.back().data.data(), src, 4096);
    g_snaps_live.store(true, std::memory_order_release);
}

// asyncinv race check: whether a snapshot applies to [addr, addr + size) for the running item (a GPU
// read that bypasses PatchFromSnapshots would then see the CPU's newer bytes)
std::atomic<u32> g_snap_misses{0};
bool SnapshotApplies(PAddr addr, u32 size) {
    if (!g_snaps_live.load(std::memory_order_acquire) || size == 0)
        return false;
    const u64 seq = current_seq;
    std::scoped_lock lock{snap_mutex};
    for (const auto& s : snaps)
        if (s.limit >= seq && s.page < addr + size && s.page + 4096 > addr)
            return true;
    return false;
}

bool PatchFromSnapshots(PAddr addr, std::span<const u8> src, std::vector<u8>& out) {
    const u64 seq = current_seq;
    const PAddr end = addr + static_cast<u32>(src.size());
    bool patched = false;
    std::scoped_lock lock{snap_mutex};
    for (PAddr page = addr & ~0xFFFu; page < end; page += 4096) {
        const PageSnap* best = nullptr;
        for (const auto& s : snaps)
            if (s.page == page && s.limit >= seq && (!best || s.limit < best->limit))
                best = &s;
        if (!best)
            continue;
        if (!patched) {
            out.assign(src.begin(), src.end());
            patched = true;
        }
        const PAddr s = std::max(addr, page), e = std::min(end, page + 4096);
        std::memcpy(out.data() + (s - addr), best->data.data() + (s - page), e - s);
    }
    if (snaps.empty())
        g_snaps_live.store(false, std::memory_order_relaxed);
    return patched;
}

} // namespace VideoCore::GpuThread
