// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// P3: GPU work on its own thread. The emulation thread (ARM, HLE, kernel, timing) queues the
// GPU entry points (GSP commands, register writes, buffer swaps, vblank presents); the GPU
// thread, the one that owns the host graphics API, runs them in order. CPU accesses to memory
// the rasterizer caches, and register reads, wait for the queue (RunSync). Interrupts raised on
// the GPU thread go into a mailbox the emulation thread delivers. Emulated timing differs from
// the synchronous layout but does not depend on host timing: the emulation thread delivers an
// interrupt only after it has itself waited for the item that raised it (idle, RunSync, WaitIdle
// or the vblank fence), never because the GPU thread happened to be done already.

#pragma once

namespace Common {
class FeatureKeys;
}

#include <atomic>
#include <functional>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#include "common/common_types.h"
#include "core/hle/service/gsp/gsp_interrupt.h"

namespace Pica {
class PicaCore;
}

namespace VideoCore::GpuThread {

/// Must be called before emulation starts. The calling thread becomes the GPU thread.
/// Enables the GPU thread (`on`) and applies its switches: d6, predictirq, vtxguard, swapdepth,
/// predzero
void ApplyKeys(const Common::FeatureKeys& keys, bool on);
void Enable(bool on);
bool Enabled();
bool OnGpuThread();

/// Queues work for the GPU thread (runs it directly when off or already on the GPU thread).
/// swap marks a vblank present: the emulation thread runs at most two of them ahead.
/// unpredicted: it may raise interrupts PostPredicted did not announce (predictirq waits for it)
/// decodable: a command-list item (D6: decoded on the decode thread)
void Push(std::function<void()> work, bool swap = false, bool unpredicted = false,
          bool decodable = false);
/// Runs work on the GPU thread after everything queued before it, and waits for it.
/// site: what is waiting, for the meas=1 wait counters (see WiiUMeas::EmuWait)
void RunSync(const std::function<void()>& work, u32 site = 6);
/// Waits until the GPU thread has run everything queued.
void WaitIdle();
/// Waits while two or more presents are queued (host pacing only: no emulated effect).
void ThrottleSwaps();
/// At each vblank: waits for the work queued before the vblank two frames back, so no interrupt
/// stays undelivered longer than that (a deadline at a fixed emulated time).
void FrameFence();
/// An idle core: waits for everything queued so far unless it already did, then delivers.
/// True when it waited or delivered (the caller then reschedules instead of idling).
bool SyncForIdle();
bool Busy();

/// The GPU thread: runs queued work until stop is set and the queue is empty.
void Serve(const std::atomic<bool>& stop);
/// Wakes Serve (after setting its stop flag).
void Wake();
/// homeidle: the GPU thread calls g_idle_hook once, as soon as its queue is empty (from any thread)
void PollWhenIdle();
inline void (*g_idle_hook)() = nullptr;

/// predictirq=1: the emulation thread predicts every interrupt a queued item will raise (same id,
/// delay and order, so emulated timing is unchanged) and stops waiting for the GPU thread before
/// delivering them. Items not pushed as unpredicted have theirs posted by PostPredicted (before
/// their Push); the GPU thread then only checks its own against them (MismatchCount).
void SetPredict(bool on);
bool Predicting();
/// seq: the item that raises it (0: the item the next Push queues)
void PostPredicted(Service::GSP::InterruptId id, u64 delay_ns, u64 info = 0, u64 seq = 0);
u64 MismatchCount();

/// vtxguard: a range a queued item reads (see AddReadRange)
struct ReadRange {
    PAddr origin, start;
    u32 size;
    u32 draw; // 1, 2, ... within its item
    bool copied;
};
struct Copy;

/// predasync (default 2, predasync=0 turns it off; with predictirq): the GSP commands' write-map marks and
/// interrupt prediction (GPU::MarkGpuWrites, IrqPredictor::Predict) run on a worker on core 0
/// instead of the emulation thread. Each command's item is queued at once with a slot the worker
/// fills; the GPU thread waits for the slot before it runs the item. The emulation thread drains
/// the worker (waits for every queued prediction and takes in its results, IntegrateSlot) before
/// anything that depends on them: delivering interrupts of an item it acked, idling, the frame
/// fence, CPU reads/writes of GPU-cached or guarded memory, a predictor resync. So interrupts go
/// out at the same points as without it.
struct PredSlot {
    u64 seq = 0;
    std::atomic<bool> ready{false};
    bool predicted = false; // its interrupts were posted (PostPredicted with seq)
    bool resynced = false;  // the predictor resynced first (after a failed prediction)
    bool decides = true;    // predasync=1: predicted decides the item's; =2: the emulation thread did
    u32 draws = 0;          // vtxguard: draws counted
    Copy* copies = nullptr; // vtxguard: hot ranges copied by the worker (the GPU thread takes them)
    std::vector<ReadRange> ranges; // vtxguard: merged into the emulation thread's list at the drain
    PAddr addr = 0;                // SubmitCmdList: the list's words and sub-lists as read
    std::vector<u32> words;
    std::vector<std::pair<PAddr, std::vector<u32>>> subs;
};
extern bool g_pred_async;
/// predasyncchk=1: race check. With predasync: the submitted list is hashed at submit and again
/// when the worker reads it. Without: every command is walked again at the next drain point (list,
/// sub-lists and the vertex data its draws read) and compared with a walk at submit: any guest
/// write in that window (the most predasync can let through) shows as a PREDASYNC RACE line
extern bool g_pred_check;
/// predprio (default 16: below the DSP worker's 15 on core 0, so a long prediction job never holds
/// back an audio frame the emulation thread joins; pa35 freeze): the worker's thread priority on the Wii U
inline int g_pred_prio = 16;
/// predstall=<us> (test only): the worker busy-spins this long after each job
inline u32 g_pred_stall_us = 0;
/// gpustall=<us> (test only): the GPU thread sleeps this long before each item, so it runs far behind the guest
inline u32 g_gpu_stall_us = 0;
/// fcramwait (default 1): a command that writes FCRAM pages the rasterizer does not cache yet goes unpredicted:
/// its interrupt comes when the GPU thread has run it. The game may read, or free and reuse, that memory on the
/// interrupt, and nothing made such an access wait for the GPU thread. 0 = predicted like any other command
inline bool g_fcram_wait = true;
/// copysrcwait (default 1): the same for a DMA, display transfer or texture copy that reads FCRAM: the game may free
/// and reuse the source after the interrupt, and the copy would read what it wrote there. 0 = predicted
inline bool g_copy_src_wait = true;
inline std::atomic<u32> g_fcram_waits{0}; // commands held back by it (PREDASYNC line)
/// predasync=2: the emulation thread still predicts the interrupts (a lean walk), the worker only
/// copies the lists, marks vtxguard ranges and write-map pages: drains only at memory accesses
inline bool g_pred_lean = false;
/// predmark=1 (with predasync=2): the write-map marks (MarkGpuWrites) stay on the emulation thread, so a
/// CPU read of GPU-cached memory never drains the worker
inline bool g_pred_emu_marks = false;
/// Emulation thread: takes in the finished prefix of the queued slots without waiting
void PredReap();
/// Emulation thread: the oldest queued command not yet drained (0: none)
inline u64 g_pred_first_pending = 0;
/// Emulation thread: drain the worker (gpu.cpp); why: the meas/stat bucket
void PredDrain(u32 why);
/// predcopywait (default 1, predasync=2): a predicted interrupt is delivered once the worker has copied the
/// list (and the vertex ranges) of its command, as the game may rewrite them from then on. 0 = not waited for
inline bool g_pred_copy_wait = true;
/// Emulation thread: waits until the worker has done the jobs of the items up to seq (takes nothing in)
void PredWaitCopied(u64 seq);
inline void PredDrainIfPending(u32 why) {
    if (g_pred_first_pending)
        PredDrain(why);
}
enum PredDrainWhy : u32 { DrainDeliver, DrainIdle, DrainFence, DrainRead, DrainWrite, DrainStale, DrainOther, DrainWhyCount };
/// Queues a GSP command item whose prediction slot the worker fills; returns its seq
/// predicted: -1 the slot decides (predasync=1), else the emulation thread's prediction (=2)
u64 PushSlot(std::function<void()> work, std::shared_ptr<PredSlot> slot, bool decodable,
             int predicted = -1);
/// Emulation thread, at a drain, in queue order: the slot's results (acks, unpredicted, read ranges)
void IntegrateSlot(PredSlot& slot);
/// Worker: waits until the items queued before seq have run (no ack: the emulation thread acks
/// at the drain, IntegrateSlot)
void WaitItemsBefore(u64 seq);
/// GPU thread waits for slots (meas / stats)
extern std::atomic<u64> g_slot_wait_ns, g_slot_waits;
/// Worker wakes slot waiters
void SlotFilled(PredSlot& slot);
/// GPU-side interrupts, delivered on the emulation thread.
void PostInterrupt(Service::GSP::InterruptId id, u64 delay_ns);
/// Delivers the interrupts of the items the emulation thread has waited for; true when any.
bool DeliverInterrupts();
void SetInterruptTarget(Service::GSP::InterruptHandler handler);
/// The handler the GPU raises interrupts through: on the GPU (or decode) thread they go to the
/// emulation thread's mailbox (PostInterrupt), elsewhere straight to `handler` (also the mailbox's target)
Service::GSP::InterruptHandler RouteInterrupts(Service::GSP::InterruptHandler handler);

/// vtxguard (with predictirq): the item the next Push will queue, the last one the GPU thread
/// finished, and a wait for it that delivers nothing (so emulated timing is unchanged)
u64 NextSeq();
u64 Completed();
void WaitCompleted(u64 seq);
/// vtxguard: queued item seq will read [start, start + size) on the GPU thread, from a pointer
/// to origin (<= start: a loader's base, the lowest index's vertex being start) (emulation thread)
/// draw: its 1-based ordinal in the item (the GPU thread counts DrawBegin/DrawEnd the same way)
void AddReadRange(u64 seq, u32 draw, PAddr origin, PAddr start, u32 size, PredSlot* slot = nullptr);
/// vtxguard: a range on hot pages, copied now for the item the next Push queues (emulation thread)
void CopyAtQueue(u64 seq, u32 draw, PAddr origin, PAddr start, u32 size, const u8* src,
                 PredSlot* slot = nullptr);
/// vtxguard: draws the predictor counted in the item the next Push queues (emulation thread)
void SetItemDraws(u32 draws, PredSlot* slot = nullptr);
/// vtxguard: PicaCore::DrawArrays brackets (GPU thread)
void DrawBegin();
void DrawEnd();
/// vtxguard: DrawBegin / DrawEnd around a scope
struct DrawScope {
    DrawScope() {
        DrawBegin();
    }
    ~DrawScope() {
        DrawEnd();
    }
};
/// vtxguard: the CPU is about to write [start, end): the queued items that read it get a copy of
/// those ranges first (the GPU thread reads the copies, GetPhysicalPointer); an item already
/// running is waited for instead (emulation thread)
/// Returns true when an unfinished item read the range (a conflict)
bool CopyBeforeWrite(PAddr start, PAddr end, const u8* (*source)(void* ctx, PAddr), void* ctx);
/// vtxguard: whether any queued or running item still has read ranges (emulation thread)
bool HasUnfinishedReads();
/// asyncinv: the CPU is about to write FCRAM page `page` (4 KB at src) while GPU work is queued;
/// items queued so far read this copy when they upload surfaces from the page (emulation thread)
void SnapshotPage(PAddr page, const u8* src);
extern std::atomic<bool> g_snaps_live;
/// GPU thread: [addr, addr + src.size()) as the running item must see it. False when no snapshot
/// applies; otherwise `out` holds the patched copy
bool PatchFromSnapshots(PAddr addr, std::span<const u8> src, std::vector<u8>& out);
/// asyncinv race check (GPU thread): a snapshot applies to the range for the running item; g_snap_misses counts
/// GPU reads that bypassed the snapshots (software transfer fallbacks), logged in the ASYNCINV line
bool SnapshotApplies(PAddr addr, u32 size);
extern std::atomic<u32> g_snap_misses;
/// GPU thread, a software transfer fallback about to read [addr, addr + size): counts a snapshot it bypasses
inline void NoteSoftwareRead(PAddr addr, u32 size) {
    if (SnapshotApplies(addr, size)) [[unlikely]]
        g_snap_misses.fetch_add(1, std::memory_order_relaxed);
}
/// The copy of [addr, addr + size) for the item the GPU thread is running, or nullptr (any thread)
u8* OverlayPointer(PAddr addr, u32 size = 1);
/// The calling thread reads vertex data for the GPU thread (vertex workers), so it must see the copies too
void AddReader();
/// ovlrange (default 1): a copy is used only if it holds the whole range asked for; 0 = also when it is another
/// draw's copy of the same array (read past its end: stretched geometry)
inline bool g_overlay_range = true;
/// ovlhelpers (default 1): the vertex workers read the copies; 0 = guest memory as it is now
inline bool g_overlay_helpers = true;
extern std::atomic<bool> g_overlay_live; // the running item has copies
/// inplacewait (default 1): GX2 reads a vertex array bound in place after the GPU thread has finished the draw, so
/// the first CPU write to such a page waits for the GPU (later writes: the page is copied, not bound). 0 = no wait
inline bool g_inplace_wait = false;
inline std::atomic<u32> g_inplace_waits{0}; // (PREDASYNC line)
inline void (*g_gpu_drain)() = nullptr;     // renderer: waits until the GPU has run every draw issued (GPU thread)
void DrainGpu();                            // emulation thread: the GPU thread does it, after the queue
/// vtxguard counters (Memory::GuardGpuRead and its slow paths), logged every 300 vblanks
struct GuardStats {
    u64 draws = 0, ranges = 0, pages_marked = 0, reads = 0, writes = 0, unmarks = 0, waits = 0,
        wait_us = 0, copies = 0, copy_bytes = 0, draw_waits = 0, queue_copies = 0, queue_bytes = 0, span_hits = 0, range_hits = 0,
        mark_ns = 0;
    // guardtime=1 (Bet B timing): CPU writes to a guarded page by time since the page's last mark
    // (us: <100 <250 <500 <1000 <2000 <4000 <8000 more)
    u64 write_after[8] = {};
};
extern GuardStats g_guard;
extern bool g_guard_time;
extern bool g_guard_on;
/// D6 (battery key d6=1, week checklist B3): a decode thread on core 0 runs the command-list
/// items on `decode` (PicaCore with d6_decode) and sends packets to the GPU thread (the draw
/// thread), which applies them to `draw` (the rasterizer's PicaCore) and runs the draws and every
/// other item in queue order. Items stay in the queue until the draw thread starts them, so
/// vtxguard / fences / completion keep their meaning. Call before Serve.
extern bool g_d6;
void D6Start(Pica::PicaCore& decode, Pica::PicaCore& draw);
/// D6, after a state load: the draw thread's instance starts from the same state (a copy through
/// the same serializer); the first packet brings every register over again
void D6CopyState(Pica::PicaCore& decode, Pica::PicaCore& draw);
bool OnDecodeThread();
/// Decode thread (PicaCore hooks): a special register write (after the register words changed
/// since the last packet, and register id's own), a batch of them, a draw
void D6Special(Pica::PicaCore& decode, u32 id, u32 value);
void D6SpecialBatch(Pica::PicaCore& decode, u32 id, const u32* values, u32 count);
void D6Draw(Pica::PicaCore& decode, bool is_indexed);

/// battery key swapdepth (default 2): frames the GPU thread may lag before the emulation thread
/// waits in ThrottleSwaps (NSMB2 stalls there during texture-upload bursts)
extern u32 g_swap_depth;
extern std::atomic<u64> g_gpu_idle_ns;
extern u64 g_throttle_ns, g_throttles;

} // namespace VideoCore::GpuThread
