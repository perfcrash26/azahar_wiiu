// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Wii U performance instrumentation.
// Everything compiles to nothing off Wii U. Cost on Wii U: two OSGetSystemTime() calls and
// two adds per scoped timer, a few loads per frame.
//
//   WiiUPerf::Scope s(WiiUPerf::Sub::Cpu);   // time a block into a subsystem bucket
//   WiiUPerf::NoteThread("audio");            // record which core this thread runs on
//
// The frontend calls Init() once, FrameEnd() once per emulated frame and Report() to print.

#pragma once

#include <cstdint>
#include <string>

#ifdef CITRA_WIIU_FRONTEND
// Battery runs (Wii U frontend and the Linux reference): fixed entropy so runs repeat exactly
extern bool wiiu_entropy_fixed;
#endif

namespace WiiUPerf {

// Subsystems (phase 3). Buckets can nest; each counts its own inclusive time, so the
// report lists which ones are nested.
enum class Sub : int {
    Cpu,         // ARM interpreter (Core::ARM_Interface::Run), includes SVCs made from it
    Svc,         // kernel SVC handling (incl. HLE service calls), nested in Cpu
    Service,     // HLE service IPC dispatch, nested in Svc
    Gpu,         // PICA command list processing (incl. vertex shading and rasterising)
    Raster,      // software rasteriser, nested in Gpu
    VertexShader,// PICA vertex shader interpreter, nested in Gpu
    Transfer,    // display transfer / texture copy / fill (GPU blits)
    Dsp,         // HLE DSP audio frame
    Present,     // frontend present: texture uploads + SDL present
    PresentWait, // SDL_RenderPresent only (waits for the GPU / vsync), nested in Present
    Gx2Compile,  // GX2 renderer: CafeGLSL shader compiles
    Gx2Submit,   // GX2 renderer: building and submitting a draw (DrawTriangles)
    Gx2Wait,     // GX2 renderer: CPU waits for the GPU (GX2DrawDone)
    Readback,    // GX2 renderer: GPU surfaces brought back to emulated memory (incl. screens)
    Gx2Upload,   // texture decode + upload (rasterizer cache UploadSurface), nested in Gx2Submit
    GpuWait,     // emulation thread blocked on the GPU thread (sync calls, idle, swap throttle)
    Gx2Fb,       // draw setup: framebuffer surfaces (rasterizer cache), nested in Gx2Submit
    Gx2Tex,      // draw setup: texture surfaces + samplers, nested in Gx2Submit
    Gx2Pipe,     // draw setup: pipeline lookup (FS config + hash), nested in Gx2Submit
    Gx2Vtx,      // hw vertex draws: vertex/index/uniform copies + fetch shader, nested in Gx2Submit
    Gx2Draw,     // the GX2 state + draw calls of a draw, nested in Gx2Submit
    Gx2VtxCopy,  // hw vertex draws: vertex array copies (+ cache flush checks), nested in Gx2Vtx
    Gx2VtxIdx,   // hw vertex draws: index rebasing + copy, nested in Gx2Vtx
    Gx2VtxUni,   // hw vertex draws: PICA uniform block build/reuse, nested in Gx2Vtx
    Gx2VtxLut,   // hw vertex draws: LUT texture updates (incl. their GPU waits), nested in Gx2Submit
    Gx2VtxFlush, // hw vertex draws: rasterizer-cache flush checks of the arrays, nested in Gx2VtxCopy
    Gx2VtxFetch, // hw vertex draws: default attributes + fetch-shader lookup, nested in Gx2Vtx
    GpuRegs,     // PICA register writes needing special handling (uploads, triggers), nested in Gpu
    GpuUni,      // PICA vertex shader float uniform uploads, nested in GpuRegs
    Gx2Commit,   // stream commits: CPU cache flush + GPU cache invalidate per upload (StreamBuffer::Commit)
    GpuIdle,     // gpusplit=1 (gd2 D14): GPU thread waiting for work or for its item's prediction slot
    Gx2Sync,     // gpusplit=1 (gd2 D14): rasterizer flush / invalidate of guest memory (surface sync)
    GpuItem,     // gpusplit=1 (gd2 D14): a GPU-thread queue item (self: its work outside the finer buckets)
    Y2r,         // y2r:u StartConversion: the YUV -> RGB conversion (video players), nested in Service
    Y2rFlush,    // y2r:u StartConversion: the rasterizer flush of the destination, nested in Service
    Count
};

#ifdef __WIIU__

void Init();
// Before Init(): turn the idle spinners (per-core busy %) or the PC sampler off, to measure
// what they cost, and the emulated frame at which they start (0 = at Init)
void SetOptions(bool spinners, bool sampler, std::uint32_t start_frame);
/// spinmask (pa32, bet X): which cores get an idle spinner (bit 0 = core 0); default all three
extern std::uint32_t g_spin_mask;
// slowms=N (battery): log the bucket breakdown of every frame of N ms or more (up to 300 per run)
// instead of the default >= 60 ms and >= 1.5x the recent average (40 per run)
void SetSlowFrameMs(std::uint32_t ms);
// Before exit or relaunch: cancel the sampler alarm and stop the spinners (the watchdog keeps
// running until StopWatchdog, so a hang on the way out still reports its phase)
void Shutdown();
void StopWatchdog();
// Exit/startup phase name for the watchdog lines, and a direct UDP marker line
void SetPhase(const char* phase);
// Call once per emulated frame from the emulation thread
void FrameEnd();
// Print the PERF block (counters since the last report are reset). final = exit summary.
void Report(std::uint32_t frame, bool final);
void NoteThread(const char* name);
/// Called on the emulation thread when it isn't the thread that called Init (GPU thread on):
/// the Init thread's buckets are then reported as the GPU thread's, and the sampler watches
/// the emulation core
void SetEmuThread();
// Phase 4: 1 kHz PC sampler on the emulation core (host PC, guest ARM PC, active bucket).
// Tables go to `path` at the final report, the top entries also to the log.
void SetProfilePath(const char* path);
void SetGuestPc(const std::uint32_t* pc);

std::uint64_t Now();
/// PERF reports so far (diag profilers log their own lines after each) and FrameEnd calls so far
std::uint32_t ReportEpoch();
std::uint32_t FramesDone();
extern bool g_scopes; // battery key scopes (default on): bucket timing
extern bool g_gpu_split; // gpusplit=1 (gd2 D14): GpuIdle / Gx2Sync buckets and a fill bucket
// Release builds (CITRA_WIIU_RELEASE): instrumentation off by default (keys turn it back on)
#ifdef CITRA_WIIU_RELEASE
constexpr bool kRelease = true;
#else
constexpr bool kRelease = false;
#endif
extern bool g_watchdog; // key watchdog: the watchdog thread and the core-0 heartbeats (default: !kRelease)
// core0off (2026-12-08 core-0 stalls): our worker threads (DSP, predict, vertex helper, decode, async compile, AX)
// go to core 2 instead of core 0. Affinity bits: CPU0 1, CPU1 2, CPU2 4.
extern bool g_core0_off;
// fastmem kernel calls (cumulative), shown in every watchdog line: do OSMapMemory/OSUnmapMemory calls or
// full rebuilds come right before a core-0 stall?
extern volatile std::uint32_t g_fm_maps, g_fm_unmaps, g_fm_rebuilds, g_fm_faults;
// File reads (IOFile, i.e. the game image and save data on the SD card): counts, the read in flight (start ms, size,
// core) and the longest read per watchdog tick - is an SD read in progress when core 0 stalls?
void FsBegin(std::uint32_t bytes);
void FsEnd();
inline unsigned Core0Affinity() {
    return g_core0_off ? 4u : 1u;
}
/// pa16 sensitivity test (keys c1spin / c2spin, microseconds): busy-wait added per GSP command-queue
/// trigger on the emulation thread, and per present on the GPU thread
extern std::uint32_t g_spin_c1_us, g_spin_c2_us;
void Spin(std::uint32_t us);
/// Extra watchdog values (fastmem debug): when g_wd_on, the watchdog adds "fm" + these 8 hex words
/// to its line every 2 s (written lock-free by anyone, e.g. an exception handler)
extern volatile bool g_wd_on;
extern volatile std::uint32_t g_wd_vals[8];
extern volatile std::uint32_t g_wd_vals2[8]; // second fm line (fm2), printed when nonzero

// Inclusive time per bucket from any thread; on the emulation thread the scopes also form a
// stack, so each bucket gets its exclusive ("self") time as well.
class Scope {
public:
    explicit Scope(Sub sub);
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    Sub Bucket() const {
        return sub;
    }
    /// The nested scopes' time so far (what this scope's self time leaves out; regcensus)
    std::uint64_t Children() const {
        return children;
    }

private:
    Sub sub;
    std::uint64_t start;
    std::uint64_t children = 0;
    Scope* parent = nullptr;
    void* owner = nullptr; // the thread that opened it (a parent must be on the same thread)
    bool on_emu = false;
    bool on_gpu = false;
};

#else

inline bool g_gpu_split = false;
inline void Init() {}
inline void SetOptions(bool, bool, std::uint32_t) {}
inline void SetSlowFrameMs(std::uint32_t) {}
inline void Shutdown() {}
inline void StopWatchdog() {}
inline void SetPhase(const char*) {}
inline void FrameEnd() {}
inline void Report(std::uint32_t, bool) {}
inline void NoteThread(const char*) {}
inline void SetEmuThread() {}
inline void SetProfilePath(const char*) {}
inline void SetGuestPc(const std::uint32_t*) {}
class Scope {
public:
    explicit Scope(Sub) {}
    std::uint64_t Children() const {
        return 0;
    }
};

#endif

} // namespace WiiUPerf
