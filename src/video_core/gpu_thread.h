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
#include <span>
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

/// predictirq=1: the emulation thread predicts every interrupt a queued item will raise (same id,
/// delay and order, so emulated timing is unchanged) and stops waiting for the GPU thread before
/// delivering them. Items not pushed as unpredicted have theirs posted by PostPredicted (before
/// their Push); the GPU thread then only checks its own against them (MismatchCount).
void SetPredict(bool on);
bool Predicting();
void PostPredicted(Service::GSP::InterruptId id, u64 delay_ns, u64 info = 0);
u64 MismatchCount();
/// GPU-side interrupts, delivered on the emulation thread.
void PostInterrupt(Service::GSP::InterruptId id, u64 delay_ns);
/// Delivers the interrupts of the items the emulation thread has waited for; true when any.
bool DeliverInterrupts();
void SetInterruptTarget(Service::GSP::InterruptHandler handler);

/// vtxguard (with predictirq): the item the next Push will queue, the last one the GPU thread
/// finished, and a wait for it that delivers nothing (so emulated timing is unchanged)
u64 NextSeq();
u64 Completed();
void WaitCompleted(u64 seq);
/// vtxguard: queued item seq will read [start, start + size) on the GPU thread, from a pointer
/// to origin (<= start: a loader's base, the lowest index's vertex being start) (emulation thread)
/// draw: its 1-based ordinal in the item (the GPU thread counts DrawBegin/DrawEnd the same way)
void AddReadRange(u64 seq, u32 draw, PAddr origin, PAddr start, u32 size);
/// vtxguard: a range on hot pages, copied now for the item the next Push queues (emulation thread)
void CopyAtQueue(u64 seq, u32 draw, PAddr origin, PAddr start, u32 size, const u8* src);
/// vtxguard: draws the predictor counted in the item the next Push queues (emulation thread)
void SetItemDraws(u32 draws);
/// vtxguard: PicaCore::DrawArrays brackets (GPU thread)
void DrawBegin();
void DrawEnd();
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
/// The GPU thread's copy of addr for the item it is running, or nullptr (any thread)
u8* OverlayPointer(PAddr addr);
extern std::atomic<bool> g_overlay_live; // the running item has copies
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
