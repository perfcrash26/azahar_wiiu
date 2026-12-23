// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Watchdog (kept diag tool): every 2 s one line straight to UDP (no log backend, no stdio locks), so
// a console freeze shows where the emulation thread was; core-0 heartbeats; phase markers.

#ifdef __WIIU__

#include <algorithm>
#include "common/wiiu/perf_internal.h"

// azahar_wiiu/compat/atomic64.cpp: the thread holding the 64-bit atomics' lock
extern "C" std::uint32_t wiiu_atomic64_owner();

namespace WiiUPerf {

volatile bool g_wd_on = false;
volatile std::uint32_t g_wd_vals[8];
// Core-0 worker stages for the watchdog (pa35 freeze), written by the DSP and predict workers
// (declared extern in audio_core/hle/hle.cpp and video_core/gpu.cpp)
volatile std::uint32_t g_dsp_stage = 0, g_pred_stage = 0, g_pred_seq = 0, g_pred_since_ms = 0;
volatile std::uint32_t g_wd_vals2[8];

namespace detail {

namespace {
volatile bool watchdog_run = true;
const char* volatile phase = "run";
OSThread watchdog_thread;
alignas(16) std::uint8_t watchdog_stack[16 * 1024];
// Core-0 heartbeats (2026-12-08 freezes: the whole app stalled until HOME, the core-0 watchdog too): two
// threads on core 0 count every 100 ms, one at the highest app priority (0), one at the lowest (31). The watchdog
// (now on core 2) reports their counts: hi stops = core 0 held above all app threads (OS); lo stops only = core 0
// saturated by our or system threads; watchdog silent too = the whole process stalled.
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
} // namespace

namespace {
char line[200];

void Send(int n) {
    if (n > 0)
        udplog_raw(line, n);
}

std::uint32_t NowMs() {
    return static_cast<std::uint32_t>(OSTicksToMilliseconds(OSGetSystemTime()));
}

// The status line: phase, frame, bucket, guest / host PC, fastmem and FS counters
void LogStatus(std::uint32_t frame, int stuck_s) {
    static const char* names[NumSubs + 1] = {"cpu",      "svc",     "service", "gpu",
                                             "raster",   "vsh",     "transfer", "dsp",
                                             "present",  "present_wait", "gx2_compile",
                                             "gx2_submit", "gx2_wait", "readback", "gx2_upload",
                                             "gpu_wait", "gx2_fb", "gx2_tex", "gx2_pipe",
                                             "gx2_vtx", "gx2_draw", "gx2_vcopy", "gx2_vidx", "gx2_vuni", "gx2_vlut", "gx2_vflush", "gx2_vfetch", "gpu_regs", "gpu_uni", "gx2_commit", "gpu_idle", "gx2_sync", "gpu_item", "y2r", "y2r_flush", "none"};
    const int b = emu_bucket;
    const std::uint32_t gpc = guest_pc ? *guest_pc : 0;
    char fs_now[48] = "";
    if (const std::uint32_t since = g_fs_since_ms)
        std::snprintf(fs_now, sizeof(fs_now), " FSREAD %ums %uB core%u", unsigned(NowMs() - since),
                      unsigned(g_fs_bytes), unsigned(g_fs_core));
    const int n = std::snprintf(line, sizeof(line),
                       "[azahar wd] %s frame=%u bucket=%s guest_pc=%08X host_pc=%08X fm=%u/%u/%u flt=%u fs=%u/%uKB max%ums%s%s",
                       phase, static_cast<unsigned>(frame),
                       names[(b >= 0 && b <= NumSubs) ? b : NumSubs],
                       static_cast<unsigned>(gpc),
                       static_cast<unsigned>(last_host_pc),
                       unsigned(g_fm_maps), unsigned(g_fm_unmaps), unsigned(g_fm_rebuilds), unsigned(g_fm_faults),
                       unsigned(g_fs_reads), unsigned(g_fs_kb), unsigned(g_fs_max_ms), fs_now,
                       stuck_s >= 6 ? " (stuck)" : "");
    g_fs_max_ms = 0;
    Send(n);
}

// pa35 freeze: where the two core-0 workers are (DSP 0 idle / 1 frame / 2 output; predict 0 idle /
// 1 job: item, ms since the job started)
void LogCore0Workers() {
    Send(std::snprintf(line, sizeof(line), "[azahar wd] core0 dsp stage %u; predict stage %u item %u for %u ms",
                       unsigned(g_dsp_stage), unsigned(g_pred_stage), unsigned(g_pred_seq),
                       g_pred_stage ? unsigned(NowMs() - g_pred_since_ms) : 0u));
}

// Core-0 heartbeats since the last line (20 = core 0 ran both on time)
void LogHeartbeats(int stuck_s, std::uint32_t last_hb[2]) {
    const std::uint32_t h0 = hb_count[0], h1 = hb_count[1];
    if (stuck_s >= 4 || h0 - last_hb[0] < 15 || h1 - last_hb[1] < 15)
        Send(std::snprintf(line, sizeof(line), "[azahar wd] core0 heartbeat hi=%u lo=%u (of 20)",
                           unsigned(h0 - last_hb[0]), unsigned(h1 - last_hb[1])));
    if (stuck_s >= 4 || h0 == last_hb[0]) {
        // hi heartbeat thread: still WAITING (asleep past its 100 ms) = no timer interrupts on core 0
        // (interrupts off there); READY = core 0 runs something above priority 0 (system); and who
        // holds the 64-bit atomic spin lock (interrupts off while held)
        const OSThread& t = hb_thread[0];
        Send(std::snprintf(line, sizeof(line),
                           "[azahar wd] core0 hb thread state=%u srr0=%08X lr=%08X; atomic64 lock=%08X (emu %08X gpu %08X)",
                           unsigned(t.state), unsigned(t.context.srr0), unsigned(t.context.lr),
                           unsigned(wiiu_atomic64_owner()),
                           unsigned(reinterpret_cast<std::uintptr_t>(emu_thread)),
                           unsigned(reinterpret_cast<std::uintptr_t>(gpu_thread))));
    }
    last_hb[0] = h0;
    last_hb[1] = h1;
}

// g_wd_on (fastmem debug): the fm / fm2 values
void LogFastmemValues() {
    Send(std::snprintf(line, sizeof(line), "[azahar wd] fm %08X %08X %08X %08X %08X %08X %08X %08X",
                       unsigned(g_wd_vals[0]), unsigned(g_wd_vals[1]), unsigned(g_wd_vals[2]),
                       unsigned(g_wd_vals[3]), unsigned(g_wd_vals[4]), unsigned(g_wd_vals[5]),
                       unsigned(g_wd_vals[6]), unsigned(g_wd_vals[7])));
    if (g_wd_vals2[0] | g_wd_vals2[2])
        Send(std::snprintf(line, sizeof(line), "[azahar wd] fm2 %08X %08X %08X %08X %08X %08X %08X %08X",
                           unsigned(g_wd_vals2[0]), unsigned(g_wd_vals2[1]), unsigned(g_wd_vals2[2]),
                           unsigned(g_wd_vals2[3]), unsigned(g_wd_vals2[4]), unsigned(g_wd_vals2[5]),
                           unsigned(g_wd_vals2[6]), unsigned(g_wd_vals2[7])));
}

// Stuck: where the emulation and GPU threads are (their saved context is valid while they are
// blocked; symbolize the addresses with the kit's elf)
void LogStuckChains() {
    for (int t = 0; t < 2; t++) {
        OSThread* const th = t == 0 ? emu_thread : gpu_thread;
        if (!th)
            continue;
        const std::uint32_t pc = th->context.srr0, lr = th->context.lr;
        std::uint32_t sp = th->context.gpr[1];
        int m = std::snprintf(line, sizeof(line), "[azahar wd] stuck %s pc=%08X lr=%08X chain",
                              t == 0 ? "emu" : "gpu", static_cast<unsigned>(pc), static_cast<unsigned>(lr));
        for (int i = 0; i < 10 && m > 0 && m < 180 && sp >= 0x10000000 && sp < 0x50000000 && !(sp & 3);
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

int WatchdogMain(int, const char**) {
    std::uint32_t last_frames = frames_done;
    int stuck_s = 0;
    std::uint32_t last_hb[2] = {hb_count[0], hb_count[1]};
    while (watchdog_run) {
        OSSleepTicks(OSMillisecondsToTicks(2000));
        const std::uint32_t f = frames_done;
        stuck_s = f == last_frames ? stuck_s + 2 : 0;
        last_frames = f;
        LogStatus(f, stuck_s);
        if (stuck_s >= 4)
            LogCore0Workers();
        LogHeartbeats(stuck_s, last_hb);
        if (g_wd_on)
            LogFastmemValues();
        if (stuck_s == 6 || (stuck_s > 6 && stuck_s % 60 == 0))
            LogStuckChains();
    }
    return 0;
}
} // namespace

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

} // namespace detail

void StopWatchdog() {
    detail::watchdog_run = false;
}

void SetPhase(const char* name) {
    if constexpr (kRelease)
        return; // release builds: no watchdog phase markers
    detail::phase = name;
    char line[96];
    const int n = std::snprintf(line, sizeof(line), "[azahar wd] phase %s", name);
    if (n > 0)
        udplog_raw(line, n);
}

} // namespace WiiUPerf

#endif
