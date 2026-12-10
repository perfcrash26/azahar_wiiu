// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#ifdef __WIIU__

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <string>
#include <malloc.h>
#include <cstdio>
#include <unordered_map>
#include <vector>
#include <coreinit/alarm.h>
#include <coreinit/context.h>
#include <coreinit/core.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include "common/logging/log.h"
#include "common/wiiu_perf.h"

// citra_wiiu/udplog.c: one line straight to the UDP socket
extern "C" void udplog_raw(const char* line, int len);
// citra_wiiu/atomic64.cpp: who calls the lock-based 64-bit atomics
extern "C" int wiiu_atomic64_top(std::uintptr_t* pcs, std::uint32_t* counts, int max,
                                 std::uint32_t* total);

extern "C" void __fini();
int main(int argc, char** argv);

namespace WiiUPerf {

volatile bool g_wd_on = false;
volatile std::uint32_t g_wd_vals[8];
// Core-0 worker stages for the watchdog (pa35 freeze), written by the DSP and predict workers
// (declared extern in audio_core/hle/hle.cpp and video_core/gpu.cpp)
volatile std::uint32_t g_dsp_stage = 0, g_pred_stage = 0, g_pred_seq = 0, g_pred_since_ms = 0;
volatile std::uint32_t g_wd_vals2[8];


namespace {

constexpr int NumCores = 3;
constexpr int NumSubs = static_cast<int>(Sub::Count);
constexpr const char* SubNames[NumSubs] = {"cpu",  "svc",      "service", "gpu",     "raster",
                                           "vsh",  "transfer", "dsp",     "present", "present_wait",
                                           "gx2_compile", "gx2_submit", "gx2_wait", "readback", "gx2_upload", "gpu_wait",
                                           "gx2_fb", "gx2_tex", "gx2_pipe", "gx2_vtx", "gx2_draw", "gx2_vcopy", "gx2_vidx", "gx2_vuni", "gx2_vlut", "gx2_vflush", "gx2_vfetch", "gpu_regs", "gpu_uni", "gx2_commit"};

// ---- per-core idle: a priority-31 spinner per core only runs when nothing else does; the
// time between its loop iterations that stays below `gap` counts as idle. Started once and never
// stopped (stopping/joining hung a console in the nullDC port). ----
OSThread spinner[NumCores];
alignas(16) std::uint8_t spinner_stack[NumCores][16 * 1024];
// One writer per core (its spinner), so plain stores: 64-bit std::atomic is lock-based on the
// 750 and the spinners' ~450k adds per frame contended with the emulation thread's counters
volatile std::uint64_t idle_ticks[NumCores];
std::uint64_t idle_mark[NumCores];

volatile bool spinners_run = true;

int SpinnerMain(int core, const char**) {
    const OSTime gap = OSMicrosecondsToTicks(20);
    OSTime last = OSGetSystemTime();
    while (spinners_run) {
        const OSTime t = OSGetSystemTime();
        if (t - last < gap)
            idle_ticks[core] = idle_ticks[core] + (t - last);
        last = t;
    }
    return 0;
}

// ---- frame times: 0.5 ms bins up to 2 s ----
constexpr int Bins = 4000;
std::array<std::uint32_t, Bins + 1> hist{};
std::uint32_t hist_n = 0;
std::uint64_t frame_max = 0;
std::uint64_t last_frame = 0;

// ---- subsystem buckets ----
// 32-bit (native lwarx/stwcx.), emptied every report window (10 s = 0.6e9 ticks fits)
std::array<std::atomic<std::uint32_t>, NumSubs> sub_ticks{}; // threads other than emu/GPU
std::array<std::atomic<std::uint32_t>, NumSubs> sub_calls{};
// The emulation and GPU threads' inclusive times: one writer each, so a plain load + store (no
// lwarx/stwcx. loop: the GPU thread runs ~10 scopes per draw, p53 GPUPROF had the atomics at ~6%)
std::array<std::atomic<std::uint32_t>, NumSubs> emu_sub_ticks{}, emu_sub_calls{};
std::array<std::atomic<std::uint32_t>, NumSubs> gpu_sub_ticks{}, gpu_sub_calls{};
inline void Bump(std::atomic<std::uint32_t>& a, std::uint32_t v) {
    a.store(a.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
}
// Exclusive times per thread: written by that thread, read and emptied by Report (any thread)
std::array<std::atomic<std::uint32_t>, NumSubs> self_ticks{}; // emulation thread
OSThread* emu_thread = nullptr;
Scope* emu_top = nullptr;
std::array<std::atomic<std::uint32_t>, NumSubs> gpu_self_ticks{}; // the Init thread after SetEmuThread
OSThread* gpu_thread = nullptr;
Scope* gpu_top = nullptr;
// The sampler alarm fires on the core that sets it: set by the emulation thread itself
volatile bool sampler_pending = false;
volatile int emu_bucket = NumSubs; // active bucket on the emulation thread (for the sampler)

// ---- window ----
std::uint64_t window_start = 0;
std::uint32_t window_frame = 0;

// ---- threads ----
struct ThreadNote {
    const char* name = nullptr;
    std::atomic<std::uint32_t> cores{0};
    std::atomic<std::uint32_t> count{0};
};
std::array<ThreadNote, 16> threads;

// ---- phase 4 sampler ----
constexpr std::uint32_t Slots = 65536;
struct Table {
    std::uint32_t key[Slots];
    std::uint32_t count[Slots];
    std::uint32_t dropped;
    void Add(std::uint32_t k) {
        std::uint32_t i = (k >> 2) * 2654435761u % Slots;
        for (std::uint32_t n = 0; n < 64; n++, i = (i + 1) % Slots) {
            if (key[i] == k) {
                count[i]++;
                return;
            }
            if (!count[i]) {
                key[i] = k;
                count[i] = 1;
                return;
            }
        }
        dropped++;
    }
};
Table host_table, guest_table;
// D0: a second sampler on the GPU thread's core (started from a GPU-thread bucket, so the alarm
// fires there): host PCs of whatever runs on that core, logged as GPUPROF lines
Table gpu_host_table;
// D0 (2026-11-28): the same samples keyed by host PC and the GPU thread's active bucket at the
// time ((pc >> 2) | bucket << 26), written as Q lines to profile.txt: splits each self bucket
// (gx2_submit, gpu_regs, ...) by function after symbolizing
Table gpu_bucket_table;
// D0b: for GPU-core samples in OS code (below 0x02000000: coreinit, gx2.rpl, ...), the first
// return address in Citra code (LR, then the stack back chain), keyed like gpu_bucket_table:
// S lines in profile.txt (who takes the scheduler lock: p67 MK7 __OSUnlockScheduler 20.8%)
Table gpu_os_caller_table;
std::uint32_t gpu_samples = 0;
bool gpu_sampler_pending = false;
volatile bool gpu_sampler_on = false; // its alarm is set (StopBackground cancels it)
OSAlarm gpu_sampler_alarm;
// D0b: samples in memcpy / memset / memcmp on the GPU thread, by their caller (memcmp callers
// tagged with bit 0): who copies and compares (p58: memcpy 15.8%, memcmp 6.1% of core 2)
Table gpu_copy_caller_table;
std::uint32_t gpu_cmp_lo = 0;
std::uint32_t copy_lo[2], copy_hi[2];
bool IsCode(std::uint32_t a);
// D0d (2026-11-28): GPU-core samples in OS code by the running thread (name, priority) and its
// return chain (LR + 4 back-chain frames, any code): p70 had 25.7% at one address past
// __OSUnlockScheduler with no Citra caller. T lines (thread, pc) and V lines (thread, chain) in
// profile.txt. Interrupt context: array writes only.
constexpr std::uint32_t GpuThreadSlots = 32, ChainSlots = 2048, ChainDepth = 5;
struct GpuThreadSlot {
    const OSThread* thread;
    const char* name;
    std::int32_t priority;
};
GpuThreadSlot gpu_os_threads[GpuThreadSlots];
std::uint32_t gpu_os_thread_count = 0;
Table gpu_os_thread_table; // (slot << 26) | (pc >> 2)
struct ChainEntry {
    std::uint32_t slot, ra[ChainDepth], count;
};
ChainEntry gpu_os_chains[ChainSlots];
std::uint32_t gpu_os_chain_dropped = 0;
void NoteGpuOsSample(const OSContext* ctx, std::uint32_t pc) {
    // The interrupted thread: its saved context is the OSContext at the start of its OSThread on
    // the console; else (Cemu runs alarm callbacks on its own thread) the current thread
    const OSThread* th = reinterpret_cast<const OSThread*>(ctx);
    if (th->tag != OS_THREAD_TAG)
        th = OSGetCurrentThread();
    std::uint32_t slot = 0;
    while (slot < gpu_os_thread_count && gpu_os_threads[slot].thread != th)
        slot++;
    if (slot == gpu_os_thread_count) {
        if (slot == GpuThreadSlots)
            slot = GpuThreadSlots - 1; // last slot: all further threads
        else
            gpu_os_threads[gpu_os_thread_count++] = {th, th ? th->name : nullptr,
                                                     th ? th->priority : 0};
    }
    gpu_os_thread_table.Add((slot << 26) | (pc >> 2));
    ChainEntry e{slot, {}, 0};
    std::uint32_t lr = ctx->lr;
    if (lr & 3)
        lr = __builtin_bswap32(lr);
    e.ra[0] = lr;
    std::uint32_t sp = ctx->gpr[1];
    for (std::uint32_t d = 1; d < ChainDepth && sp >= 0x10000000 && sp < 0x50000000 && !(sp & 3); d++) {
        const std::uint32_t next = *reinterpret_cast<const std::uint32_t*>(sp);
        if (next <= sp || next >= 0x50000000 || (next & 3))
            break;
        e.ra[d] = *reinterpret_cast<const std::uint32_t*>(next + 4);
        sp = next;
    }
    std::uint32_t h = slot * 0x9E3779B1u;
    for (std::uint32_t r : e.ra)
        h = (h ^ r) * 2654435761u;
    for (std::uint32_t n = 0, i = h % ChainSlots; n < 64; n++, i = (i + 1) % ChainSlots) {
        ChainEntry& c = gpu_os_chains[i];
        if (c.count && c.slot == e.slot && std::equal(std::begin(c.ra), std::end(c.ra), e.ra)) {
            c.count++;
            return;
        }
        if (!c.count) {
            e.count = 1;
            c = e;
            return;
        }
    }
    gpu_os_chain_dropped++;
}
void GpuSamplerCallback(OSAlarm*, OSContext* ctx) {
    if (!ctx)
        return;
    std::uint32_t pc = ctx->srr0;
    if (pc & 3)
        pc = __builtin_bswap32(pc);
    gpu_host_table.Add(pc);
    gpu_samples++;
    {
        const Scope* top = gpu_top;
        const std::uint32_t bucket = top ? static_cast<std::uint32_t>(top->Bucket()) : NumSubs;
        gpu_bucket_table.Add((pc >> 2) | (bucket << 26));
        if (pc < 0x02000000) {
            std::uint32_t caller = ctx->lr;
            if (caller & 3)
                caller = __builtin_bswap32(caller);
            if (!IsCode(caller)) {
                caller = 0;
                std::uint32_t sp = ctx->gpr[1];
                for (int i = 0; i < 12 && sp >= 0x10000000 && sp < 0x50000000 && !(sp & 3); i++) {
                    const std::uint32_t next = *reinterpret_cast<const std::uint32_t*>(sp);
                    if (next <= sp || next >= 0x50000000 || (next & 3))
                        break;
                    const std::uint32_t ret = *reinterpret_cast<const std::uint32_t*>(next + 4);
                    if (IsCode(ret)) {
                        caller = ret;
                        break;
                    }
                    sp = next;
                }
            }
            gpu_os_caller_table.Add((caller >> 2) | (bucket << 26));
            NoteGpuOsSample(ctx, pc);
        }
    }
    const auto in_lib = [](std::uint32_t a) {
        return (a >= copy_lo[0] && a < copy_hi[0]) || (a >= copy_lo[1] && a < copy_hi[1]) ||
               (gpu_cmp_lo && a >= gpu_cmp_lo && a < gpu_cmp_lo + 0x400);
    };
    if (!in_lib(pc))
        return;
    const bool cmp = gpu_cmp_lo && pc >= gpu_cmp_lo && pc < gpu_cmp_lo + 0x400;
    std::uint32_t caller = ctx->lr;
    if (caller & 3)
        caller = __builtin_bswap32(caller);
    if (!IsCode(caller) || in_lib(caller)) {
        caller = 0;
        std::uint32_t sp = ctx->gpr[1];
        for (int i = 0; i < 8 && sp >= 0x10000000 && sp < 0x50000000 && !(sp & 3); i++) {
            const std::uint32_t next = *reinterpret_cast<const std::uint32_t*>(sp);
            if (next <= sp || next >= 0x50000000 || (next & 3))
                break;
            const std::uint32_t ret = *reinterpret_cast<const std::uint32_t*>(next + 4);
            if (IsCode(ret) && !in_lib(ret)) {
                caller = ret;
                break;
            }
            sp = next;
        }
    }
    gpu_copy_caller_table.Add(caller | (cmp ? 1u : 0u));
}
// Callers: for samples in OS code (C) and in memcpy/memset (M), the first return address in app
// code, from LR or the stack back chain
Table os_caller_table, copy_caller_table;
// Samples where the emulation core ran no Citra code (the emulation thread blocked): where that
// thread waits, from its saved context (valid while it is not running), first Citra frame
Table wait_table;
std::uint32_t idle_samples = 0;
std::uint32_t sub_samples[NumSubs + 1];
std::uint32_t samples = 0;
OSAlarm sampler_alarm;
const std::uint32_t* guest_pc = nullptr;
volatile std::uint32_t last_host_pc = 0; // for the watchdog
std::string profile_path;

// Citra's own text (system libraries such as gx2.rpl are loaded right after it, and a caller
// there says nothing: the stack walk goes on to the Citra function that called the library)
std::uint32_t text_lo = 0x02000000, text_hi = 0x10000000;
bool IsCode(std::uint32_t a) {
    return a >= text_lo && a < text_hi;
}

// JIT attribution (SetJitClassifier): Cpu-bucket samples split into generated code by kind,
// helpers called from region code (by the calling ARM instruction's class), and the rest
JitClassifyFn jit_classify = nullptr;
const char* const* jit_class_names = nullptr;
int jit_classes = 0;
constexpr int MaxJitClasses = 32;
std::uint32_t jit_samples = 0, jit_helper = 0, jit_helper_noclass = 0, jit_outside = 0;
std::uint32_t jit_kind[JitKindCount];
std::uint32_t jit_cls[2][MaxJitClasses]; // [0] region code of that instruction, [1] its helpers
Table jit_guest_table, jit_helper_table, jit_outside_table;
// pa3: samples by (guest thread << 24 | guest pc), the thread set per time slice by the emulator
Table jit_thread_table;
volatile std::uint32_t guest_tid_now = 0xFF;
GuestFuncFn guest_func_of = nullptr;

std::uint32_t Swapped(std::uint32_t a) {
    return (a & 3) ? __builtin_bswap32(a) : a;
}

// The region instruction a helper sample came from: LR (a leaf helper), else the first return
// address into JIT code up the back chain (a helper's LR save slot is in its caller's frame)
bool JitCaller(OSContext* ctx, int& kind, int& cls, std::uint32_t& guest) {
    if (jit_classify(Swapped(ctx->lr), kind, cls, guest))
        return true;
    std::uint32_t sp = ctx->gpr[1];
    for (int i = 0; i < 10 && sp >= 0x10000000 && sp < 0x50000000 && !(sp & 3); i++) {
        const std::uint32_t next = *reinterpret_cast<const std::uint32_t*>(sp);
        if (next <= sp || next >= 0x50000000 || (next & 3))
            break;
        if (jit_classify(*reinterpret_cast<const std::uint32_t*>(next + 4), kind, cls, guest))
            return true;
        sp = next;
    }
    return false;
}

// Body samples by the PPC instruction about to run (C4a: what fastmem would remove). The
// tier-1 memory sequence: rlwinm r6,a,22,10,29; lwzx r6,r30,r6; cmpwi r6,0; bc; [andi. r0,a,m;
// bc]; rlwinm r7,a,0,20,31; [add r6,r6,r7]; l?brx/st?brx/lbzx/stbx x,r6,r7. A stalled use shows
// on the instruction after the load, so "access" also takes the instruction after an access.
enum PpcKind { PpcLookup, PpcAlign, PpcAccess, PpcState, PpcOther, PpcKindCount };
std::uint32_t jit_ppc[PpcKindCount];
// page lookup samples by instruction: rlwinm r6, lwzx (table load), cmpwi r6, bc (null page),
// rlwinm r7 (offset), add, other
std::uint32_t jit_lookup[7];
// CPU state accesses by displacement from r31 (word index; last slot: beyond), [0] loads [1] stores
constexpr std::uint32_t StateWords = 512;
std::uint32_t jit_state[2][StateWords + 1];
// C8c: "other" body samples by PPC opcode: [primary op] for op != 31, [64 + xo] for op 31
std::uint32_t jit_other[64 + 1024];
const char* PpcOpName(std::uint32_t k) {
    switch (k) {
    case 7: return "mulli"; case 8: return "subfic"; case 10: return "cmpli"; case 11: return "cmpi";
    case 12: return "addic"; case 13: return "addic."; case 14: return "addi"; case 15: return "addis";
    case 16: return "bc"; case 18: return "b"; case 19: return "cr/bclr/bcctr"; case 20: return "rlwimi";
    case 21: return "rlwinm"; case 23: return "rlwnm"; case 24: return "ori"; case 25: return "oris";
    case 26: return "xori"; case 27: return "xoris"; case 28: return "andi."; case 29: return "andis.";
    case 32: return "lwz"; case 33: return "lwzu"; case 34: return "lbz"; case 36: return "stw";
    case 37: return "stwu"; case 38: return "stb"; case 40: return "lhz"; case 44: return "sth";
    case 48: return "lfs"; case 50: return "lfd"; case 52: return "stfs"; case 54: return "stfd";
    case 59: return "fp single"; case 63: return "fp double";
    case 64 + 0: return "cmp"; case 64 + 8: return "subfc"; case 64 + 10: return "addc";
    case 64 + 11: return "mulhwu"; case 64 + 19: return "mfcr"; case 64 + 23: return "lwzx";
    case 64 + 24: return "slw"; case 64 + 26: return "cntlzw"; case 64 + 28: return "and";
    case 64 + 32: return "cmpl"; case 64 + 40: return "subf"; case 64 + 60: return "andc";
    case 64 + 75: return "mulhw"; case 64 + 104: return "neg"; case 64 + 124: return "nor";
    case 64 + 136: return "subfe"; case 64 + 138: return "adde"; case 64 + 144: return "mtcrf";
    case 64 + 151: return "stwx"; case 64 + 200: return "subfze"; case 64 + 202: return "addze";
    case 64 + 232: return "subfme"; case 64 + 234: return "addme"; case 64 + 235: return "mullw";
    case 64 + 266: return "add"; case 64 + 316: return "xor"; case 64 + 339: return "mfspr";
    case 64 + 444: return "or"; case 64 + 467: return "mtspr"; case 64 + 512: return "mcrxr";
    case 64 + 536: return "srw"; case 64 + 792: return "sraw"; case 64 + 824: return "srawi";
    case 64 + 922: return "extsh"; case 64 + 954: return "extsb";
    default: return nullptr;
    }
}
bool PpcIsAccess(std::uint32_t w) {
    if ((w >> 26) != 31 || ((w >> 16) & 31) != 6)
        return false;
    const std::uint32_t xo = (w >> 1) & 1023;
    return xo == 534 || xo == 790 || xo == 87 || xo == 662 || xo == 918 || xo == 215;
}
int PpcKindOf(std::uint32_t w, std::uint32_t prev) {
    const std::uint32_t op = w >> 26, rd = (w >> 21) & 31, ra = (w >> 16) & 31;
    const std::uint32_t sh = (w >> 11) & 31, mb = (w >> 6) & 31, me = (w >> 1) & 31;
    const bool cmp_r6 = (prev >> 26) == 11 && ((prev >> 16) & 31) == 6 && (prev & 0xffff) == 0;
    const std::uint32_t prev_crf = (prev >> 23) & 7;
    const std::uint32_t bi = (w >> 16) & 31;
    int li = -1;
    if (op == 21 && ra == 6 && sh == 22 && mb == 10 && me == 29)
        li = 0;
    else if (op == 31 && rd == 6 && ra == 30 && ((w >> 1) & 1023) == 23)
        li = 1;
    else if (op == 11 && ra == 6 && (w & 0xffff) == 0)
        li = 2;
    else if ((op == 16 && bi == 2 && cmp_r6 && prev_crf == 0) || (op == 16 && bi == 6)) // cr0 / cr1 (jitsched)
        li = 3;
    else if (op == 21 && ra == 7 && sh == 0 && mb == 20 && me == 31)
        li = 4;
    else if (op == 31 && rd == 6 && ra == 6 && ((w >> 11) & 31) == 7 && ((w >> 1) & 1023) == 266)
        li = 5;
    if (li >= 0) {
        jit_lookup[li]++;
        return PpcLookup;
    }
    if ((op == 28 && ra == 0 && ((w & 0xffff) == 1 || (w & 0xffff) == 3)) ||
        (op == 16 && (prev >> 26) == 28 && ((prev >> 16) & 31) == 0) ||
        (op == 16 && bi == 2 && cmp_r6 && prev_crf == 1)) // jitsched: alignment branch after cmpwi cr1
        return PpcAlign;
    if (PpcIsAccess(w) || PpcIsAccess(prev))
        return PpcAccess;
    if ((op == 32 || op == 36 || op == 34 || op == 38 || op == 40 || op == 44) && ra == 31)
        return PpcState;
    return PpcOther;
}

void SampleJit(OSContext* ctx, std::uint32_t pc) {
    int kind = 0, cls = -1;
    std::uint32_t guest = 0;
    jit_samples++;
    if (jit_classify(pc, kind, cls, guest)) {
        jit_kind[kind]++;
        if (kind == JitBody && cls >= 0 && cls < MaxJitClasses) {
            jit_cls[0][cls]++;
            jit_guest_table.Add(guest);
            jit_thread_table.Add(((guest_tid_now & 0xFF) << 24) | (guest & 0xFFFFFF));
            const auto* w = reinterpret_cast<const std::uint32_t*>(pc);
            const int pk = PpcKindOf(w[0], w[-1]);
            jit_ppc[pk]++;
            if (pk == PpcOther) {
                const std::uint32_t op = w[0] >> 26;
                jit_other[op == 31 ? 64 + ((w[0] >> 1) & 1023) : op]++;
            }
            if (pk == PpcState) {
                const std::uint32_t op = w[0] >> 26, d = (w[0] & 0xffff) >> 2;
                jit_state[op == 36 || op == 38 || op == 44][d < StateWords ? d : StateWords]++;
            }
        }
        return;
    }
    if (JitCaller(ctx, kind, cls, guest)) {
        // from a body (by class), or from exit / out-of-line code (jitcold slow paths): no class
        jit_helper++;
        jit_helper_table.Add(pc);
        if (cls >= 0 && cls < MaxJitClasses)
            jit_cls[1][cls]++;
        else
            jit_helper_noclass++;
        if (guest) {
            jit_guest_table.Add(guest);
            jit_thread_table.Add(((guest_tid_now & 0xFF) << 24) | (guest & 0xFFFFFF));
        }
        return;
    }
    jit_outside++;
    jit_outside_table.Add(pc);
}

// Interrupt context on the emulation core: array writes only, no OS calls
void SamplerCallback(OSAlarm*, OSContext* ctx) {
    if (!ctx)
        return;
    std::uint32_t pc = ctx->srr0;
    // Cemu stores srr0 host-endian; a byte-swapped code address is never 4-byte aligned. (On the
    // console srr0 is right as it is, including OS code below 0x02000000.)
    if (pc & 3)
        pc = __builtin_bswap32(pc);
    host_table.Add(pc);
    last_host_pc = pc;
    const bool in_copy = (pc >= copy_lo[0] && pc < copy_hi[0]) || (pc >= copy_lo[1] && pc < copy_hi[1]);
    if (pc < 0x01800000 || in_copy) {
        std::uint32_t caller = ctx->lr;
        if (caller & 3)
            caller = __builtin_bswap32(caller);
        if (!IsCode(caller) || (caller >= copy_lo[0] && caller < copy_hi[0]) ||
            (caller >= copy_lo[1] && caller < copy_hi[1])) {
            caller = 0;
            std::uint32_t sp = ctx->gpr[1];
            for (int i = 0; i < 8 && sp >= 0x10000000 && sp < 0x50000000 && !(sp & 3); i++) {
                const std::uint32_t next = *reinterpret_cast<const std::uint32_t*>(sp);
                if (next <= sp || next >= 0x50000000 || (next & 3))
                    break;
                const std::uint32_t ret = *reinterpret_cast<const std::uint32_t*>(next + 4);
                if (IsCode(ret) && !((ret >= copy_lo[0] && ret < copy_hi[0]) ||
                                     (ret >= copy_lo[1] && ret < copy_hi[1]))) {
                    caller = ret;
                    break;
                }
                sp = next;
            }
        }
        (in_copy ? copy_caller_table : os_caller_table).Add(caller);
        if (caller == 0 && emu_thread) {
            idle_samples++;
            std::uint32_t where = emu_thread->context.lr;
            if (where & 3)
                where = __builtin_bswap32(where);
            if (!IsCode(where)) {
                where = 0;
                std::uint32_t sp = emu_thread->context.gpr[1];
                for (int i = 0; i < 12 && sp >= 0x10000000 && sp < 0x50000000 && !(sp & 3); i++) {
                    const std::uint32_t next = *reinterpret_cast<const std::uint32_t*>(sp);
                    if (next <= sp || next >= 0x50000000 || (next & 3))
                        break;
                    const std::uint32_t ret = *reinterpret_cast<const std::uint32_t*>(next + 4);
                    if (IsCode(ret)) {
                        where = ret;
                        break;
                    }
                    sp = next;
                }
            }
            wait_table.Add(where);
        }
    }
    const int bucket = emu_bucket;
    // Guest PCs only while the ARM interpreter itself runs (else they show where the game waits)
    if (guest_pc && bucket == static_cast<int>(Sub::Cpu))
        guest_table.Add(*guest_pc & ~1u);
    if (jit_classify && bucket == static_cast<int>(Sub::Cpu))
        SampleJit(ctx, pc);
    sub_samples[(bucket >= 0 && bucket <= NumSubs) ? bucket : NumSubs]++;
    samples++;
}

double Ms(std::uint64_t ticks) {
    return OSTicksToMicroseconds(ticks) / 1000.0;
}

double Percentile(double p) {
    if (!hist_n)
        return 0;
    const std::uint32_t target = static_cast<std::uint32_t>(p * hist_n);
    std::uint32_t seen = 0;
    for (int i = 0; i <= Bins; i++) {
        seen += hist[i];
        if (seen > target)
            return i * 0.5;
    }
    return Bins * 0.5;
}

} // namespace

void StartSampler();

// The time base read directly (OSGetSystemTime is an OS call; the GPU thread opens ~11k scopes a
// frame in MK7). Same tick rate; only differences of Now() are used.
std::uint64_t Now() {
    std::uint32_t hi, lo, hi2;
    do {
        asm volatile("mftbu %0" : "=r"(hi));
        asm volatile("mftb %0" : "=r"(lo));
        asm volatile("mftbu %0" : "=r"(hi2));
    } while (hi != hi2);
    return (static_cast<std::uint64_t>(hi) << 32) | lo;
}
bool g_scopes = !kRelease; // release builds: off. Battery key scopes=0: bucket timing off (its cost, A/B)
bool g_watchdog = !kRelease;
bool g_core0_off = false;
std::uint32_t g_spin_c1_us = 0, g_spin_c2_us = 0;
void Spin(std::uint32_t us) {
    if (!us)
        return;
    const std::uint64_t end = Now() + static_cast<std::uint64_t>(OSMicrosecondsToTicks(us));
    while (Now() < end) {
    }
}

Scope::Scope(Sub sub_) : sub(sub_), start(g_scopes ? Now() : 0) {
    if (!g_scopes) [[unlikely]]
        return;
    if (emu_thread && OSGetCurrentThread() == emu_thread) {
        on_emu = true;
        parent = emu_top;
        emu_top = this;
        emu_bucket = static_cast<int>(sub);
        if (sampler_pending) [[unlikely]] {
            sampler_pending = false;
            StartSampler();
        }
    } else if (gpu_thread && OSGetCurrentThread() == gpu_thread) {
        if (gpu_sampler_pending) [[unlikely]] {
            gpu_sampler_pending = false;
            OSCreateAlarm(&gpu_sampler_alarm);
            const OSTime interval = OSMicrosecondsToTicks(1000);
            OSSetPeriodicAlarm(&gpu_sampler_alarm, OSGetTime() + interval, interval,
                               GpuSamplerCallback);
            gpu_sampler_on = true;
        }
        on_gpu = true;
        parent = gpu_top;
        gpu_top = this;
    }
}

Scope::~Scope() {
    if (!g_scopes) [[unlikely]]
        return;
    const std::uint64_t elapsed = Now() - start;
    const int i = static_cast<int>(sub);
    if (on_emu) {
        Bump(emu_sub_ticks[i], static_cast<std::uint32_t>(elapsed));
        Bump(emu_sub_calls[i], 1);
        Bump(self_ticks[i], static_cast<std::uint32_t>(elapsed - children));
        if (parent)
            parent->children += elapsed;
        emu_top = parent;
        emu_bucket = parent ? static_cast<int>(parent->Bucket()) : NumSubs;
    } else if (on_gpu) {
        Bump(gpu_sub_ticks[i], static_cast<std::uint32_t>(elapsed));
        Bump(gpu_sub_calls[i], 1);
        Bump(gpu_self_ticks[i], static_cast<std::uint32_t>(elapsed - children));
        if (parent)
            parent->children += elapsed;
        gpu_top = parent;
    } else {
        sub_ticks[i].fetch_add(static_cast<std::uint32_t>(elapsed), std::memory_order_relaxed);
        sub_calls[i].fetch_add(1, std::memory_order_relaxed);
    }
}

// ---- watchdog: every 2 s one line straight to UDP (no log backend, no stdio locks), so a
// console freeze shows where the emulation thread was ----
volatile std::uint32_t frames_done = 0;
volatile bool watchdog_run = true;
const char* volatile phase = "run";
OSThread watchdog_thread;
alignas(16) std::uint8_t watchdog_stack[16 * 1024];
// Core-0 heartbeats (2026-12-08 freezes: the whole app stalled until HOME, the core-0 watchdog too): two
// threads on core 0 count every 100 ms, one at the highest app priority (0), one at the lowest (31). The watchdog
// (now on core 2) reports their counts: hi stops = core 0 held above all app threads (OS); lo stops only = core 0
// saturated by our or system threads; watchdog silent too = the whole process stalled.
extern "C" std::uint32_t wiiu_atomic64_owner();
volatile std::uint32_t hb_count[2] = {0, 0};
OSThread hb_thread[2];
alignas(16) std::uint8_t hb_stack[2][4 * 1024];
int HeartbeatMain(int i, const char**) {
    while (watchdog_run) {
        OSSleepTicks(OSMillisecondsToTicks(100));
        hb_count[i] = hb_count[i] + 1;
    }
    return 0;
}
int g_wd_core = 2; // the watchdog's core (core 0 until 2026-12-08: it stalled with core 0)

int WatchdogMain(int, const char**) {
    static const char* names[NumSubs + 1] = {"cpu",      "svc",     "service", "gpu",
                                             "raster",   "vsh",     "transfer", "dsp",
                                             "present",  "present_wait", "gx2_compile",
                                             "gx2_submit", "gx2_wait", "readback", "gx2_upload",
                                             "gpu_wait", "gx2_fb", "gx2_tex", "gx2_pipe",
                                             "gx2_vtx", "gx2_draw", "gx2_vcopy", "gx2_vidx", "gx2_vuni", "gx2_vlut", "gx2_vflush", "gx2_vfetch", "gpu_regs", "gpu_uni", "none"};
    std::uint32_t last_frames = frames_done;
    int stuck_s = 0;
    std::uint32_t last_hb[2] = {hb_count[0], hb_count[1]};
    char line[200];
    while (watchdog_run) {
        OSSleepTicks(OSMillisecondsToTicks(2000));
        const std::uint32_t f = frames_done;
        stuck_s = f == last_frames ? stuck_s + 2 : 0;
        last_frames = f;
        const int b = emu_bucket;
        const std::uint32_t gpc = guest_pc ? *guest_pc : 0;
        const int n = std::snprintf(line, sizeof(line),
                                    "[citra wd] %s frame=%u bucket=%s guest_pc=%08X host_pc=%08X%s",
                                    phase, static_cast<unsigned>(f),
                                    names[(b >= 0 && b <= NumSubs) ? b : NumSubs],
                                    static_cast<unsigned>(gpc),
                                    static_cast<unsigned>(last_host_pc),
                                    stuck_s >= 6 ? " (stuck)" : "");
        if (n > 0)
            udplog_raw(line, n);
        if (stuck_s >= 4) {
            // pa35 freeze: where the two core-0 workers are (DSP 0 idle / 1 frame / 2 output;
            // predict 0 idle / 1 job: item, ms since the job started)
            const std::uint32_t now_ms = static_cast<std::uint32_t>(OSTicksToMilliseconds(OSGetSystemTime()));
            const int k = std::snprintf(line, sizeof(line), "[citra wd] core0 dsp stage %u; predict stage %u item %u for %u ms",
                                        unsigned(g_dsp_stage), unsigned(g_pred_stage), unsigned(g_pred_seq),
                                        g_pred_stage ? unsigned(now_ms - g_pred_since_ms) : 0u);
            if (k > 0)
                udplog_raw(line, k);
        }
        {
            // core-0 heartbeats since the last line (20 = core 0 ran both on time)
            const std::uint32_t h0 = hb_count[0], h1 = hb_count[1];
            if (stuck_s >= 4 || h0 - last_hb[0] < 15 || h1 - last_hb[1] < 15) {
                const int k = std::snprintf(line, sizeof(line), "[citra wd] core0 heartbeat hi=%u lo=%u (of 20)",
                                            unsigned(h0 - last_hb[0]), unsigned(h1 - last_hb[1]));
                if (k > 0)
                    udplog_raw(line, k);
            }
            if (stuck_s >= 4 || h0 == last_hb[0]) {
                // hi heartbeat thread: still WAITING (asleep past its 100 ms) = no timer interrupts on core 0
                // (interrupts off there); READY = core 0 runs something above priority 0 (system); and who
                // holds the 64-bit atomic spin lock (interrupts off while held)
                const OSThread& t = hb_thread[0];
                const int k = std::snprintf(line, sizeof(line),
                                            "[citra wd] core0 hb thread state=%u srr0=%08X lr=%08X; atomic64 lock=%08X (emu %08X gpu %08X)",
                                            unsigned(t.state), unsigned(t.context.srr0), unsigned(t.context.lr),
                                            unsigned(wiiu_atomic64_owner()),
                                            unsigned(reinterpret_cast<std::uintptr_t>(emu_thread)),
                                            unsigned(reinterpret_cast<std::uintptr_t>(gpu_thread)));
                if (k > 0)
                    udplog_raw(line, k);
            }
            last_hb[0] = h0;
            last_hb[1] = h1;
        }
        if (g_wd_on) {
            const int k = std::snprintf(line, sizeof(line),
                                        "[citra wd] fm %08X %08X %08X %08X %08X %08X %08X %08X",
                                        unsigned(g_wd_vals[0]), unsigned(g_wd_vals[1]),
                                        unsigned(g_wd_vals[2]), unsigned(g_wd_vals[3]),
                                        unsigned(g_wd_vals[4]), unsigned(g_wd_vals[5]),
                                        unsigned(g_wd_vals[6]), unsigned(g_wd_vals[7]));
            if (k > 0)
                udplog_raw(line, k);
            if (g_wd_vals2[0] | g_wd_vals2[2]) {
                const int k2 = std::snprintf(line, sizeof(line),
                                             "[citra wd] fm2 %08X %08X %08X %08X %08X %08X %08X %08X",
                                             unsigned(g_wd_vals2[0]), unsigned(g_wd_vals2[1]),
                                             unsigned(g_wd_vals2[2]), unsigned(g_wd_vals2[3]),
                                             unsigned(g_wd_vals2[4]), unsigned(g_wd_vals2[5]),
                                             unsigned(g_wd_vals2[6]), unsigned(g_wd_vals2[7]));
                if (k2 > 0)
                    udplog_raw(line, k2);
            }
        }
        // Stuck: where the emulation and GPU threads are (their saved context is valid while they
        // are blocked; symbolize the addresses with the kit's elf)
        if (stuck_s == 6 || (stuck_s > 6 && stuck_s % 60 == 0)) {
            for (int t = 0; t < 2; t++) {
                OSThread* const th = t == 0 ? emu_thread : gpu_thread;
                if (!th)
                    continue;
                const std::uint32_t pc = th->context.srr0, lr = th->context.lr;
                std::uint32_t sp = th->context.gpr[1];
                int m = std::snprintf(line, sizeof(line), "[citra wd] stuck %s pc=%08X lr=%08X chain",
                                      t == 0 ? "emu" : "gpu", static_cast<unsigned>(pc),
                                      static_cast<unsigned>(lr));
                for (int i = 0; i < 10 && m > 0 && m < 180 && sp >= 0x10000000 && sp < 0x50000000 &&
                                !(sp & 3);
                     i++) {
                    const std::uint32_t next = *reinterpret_cast<const std::uint32_t*>(sp);
                    if (next <= sp || next >= 0x50000000 || (next & 3))
                        break;
                    const std::uint32_t ret = *reinterpret_cast<const std::uint32_t*>(next + 4);
                    m += std::snprintf(line + m, sizeof(line) - m, " %08X", static_cast<unsigned>(ret));
                    sp = next;
                }
                if (m > 0)
                    udplog_raw(line, std::min<int>(m, sizeof(line) - 1));
            }
        }
    }
    return 0;
}

void StartWatchdog() {
    for (int i = 0; i < 2; i++) {
        if (OSCreateThread(&hb_thread[i], HeartbeatMain, i, nullptr, hb_stack[i] + sizeof(hb_stack[i]),
                           sizeof(hb_stack[i]), i == 0 ? 0 : 31,
                           OS_THREAD_ATTRIB_AFFINITY_CPU0 | OS_THREAD_ATTRIB_DETACHED)) {
            OSSetThreadName(&hb_thread[i], i == 0 ? "wd heartbeat hi" : "wd heartbeat lo");
            OSResumeThread(&hb_thread[i]);
        }
    }
    const OSThreadAttributes wd_aff = g_wd_core == 1   ? OS_THREAD_ATTRIB_AFFINITY_CPU1
                                      : g_wd_core == 0 ? OS_THREAD_ATTRIB_AFFINITY_CPU0
                                                       : OS_THREAD_ATTRIB_AFFINITY_CPU2;
    if (OSCreateThread(&watchdog_thread, WatchdogMain, 0, nullptr,
                       watchdog_stack + sizeof(watchdog_stack), sizeof(watchdog_stack), 10,
                       static_cast<OSThreadAttributes>(wd_aff | OS_THREAD_ATTRIB_DETACHED))) {
        OSSetThreadName(&watchdog_thread, "perf watchdog");
        OSResumeThread(&watchdog_thread);
    }
}

bool opt_spinners = true, opt_sampler = true;
std::uint32_t g_spin_mask = 7; // spinmask (pa32, bet X): which cores get an idle spinner (bit per core)
std::uint32_t opt_start_frame = 600;
std::uint32_t opt_slow_ms = 0; // slowms
bool background_started = false, background_stopped = false;
std::uint64_t spinners_since = 0; // Now() when the spinners started (busy % before that = n/a)
std::uint64_t spinners_until = 0; // Now() when they stopped (0 = still running)

void SetSlowFrameMs(std::uint32_t ms) {
    opt_slow_ms = ms;
}

void SetOptions(bool spinners, bool sampler, std::uint32_t start_frame) {
    opt_spinners = spinners;
    opt_sampler = sampler;
    opt_start_frame = start_frame;
}

// Spinners and sampler start late (after the game's boot, sound init included): in the nullDC
// port, priority-31 spinners running through boot hung the console right after its sound core
// started, and Citra froze in SM3DL right after DSP init with them running from load.
void StartSampler() {
    OSCreateAlarm(&sampler_alarm);
    const OSTime interval = OSMicrosecondsToTicks(1000);
    OSSetPeriodicAlarm(&sampler_alarm, OSGetTime() + interval, interval, SamplerCallback);
}

void StartBackground() {
    background_started = true;
    static const std::uint32_t affinity[NumCores] = {OS_THREAD_ATTRIB_AFFINITY_CPU0,
                                                     OS_THREAD_ATTRIB_AFFINITY_CPU1,
                                                     OS_THREAD_ATTRIB_AFFINITY_CPU2};
    for (int c = 0; c < NumCores && opt_spinners; c++) {
        if (!((g_spin_mask >> c) & 1))
            continue;
        if (!OSCreateThread(&spinner[c], SpinnerMain, c, nullptr,
                            spinner_stack[c] + sizeof(spinner_stack[c]), sizeof(spinner_stack[c]),
                            31, affinity[c] | OS_THREAD_ATTRIB_DETACHED)) {
            LOG_ERROR(Frontend, "perf: idle spinner {} not started", c);
            continue;
        }
        OSSetThreadName(&spinner[c], "perf idle");
        OSResumeThread(&spinner[c]);
    }
    // The alarm fires on the core that sets it: this one (the emulation core)
    if (opt_sampler) {
        // memcpy/memset sample ranges (newlib's are well under 1 KB)
        copy_lo[0] = reinterpret_cast<std::uintptr_t>(&std::memcpy);
        copy_lo[1] = reinterpret_cast<std::uintptr_t>(&std::memset);
        for (int i = 0; i < 2; i++)
            copy_hi[i] = copy_lo[i] + 0x400;
        gpu_cmp_lo = reinterpret_cast<std::uintptr_t>(&std::memcmp);
        if (OSGetCurrentThread() == emu_thread)
            StartSampler();
        else
            sampler_pending = true; // the emulation thread's next bucket starts it
        gpu_sampler_pending = gpu_thread != nullptr; // the GPU thread's next bucket starts its own
    }
    for (int c = 0; c < NumCores; c++)
        idle_mark[c] = idle_ticks[c];
    spinners_since = Now();
    LOG_INFO(Frontend, "perf: background started at frame {} (idle spinners {}, sampler {})",
             hist_n, opt_spinners ? "on cores 0-2" : "off", opt_sampler ? "on" : "off");
}

void StopBackground() {
    if (!background_started || background_stopped)
        return;
    background_stopped = true;
    spinners_until = Now();
    if (opt_sampler)
        OSCancelAlarm(&sampler_alarm);
    gpu_sampler_pending = false;
    if (gpu_sampler_on) {
        gpu_sampler_on = false;
        OSCancelAlarm(&gpu_sampler_alarm);
    }
    spinners_run = false; // the spinners leave their loop and end (detached, never joined)
    OSSleepTicks(OSMillisecondsToTicks(5));
}

void Init() {
    text_lo = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&main)) & 0xfff00000u;
    text_hi = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&__fini)) + 0x100;
    emu_thread = OSGetCurrentThread();
    window_start = last_frame = Now();
    NoteThread("emu");
    if (g_watchdog)
        StartWatchdog();
    LOG_INFO(Frontend, "perf: instrumentation on (main on core {}; spinners/sampler from frame {})",
             OSGetCoreId(), opt_start_frame);
    if (opt_start_frame == 0)
        StartBackground();
}

