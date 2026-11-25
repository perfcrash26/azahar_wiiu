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

#include <atomic>
#include <functional>
#include "common/common_types.h"
#include "core/hle/service/gsp/gsp_interrupt.h"

namespace VideoCore::GpuThread {

/// Must be called before emulation starts. The calling thread becomes the GPU thread.
void Enable(bool on);
bool Enabled();
bool OnGpuThread();

/// Queues work for the GPU thread (runs it directly when off or already on the GPU thread).
/// swap marks a vblank present: the emulation thread runs at most two of them ahead.
/// unpredicted: it may raise interrupts PostPredicted did not announce (predictirq waits for it)
void Push(std::function<void()> work, bool swap = false, bool unpredicted = false);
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

} // namespace VideoCore::GpuThread
