// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Profiler background work: per-core idle spinners and the emulation-core PC sampler (phase 4),
// plus Init / Shutdown and the options.

#ifdef __WIIU__

#include <cstring>
#include <coreinit/core.h>
#include "common/logging/log.h"
#include "common/wiiu/perf_internal.h"

extern "C" void __fini();
int main(int argc, char** argv);

namespace WiiUPerf {

namespace detail {

volatile std::uint64_t idle_ticks[NumCores];
std::uint64_t idle_mark[NumCores];
Table host_table, guest_table;
// Callers: for samples in OS code (C) and in memcpy/memset (M), the first return address in app
// code, from LR or the stack back chain
Table os_caller_table, copy_caller_table;
// Samples where the emulation core ran no Azahar code (the emulation thread blocked): where that
// thread waits, from its saved context (valid while it is not running), first Azahar frame
Table wait_table;
std::uint32_t idle_samples = 0;
std::uint32_t sub_samples[NumSubs + 1];
std::uint32_t samples = 0;
volatile bool sampler_pending = false;
const std::uint32_t* guest_pc = nullptr;
volatile std::uint32_t last_host_pc = 0;
std::string profile_path;
std::uint32_t copy_lo[2], copy_hi[2];
bool opt_spinners = true;
std::uint32_t opt_start_frame = 600;
bool background_started = false, background_stopped = false;
std::uint64_t spinners_since = 0; // Now() when the spinners started (busy % before that = n/a)
std::uint64_t spinners_until = 0; // Now() when they stopped (0 = still running)

namespace {
// ---- per-core idle: a priority-31 spinner per core only runs when nothing else does; the
// time between its loop iterations that stays below `gap` counts as idle. Started once and never
// stopped (stopping/joining hung a console in the nullDC port). ----
OSThread spinner[NumCores];
alignas(16) std::uint8_t spinner_stack[NumCores][16 * 1024];
volatile bool spinners_run = true;
OSAlarm sampler_alarm;
bool opt_sampler = true;
// Azahar's own text (system libraries such as gx2.rpl are loaded right after it, and a caller
// there says nothing: the stack walk goes on to the Azahar function that called the library)
std::uint32_t text_lo = 0x02000000, text_hi = 0x10000000;

int SpinnerMain(int core, const char**) {
    const OSTime gap = OSMicrosecondsToTicks(20);
    OSTime last = OSGetSystemTime();
    while (spinners_run) {
        const OSTime t = OSGetSystemTime();
        // One writer per core (its spinner), so plain stores: 64-bit std::atomic is lock-based on the
        // 750 and the spinners' ~450k adds per frame contended with the emulation thread's counters
        if (t - last < gap)
            idle_ticks[core] = idle_ticks[core] + (t - last);
        last = t;
    }
    return 0;
}

bool InCopy(std::uint32_t a) {
    return (a >= copy_lo[0] && a < copy_hi[0]) || (a >= copy_lo[1] && a < copy_hi[1]);
}

// The first return address in app code (not in memcpy / memset) up the back chain, else 0
std::uint32_t AppCaller(const OSContext* ctx) {
    std::uint32_t caller = ctx->lr;
    if (caller & 3)
        caller = __builtin_bswap32(caller);
    if (IsCode(caller) && !InCopy(caller))
        return caller;
    std::uint32_t sp = ctx->gpr[1];
    for (int i = 0; i < 8 && sp >= 0x10000000 && sp < 0x50000000 && !(sp & 3); i++) {
        const std::uint32_t next = *reinterpret_cast<const std::uint32_t*>(sp);
        if (next <= sp || next >= 0x50000000 || (next & 3))
            break;
        const std::uint32_t ret = *reinterpret_cast<const std::uint32_t*>(next + 4);
        if (IsCode(ret) && !InCopy(ret))
            return ret;
        sp = next;
    }
    return 0;
}

// Where the blocked emulation thread waits: its saved LR, else the first app frame
std::uint32_t EmuWaitSite() {
    std::uint32_t where = emu_thread->context.lr;
    if (where & 3)
        where = __builtin_bswap32(where);
    if (IsCode(where))
        return where;
    std::uint32_t sp = emu_thread->context.gpr[1];
    for (int i = 0; i < 12 && sp >= 0x10000000 && sp < 0x50000000 && !(sp & 3); i++) {
        const std::uint32_t next = *reinterpret_cast<const std::uint32_t*>(sp);
        if (next <= sp || next >= 0x50000000 || (next & 3))
            break;
        const std::uint32_t ret = *reinterpret_cast<const std::uint32_t*>(next + 4);
        if (IsCode(ret))
            return ret;
        sp = next;
    }
    return 0;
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
    const bool in_copy = InCopy(pc);
    if (pc < 0x01800000 || in_copy) {
        const std::uint32_t caller = AppCaller(ctx);
        (in_copy ? copy_caller_table : os_caller_table).Add(caller);
        if (caller == 0 && emu_thread) {
            idle_samples++;
            wait_table.Add(EmuWaitSite());
        }
    }
    const int bucket = emu_bucket;
    // Guest PCs only while the ARM interpreter itself runs (else they show where the game waits)
    if (guest_pc && bucket == static_cast<int>(Sub::Cpu))
        guest_table.Add(*guest_pc & ~1u);
    const int slot = (bucket >= 0 && bucket <= NumSubs) ? bucket : NumSubs;
    sub_samples[slot]++;
    samples++;
}

void StartSpinners() {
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
}

void StopBackground() {
    if (!background_started || background_stopped)
        return;
    background_stopped = true;
    spinners_until = Now();
    if (opt_sampler)
        OSCancelAlarm(&sampler_alarm);
    spinners_run = false; // the spinners leave their loop and end (detached, never joined)
    OSSleepTicks(OSMillisecondsToTicks(5));
}
} // namespace

bool IsCode(std::uint32_t a) {
    return a >= text_lo && a < text_hi;
}

// Spinners and sampler start late (after the game's boot, sound init included): in the nullDC
// port, priority-31 spinners running through boot hung the console right after its sound core
// started, and Azahar froze in SM3DL right after DSP init with them running from load.
void StartSampler() {
    OSCreateAlarm(&sampler_alarm);
    const OSTime interval = OSMicrosecondsToTicks(1000);
    OSSetPeriodicAlarm(&sampler_alarm, OSGetTime() + interval, interval, SamplerCallback);
}

void StartBackground() {
    background_started = true;
    StartSpinners();
    // The alarm fires on the core that sets it: this one (the emulation core)
    if (opt_sampler) {
        // memcpy/memset sample ranges (newlib's are well under 1 KB)
        copy_lo[0] = reinterpret_cast<std::uintptr_t>(&std::memcpy);
        copy_lo[1] = reinterpret_cast<std::uintptr_t>(&std::memset);
        for (int i = 0; i < 2; i++)
            copy_hi[i] = copy_lo[i] + 0x400;
        if (OSGetCurrentThread() == emu_thread)
            StartSampler();
        else
            sampler_pending = true; // the emulation thread's next bucket starts it
    }
    for (int c = 0; c < NumCores; c++)
        idle_mark[c] = idle_ticks[c];
    spinners_since = Now();
    LOG_INFO(Frontend, "perf: background started at frame {} (idle spinners {}, sampler {})",
             hist_n, opt_spinners ? "on cores 0-2" : "off", opt_sampler ? "on" : "off");
}

} // namespace detail

using namespace detail;

std::uint32_t g_spin_mask = 7; // spinmask (pa32, bet X): which cores get an idle spinner (bit per core)

void SetOptions(bool spinners, bool sampler, std::uint32_t start_frame) {
    opt_spinners = spinners;
    opt_sampler = sampler;
    opt_start_frame = start_frame;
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

void SetProfilePath(const char* path) {
    profile_path = path;
}

void SetGuestPc(const std::uint32_t* pc) {
    guest_pc = pc;
}

} // namespace WiiUPerf

#endif