void Shutdown() {
    StopBackground();
}

void StopWatchdog() {
    watchdog_run = false;
}

void SetPhase(const char* name) {
    if constexpr (kRelease)
        return; // release builds: no watchdog phase markers
    phase = name;
    char line[96];
    const int n = std::snprintf(line, sizeof(line), "[citra wd] phase %s", name);
    if (n > 0)
        udplog_raw(line, n);
}

void SetProfilePath(const char* path) {
    profile_path = path;
}

void SetGuestPc(const std::uint32_t* pc) {
    guest_pc = pc;
}

void SetGuestThread(std::uint32_t tid) {
    guest_tid_now = tid;
}
void SetGuestFuncOf(GuestFuncFn fn) {
    guest_func_of = fn;
}

void SetJitClassifier(JitClassifyFn fn, const char* const* class_names, int classes) {
    jit_class_names = class_names;
    jit_classes = std::min(classes, MaxJitClasses);
    jit_classify = fn;
}

static std::vector<std::pair<std::uint32_t, std::uint32_t>> Sorted(const Table& t);

// JITSAMP lines: the Cpu bucket's samples by where they ran (shares of the Cpu bucket)
static void DumpJit() {
    if (!jit_classify || !jit_samples)
        return;
    const double t = 100.0 / jit_samples;
    static const char* const kinds[JitKindCount] = {"entry", "body", "exits", "dispatcher", "tier2", "area"};
    std::uint32_t in_code = 0;
    std::string k;
    for (int i = 0; i < JitKindCount; i++) {
        in_code += jit_kind[i];
        k += fmt::format(" {}={:.1f}%", kinds[i], t * jit_kind[i]);
    }
    LOG_INFO(Frontend,
             "JITSAMP cpu-bucket samples={}: generated code {:.1f}% ({}), helpers called from region "
             "code {:.1f}% (from exit / out-of-line code {:.1f}%), outside regions {:.1f}% (dyncom, lookup, "
             "compile, OS: JITSAMP out)",
             jit_samples, t * in_code, k.substr(1), t * jit_helper, t * jit_helper_noclass, t * jit_outside);
    std::vector<std::pair<std::uint32_t, int>> order;
    for (int c = 0; c < jit_classes; c++)
        if (jit_cls[0][c] + jit_cls[1][c])
            order.emplace_back(jit_cls[0][c] + jit_cls[1][c], c);
    std::sort(order.rbegin(), order.rend());
    std::string line;
    for (const auto& [n, c] : order)
        line += fmt::format(" {}={:.1f}+{:.1f}", jit_class_names[c], t * jit_cls[0][c], t * jit_cls[1][c]);
    LOG_INFO(Frontend, "JITSAMP by ARM class (region code + its helpers, % of cpu bucket):{}", line);
    LOG_INFO(Frontend,
             "JITSAMP body by PPC instruction (% of cpu bucket): page lookup={:.1f}% align check={:.1f}% "
             "access (+ next)={:.1f}% cpu state ld/st={:.1f}% other={:.1f}%",
             t * jit_ppc[PpcLookup], t * jit_ppc[PpcAlign], t * jit_ppc[PpcAccess], t * jit_ppc[PpcState],
             t * jit_ppc[PpcOther]);
    LOG_INFO(Frontend,
             "JITSAMP page lookup by instruction (% of cpu bucket): rlwinm={:.1f} lwzx={:.1f} cmpwi={:.1f} "
             "bc={:.1f} offset={:.1f} add={:.1f}",
             t * jit_lookup[0], t * jit_lookup[1], t * jit_lookup[2], t * jit_lookup[3],
             t * jit_lookup[4], t * jit_lookup[5]);
    {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> v;
        for (std::uint32_t i = 0; i < 64 + 1024; i++)
            if (jit_other[i])
                v.emplace_back(jit_other[i], i);
        std::sort(v.rbegin(), v.rend());
        std::string l;
        for (std::size_t i = 0; i < v.size() && i < 24; i++) {
            const char* name = PpcOpName(v[i].second);
            l += name ? fmt::format(" {}:{:.1f}", name, t * v[i].first)
                      : fmt::format(" {}{}:{:.1f}", v[i].second < 64 ? "op" : "x31/",
                                    v[i].second < 64 ? v[i].second : v[i].second - 64, t * v[i].first);
        }
        LOG_INFO(Frontend, "JITSAMP body other by PPC opcode (% of cpu bucket):{}", l);
    }
    for (int st = 0; st < 2; st++) {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> v;
        for (std::uint32_t i = 0; i <= StateWords; i++)
            if (jit_state[st][i])
                v.emplace_back(jit_state[st][i], i * 4);
        std::sort(v.rbegin(), v.rend());
        std::string l;
        for (std::size_t i = 0; i < v.size() && i < 24; i++)
            l += fmt::format(" +{}:{:.1f}", v[i].second, t * v[i].first);
        LOG_INFO(Frontend, "JITSAMP cpu state {} by offset from r31 (% of cpu bucket):{}", st ? "stores" : "loads", l);
    }
    auto top = [&](const Table& tab, const char* what, std::size_t most) {
        const auto v = Sorted(tab);
        std::string l;
        for (std::size_t i = 0; i < v.size() && i < most; i++) {
            l += fmt::format(" {:08X}:{:.1f}", v[i].second, t * v[i].first);
            if (i % 10 == 9 || i + 1 == std::min(v.size(), most)) {
                LOG_INFO(Frontend, "JITSAMP {}{}", what, l);
                l.clear();
            }
        }
    };
    top(jit_outside_table, "out", 30);
    top(jit_helper_table, "helper", 20);
    top(jit_guest_table, "guest", 20);
    if (guest_func_of) { // pa3: guest functions per guest thread (% of the cpu bucket)
        std::unordered_map<std::uint64_t, std::uint32_t> by_func;
        std::unordered_map<std::uint32_t, std::uint32_t> by_thread;
        for (const auto& [n, k] : Sorted(jit_thread_table)) {
            const std::uint32_t tid = k >> 24, pc = k & 0xFFFFFF;
            const std::uint32_t f = guest_func_of(pc);
            by_func[(std::uint64_t{tid} << 32) | f] += n;
            by_thread[tid] += n;
        }
        std::string l;
        for (const auto& [tid, n] : by_thread)
            l += fmt::format(" t{}:{:.1f}", tid, t * n);
        LOG_INFO(Frontend, "GUESTFUNC samples by guest thread (% of cpu bucket):{}", l);
        std::vector<std::pair<std::uint32_t, std::uint64_t>> v;
        for (const auto& [k, n] : by_func)
            v.emplace_back(n, k);
        std::sort(v.rbegin(), v.rend());
        l.clear();
        for (std::size_t i = 0; i < v.size() && i < 40; i++) {
            l += fmt::format(" t{}:{:x}:{:.1f}", static_cast<std::uint32_t>(v[i].second >> 32),
                             static_cast<std::uint32_t>(v[i].second), t * v[i].first);
            if (i % 10 == 9 || i + 1 == std::min<std::size_t>(v.size(), 40)) {
                LOG_INFO(Frontend, "GUESTFUNC top functions (thread:function:%):{}", l);
                l.clear();
            }
        }
    }
}

