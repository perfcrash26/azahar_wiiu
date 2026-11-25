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

namespace {

constexpr int NumCores = 3;
constexpr int NumSubs = static_cast<int>(Sub::Count);
constexpr const char* SubNames[NumSubs] = {"cpu",  "svc",      "service", "gpu",     "raster",
                                           "vsh",  "transfer", "dsp",     "present", "present_wait",
                                           "gx2_compile", "gx2_submit", "gx2_wait", "readback", "gx2_upload", "gpu_wait",
                                           "gx2_fb", "gx2_tex", "gx2_pipe", "gx2_vtx", "gx2_draw", "gx2_vcopy", "gx2_vidx", "gx2_vuni", "gx2_vlut", "gx2_vflush", "gx2_vfetch", "gpu_regs", "gpu_uni"};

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
std::array<std::atomic<std::uint32_t>, NumSubs> sub_ticks{};
std::array<std::atomic<std::uint32_t>, NumSubs> sub_calls{};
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
// Callers: for samples in OS code (C) and in memcpy/memset (M), the first return address in app
// code, from LR or the stack back chain
Table os_caller_table, copy_caller_table;
// Samples where the emulation core ran no Citra code (the emulation thread blocked): where that
// thread waits, from its saved context (valid while it is not running), first Citra frame
Table wait_table;
std::uint32_t idle_samples = 0;
std::uint32_t copy_lo[2], copy_hi[2];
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

std::uint64_t Now() {
    return OSGetSystemTime();
}

Scope::Scope(Sub sub_) : sub(sub_), start(Now()) {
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
        on_gpu = true;
        parent = gpu_top;
        gpu_top = this;
    }
}

Scope::~Scope() {
    const std::uint64_t elapsed = Now() - start;
    const int i = static_cast<int>(sub);
    sub_ticks[i].fetch_add(static_cast<std::uint32_t>(elapsed), std::memory_order_relaxed);
    sub_calls[i].fetch_add(1, std::memory_order_relaxed);
    if (on_emu) {
        self_ticks[i].fetch_add(static_cast<std::uint32_t>(elapsed - children),
                                std::memory_order_relaxed);
        if (parent)
            parent->children += elapsed;
        emu_top = parent;
        emu_bucket = parent ? static_cast<int>(parent->Bucket()) : NumSubs;
    } else if (on_gpu) {
        gpu_self_ticks[i].fetch_add(static_cast<std::uint32_t>(elapsed - children),
                                    std::memory_order_relaxed);
        if (parent)
            parent->children += elapsed;
        gpu_top = parent;
    }
}

// ---- watchdog: every 2 s one line straight to UDP (no log backend, no stdio locks), so a
// console freeze shows where the emulation thread was ----
volatile std::uint32_t frames_done = 0;
volatile bool watchdog_run = true;
const char* volatile phase = "run";
OSThread watchdog_thread;
alignas(16) std::uint8_t watchdog_stack[16 * 1024];

int WatchdogMain(int, const char**) {
    static const char* names[NumSubs + 1] = {"cpu",      "svc",     "service", "gpu",
                                             "raster",   "vsh",     "transfer", "dsp",
                                             "present",  "present_wait", "gx2_compile",
                                             "gx2_submit", "gx2_wait", "readback", "gx2_upload",
                                             "gpu_wait", "gx2_fb", "gx2_tex", "gx2_pipe",
                                             "gx2_vtx", "gx2_draw", "gx2_vcopy", "gx2_vidx", "gx2_vuni", "gx2_vlut", "gx2_vflush", "gx2_vfetch", "gpu_regs", "gpu_uni", "none"};
    std::uint32_t last_frames = frames_done;
    int stuck_s = 0;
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
    if (OSCreateThread(&watchdog_thread, WatchdogMain, 0, nullptr,
                       watchdog_stack + sizeof(watchdog_stack), sizeof(watchdog_stack), 10,
                       OS_THREAD_ATTRIB_AFFINITY_CPU0 | OS_THREAD_ATTRIB_DETACHED)) {
        OSSetThreadName(&watchdog_thread, "perf watchdog");
        OSResumeThread(&watchdog_thread);
    }
}

bool opt_spinners = true, opt_sampler = true;
std::uint32_t opt_start_frame = 600;
bool background_started = false, background_stopped = false;
std::uint64_t spinners_since = 0; // Now() when the spinners started (busy % before that = n/a)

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

void StopBackground() {
    if (!background_started || background_stopped)
        return;
    background_stopped = true;
    if (opt_sampler)
        OSCancelAlarm(&sampler_alarm);
    spinners_run = false; // the spinners leave their loop and end (detached, never joined)
    OSSleepTicks(OSMillisecondsToTicks(5));
}

void Init() {
    text_lo = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&main)) & 0xfff00000u;
    text_hi = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&__fini)) + 0x100;
    emu_thread = OSGetCurrentThread();
    window_start = last_frame = Now();
    NoteThread("emu");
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
    const bool slow = average > 0.0 && ms >= 60.0 && ms >= 1.5 * average;
    average = average > 0.0 ? average * 0.9 + std::min(ms, 4.0 * average) * 0.1 : ms;
    std::array<std::uint32_t, NumSubs> cur;
    for (int i = 0; i < NumSubs; i++)
        cur[i] = sub_ticks[i].load(std::memory_order_relaxed);
    const std::uint32_t epoch = report_epoch;
    if (logged < 40 && epoch == epoch_seen && slow) {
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
    const std::uint64_t now = Now();
    const std::uint64_t wall = std::max<std::uint64_t>(now - window_start, 1);
    const std::uint32_t frames = frame - window_frame;
    const char* tag = final ? "PERF-END" : "PERF";

    const bool spinning = opt_spinners && background_started && !background_stopped &&
                          spinners_since <= Now() - wall;
    std::string cores = spinning ? "" : " cores=n/a";
    for (int c = 0; c < NumCores && spinning; c++) {
        const std::uint64_t idle = idle_ticks[c] - idle_mark[c];
        idle_mark[c] += idle;
        const double busy = 100.0 * (1.0 - std::min(1.0, double(idle) / double(wall)));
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

    report_epoch = report_epoch + 1;
    std::string subs;
    for (int i = 0; i < NumSubs; i++) {
        const std::uint64_t ticks = sub_ticks[i].exchange(0);
        const std::uint32_t calls = sub_calls[i].exchange(0);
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