static std::vector<std::pair<std::uint32_t, std::uint32_t>> Sorted(const Table& t) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> v;
    for (std::uint32_t i = 0; i < Slots; i++)
        if (t.count[i])
            v.emplace_back(t.count[i], t.key[i]);
    std::sort(v.rbegin(), v.rend());
    return v;
}

static void DumpProfile() {
    if (!samples)
        return;
    std::string subs;
    for (int i = 0; i <= NumSubs; i++)
        if (sub_samples[i])
            subs += fmt::format(" {}={:.1f}%", i < NumSubs ? SubNames[i] : "none",
                                100.0 * sub_samples[i] / samples);
    LOG_INFO(Frontend, "PROF samples={} idle={} host_dropped={} guest_dropped={} in-bucket{}", samples,
             idle_samples, host_table.dropped, guest_table.dropped, subs);
    {
        // Where the emulation thread waits (idle samples), top 8
        const auto waits = Sorted(wait_table);
        std::string line;
        for (std::size_t i = 0; i < waits.size() && i < 8; i++)
            line += fmt::format(" {:08X}:{}", waits[i].second, waits[i].first);
        LOG_INFO(Frontend, "PROF wait{}", line);
    }
    const auto host = Sorted(host_table);
    const auto guest = Sorted(guest_table);
    std::string line;
    for (std::size_t i = 0; i < std::min<std::size_t>(host.size(), 30); i++) {
        line += fmt::format(" {:08X}:{:.1f}", host[i].second, 100.0 * host[i].first / samples);
        if (i % 10 == 9) {
            LOG_INFO(Frontend, "PROF host{}", line);
            line.clear();
        }
    }
    if (!line.empty())
        LOG_INFO(Frontend, "PROF host{}", line);
    line.clear();
    for (std::size_t i = 0; i < std::min<std::size_t>(guest.size(), 20); i++) {
        line += fmt::format(" {:08X}:{:.1f}", guest[i].second, 100.0 * guest[i].first / samples);
        if (i % 10 == 9) {
            LOG_INFO(Frontend, "PROF guest{}", line);
            line.clear();
        }
    }
    if (!line.empty())
        LOG_INFO(Frontend, "PROF guest{}", line);
    if (gpu_samples) {
        const auto gpu = Sorted(gpu_host_table);
        line.clear();
        for (std::size_t i = 0; i < std::min<std::size_t>(gpu.size(), 400); i++) { // pa4: wide for offline grouping
            line += fmt::format(" {:08X}:{:.2f}", gpu[i].second, 100.0 * gpu[i].first / gpu_samples);
            if (i % 10 == 9) {
                LOG_INFO(Frontend, "GPUPROF host{}", line);
                line.clear();
            }
        }
        if (!line.empty())
            LOG_INFO(Frontend, "GPUPROF host{}", line);
        LOG_INFO(Frontend, "GPUPROF samples={} dropped={}", gpu_samples, gpu_host_table.dropped);
        const auto callers = Sorted(gpu_copy_caller_table);
        line.clear();
        for (std::size_t i = 0; i < std::min<std::size_t>(callers.size(), 60); i++) {
            line += fmt::format(" {}{:08X}:{:.2f}", (callers[i].second & 1) ? "cmp@" : "cpy@",
                                callers[i].second & ~1u, 100.0 * callers[i].first / gpu_samples);
            if (i % 6 == 5) {
                LOG_INFO(Frontend, "GPUPROF copy/compare callers (% of GPU-thread samples){}", line);
                line.clear();
            }
        }
        if (!line.empty())
            LOG_INFO(Frontend, "GPUPROF copy/compare callers (% of GPU-thread samples){}", line);
    }
    DumpJit();
    if (profile_path.empty())
        return;
    if (std::FILE* f = std::fopen(profile_path.c_str(), "w")) {
        std::fprintf(f, "# samples %u\n# host pc count\n", samples);
        for (const auto& [count, pc] : host)
            std::fprintf(f, "H %08X %u\n", pc, count);
        for (const auto& [count, pc] : guest)
            std::fprintf(f, "G %08X %u\n", pc, count);
        for (const Table* t : {&os_caller_table, &copy_caller_table, &wait_table})
            for (std::uint32_t i = 0; i < Slots; i++)
                if (t->count[i])
                    std::fprintf(f, "%c %08X %u\n",
                                 t == &os_caller_table ? 'C' : t == &copy_caller_table ? 'M' : 'W',
                                 t->key[i], t->count[i]);
        // JIT attribution: guest PCs of region code + helpers (J), helper host PCs (X), host PCs
        // outside regions in the Cpu bucket (O): symbolize X and O like H
        for (const auto& [c, k] : Sorted(jit_guest_table))
            std::fprintf(f, "J %08X %u\n", k, c);
        for (const auto& [c, k] : Sorted(jit_helper_table))
            std::fprintf(f, "X %08X %u\n", k, c);
        for (const auto& [c, k] : Sorted(jit_outside_table))
            std::fprintf(f, "O %08X %u\n", k, c);
        // D0: GPU-thread core samples by bucket and host PC (Q <bucket name> <pc> <count>)
        if (gpu_samples) {
            std::fprintf(f, "# gpu samples %u\n", gpu_samples);
            for (const auto& [c, k] : Sorted(gpu_bucket_table)) {
                const std::uint32_t b = k >> 26;
                std::fprintf(f, "Q %s %08X %u\n", b < NumSubs ? SubNames[b] : "none",
                             (k & 0x03FFFFFF) << 2, c);
            }
            for (const auto& [c, k] : Sorted(gpu_os_caller_table)) {
                const std::uint32_t b = k >> 26;
                std::fprintf(f, "S %s %08X %u\n", b < NumSubs ? SubNames[b] : "none",
                             (k & 0x03FFFFFF) << 2, c);
            }
            // D0d: U <slot> <priority> <name>, T <slot> <pc> <count>, V <slot> <count> <ra x5>
            for (std::uint32_t s = 0; s < gpu_os_thread_count; s++) {
                const char* n = gpu_os_threads[s].name;
                std::fprintf(f, "U %u %d %s%s\n", s, static_cast<int>(gpu_os_threads[s].priority),
                             n ? n : "(unnamed)", gpu_os_threads[s].thread == gpu_thread ? " [gpu]" : "");
            }
            for (const auto& [c, k] : Sorted(gpu_os_thread_table))
                std::fprintf(f, "T %u %08X %u\n", k >> 26, (k & 0x03FFFFFF) << 2, c);
            for (const ChainEntry& e : gpu_os_chains)
                if (e.count)
                    std::fprintf(f, "V %u %u %08X %08X %08X %08X %08X\n", e.slot, e.count, e.ra[0],
                                 e.ra[1], e.ra[2], e.ra[3], e.ra[4]);
            if (gpu_os_chain_dropped)
                std::fprintf(f, "# V dropped %u\n", gpu_os_chain_dropped);
        }
        std::fclose(f);
        LOG_INFO(Frontend, "PROF tables written to {}", profile_path);
    }
}

void NoteThread(const char* name) {
    const std::uint32_t core_bit = 1u << OSGetCoreId();
    for (auto& t : threads) {
        if (t.name == name || (t.name && std::strcmp(t.name, name) == 0)) {
            t.cores.fetch_or(core_bit, std::memory_order_relaxed);
            t.count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    for (auto& t : threads) {
        if (!t.name) {
            t.name = name;
            t.cores.fetch_or(core_bit, std::memory_order_relaxed);
            t.count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

void SetEmuThread() {
    OSThread* const self = OSGetCurrentThread();
    if (self == emu_thread)
        return;
    gpu_thread = emu_thread;
    emu_thread = self;
    NoteThread("emu-thread");
    LOG_INFO(Frontend, "perf: emulation thread on core {}; the Init thread's buckets are the GPU thread's",
             OSGetCoreId());
}

// Slow frames (>= 60 ms and >= 1.5x the recent average, up to 40 per run): which buckets took the time in that
// frame, from the inclusive bucket totals since the previous frame end (both threads)
volatile std::uint32_t report_epoch = 0;
void SlowFrame(std::uint64_t dt) {
    static std::array<std::uint32_t, NumSubs> mark{};
    static std::uint32_t epoch_seen = 0;
    static int logged = 0;
    static double average = 0.0; // recent frame time, ms
    const double ms = Ms(dt);
    const bool slow = opt_slow_ms ? ms >= opt_slow_ms
                                  : average > 0.0 && ms >= 60.0 && ms >= 1.5 * average;
    average = average > 0.0 ? average * 0.9 + std::min(ms, 4.0 * average) * 0.1 : ms;
    std::array<std::uint32_t, NumSubs> cur;
    for (int i = 0; i < NumSubs; i++)
        cur[i] = sub_ticks[i].load(std::memory_order_relaxed) +
                 emu_sub_ticks[i].load(std::memory_order_relaxed) +
                 gpu_sub_ticks[i].load(std::memory_order_relaxed);
    const std::uint32_t epoch = report_epoch;
    if (logged < (opt_slow_ms ? 300 : 40) && epoch == epoch_seen && slow) {
        std::array<std::pair<std::uint32_t, int>, NumSubs> d;
        for (int i = 0; i < NumSubs; i++)
            d[i] = {cur[i] - mark[i], i};
        std::sort(d.begin(), d.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::string text;
        for (int k = 0; k < 8 && Ms(d[k].first) >= 1.0; k++)
            text += fmt::format(" {}={:.1f}", SubNames[d[k].second], Ms(d[k].first));
        LOG_INFO(Frontend, "SLOWFRAME frame={} ms={:.1f}:{}", frames_done, Ms(dt), text);
        logged++;
    }
    mark = cur;
    epoch_seen = epoch;
}

void FrameEnd() {
    if constexpr (kRelease)
        return; // release builds: no instrumentation
    frames_done++;
    if (!background_started && frames_done >= opt_start_frame && opt_start_frame)
        StartBackground();
    const std::uint64_t now = Now();
    const std::uint64_t dt = now - last_frame;
    last_frame = now;
    const int bin = std::min<std::uint64_t>(OSTicksToMicroseconds(dt) / 500, Bins);
    hist[bin]++;
    hist_n++;
    frame_max = std::max(frame_max, dt);
    SlowFrame(dt);
}

// UDP lines are cut at about 270 characters: long reports go out in numbered chunks
void LogChunks(const char* tag, const char* what, const std::string& items, const std::string& tail = {}) {
    std::string line;
    int part = 1;
    std::size_t pos = 0;
    while (pos < items.size()) {
        std::size_t next = items.find(' ', pos + 1);
        if (next == std::string::npos)
            next = items.size();
        if (!line.empty() && line.size() + (next - pos) > 180) {
            LOG_INFO(Frontend, "{} {}[{}]{}", tag, what, part++, line);
            line.clear();
        }
        line += items.substr(pos, next - pos);
        pos = next;
    }
    LOG_INFO(Frontend, "{} {}[{}]{}{}", tag, what, part, line, tail);
}

void Report(std::uint32_t frame, bool final) {
    if constexpr (kRelease)
        return; // release builds: no PERF reports
    const std::uint64_t now = Now();
    const std::uint64_t wall = std::max<std::uint64_t>(now - window_start, 1);
    const std::uint32_t frames = frame - window_frame;
    const char* tag = final ? "PERF-END" : "PERF";

    // Busy % over the part of the window the spinners covered (they start late and stop before
    // the final report)
    const std::uint64_t span_begin = std::max(window_start, spinners_since);
    const std::uint64_t span_end = background_stopped ? spinners_until : now;
    const bool spinning = opt_spinners && background_started && span_end > span_begin &&
                          Ms(span_end - span_begin) >= 1000.0;
    std::string cores = spinning ? fmt::format(" cores({:.1f}s)", Ms(span_end - span_begin) / 1000.0)
                                 : std::string(" cores=n/a");
    for (int c = 0; c < NumCores; c++) {
        const std::uint64_t idle = idle_ticks[c] - idle_mark[c];
        idle_mark[c] += idle;
        if (!spinning)
            continue;
        const double busy =
            100.0 * (1.0 - std::min(1.0, double(idle) / double(span_end - span_begin)));
        cores += fmt::format(" core{}={:.0f}%", c, busy);
    }
    {
        std::uintptr_t pcs[8];
        std::uint32_t counts[8], total = 0;
        const int n = wiiu_atomic64_top(pcs, counts, 8, &total);
        std::string top;
        for (int i = 0; i < n; i++)
            top += fmt::format(" {:08x}:{}", pcs[i], counts[i]);
        LOG_INFO(Frontend, "{} atomic64 calls={} ({:.0f}/frame) top{}", tag, total,
                 frames ? double(total) / frames : 0.0, top);
    }
    const struct mallinfo mi = mallinfo();
    LOG_INFO(Frontend, "{} frame={} frames={} wall={:.1f}s fps={:.2f}{} heap_used={}MB", tag,
             frame, frames, Ms(wall) / 1000.0, frames * 1000.0 / Ms(wall), cores,
             mi.uordblks >> 20);
    LOG_INFO(Frontend, "{} frame_ms p50={:.1f} p90={:.1f} p99={:.1f} max={:.1f}", tag,
             Percentile(0.5), Percentile(0.9), Percentile(0.99), Ms(frame_max));
    {
        // Frame-time histogram (ms edges; 0.5 ms bins underneath)
        static constexpr int Edges[] = {16, 17, 18, 20, 25, 30, 35, 40, 50, 100};
        std::string text;
        int from = 0;
        for (int e : Edges) {
            std::uint32_t n = 0;
            for (int b = from; b < e * 2; b++)
                n += hist[b];
            text += fmt::format(" <{}:{}", e, n);
            from = e * 2;
        }
        std::uint32_t rest = 0;
        for (int b = from; b <= Bins; b++)
            rest += hist[b];
        LOG_INFO(Frontend, "{} frame_hist{} more:{}", tag, text, rest);
    }

    report_epoch = report_epoch + 1;
    std::string subs;
    for (int i = 0; i < NumSubs; i++) {
        const std::uint64_t ticks = std::uint64_t{sub_ticks[i].exchange(0)} +
                                    emu_sub_ticks[i].exchange(0) + gpu_sub_ticks[i].exchange(0);
        const std::uint32_t calls =
            sub_calls[i].exchange(0) + emu_sub_calls[i].exchange(0) + gpu_sub_calls[i].exchange(0);
        if (!calls)
            continue;
        subs += fmt::format(" {}={:.2f}ms/f({:.0f}%,{}c)", SubNames[i],
                            frames ? Ms(ticks) / frames : 0.0, 100.0 * Ms(ticks) / Ms(wall),
                            calls);
    }
    LogChunks(tag, "incl", subs);

    // Exclusive time on the emulation thread: the self times plus "other" (frontend loop,
    // logging, waits outside any bucket) add up to 100% of the window
    std::string self;
    std::uint64_t self_sum = 0;
    for (int i = 0; i < NumSubs; i++) {
        const std::uint64_t ticks = self_ticks[i].exchange(0);
        self_sum += ticks;
        if (ticks)
            self += fmt::format(" {}={:.1f}%", SubNames[i], 100.0 * Ms(ticks) / Ms(wall));
    }
    LogChunks(tag, "self", self,
              fmt::format(" other={:.1f}%", 100.0 * (1.0 - std::min(1.0, double(self_sum) / double(wall)))));
    if (gpu_thread) {
        std::string gself;
        std::uint64_t gsum = 0;
        for (int i = 0; i < NumSubs; i++) {
            const std::uint64_t ticks = gpu_self_ticks[i].exchange(0);
            gsum += ticks;
            if (ticks)
                gself += fmt::format(" {}={:.1f}%", SubNames[i], 100.0 * Ms(ticks) / Ms(wall));
        }
        LogChunks(tag, "gpu-self", gself,
                  fmt::format(" idle/other={:.1f}%", 100.0 * (1.0 - std::min(1.0, double(gsum) / double(wall)))));
    }

    std::string ts;
    for (auto& t : threads) {
        if (!t.name)
            continue;
        std::string mask;
        for (int c = 0; c < NumCores; c++)
            if (t.cores.load() & (1u << c))
                mask += std::to_string(c);
        ts += fmt::format(" {}:core{}", t.name, mask);
    }
    LOG_INFO(Frontend, "{} threads{}", tag, ts);

    if (final)
        DumpProfile();

    hist.fill(0);
    hist_n = 0;
    frame_max = 0;
    window_start = now;
    window_frame = frame;
}

} // namespace WiiUPerf

#endif
