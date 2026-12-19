// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The feature keys applied to Azahar's settings and to the Wii U modules, before the game loads.
// Keys owned by other modules are applied by their own ApplyKeys (GX2, the JIT, the GPU thread);
// the rest are read here until the keys registry takes them over (wiiu/KEYS-DESIGN.md).

#include <chrono>
#include <cstdlib>
#include <coreinit/codegen.h>
#include <coreinit/core.h>
#include "audio_core/hle/hle.h"
#include "audio_core/wiiu_ax_sink.h"
#include "azahar_wiiu/app/app.h"
#include "azahar_wiiu/battery/battery.h"
#include "azahar_wiiu/output/gx2_output.h"
#include "azahar_wiiu/storage/settings.h"
#include "common/wiiu/udplog.h"
#include "common/file_util.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "common/wiiu/perf.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/skyeye_common/armstate.h"
#include "core/core.h"
#include "core/hle/kernel/process.h"
#include "core/hle/service/gsp/gsp_gpu.h"
#include "core/hle/service/ir/ir_user.h"
#include "core/hle/service/service.h"
#include "core/memory.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"
#include "video_core/wiiu/vsh/vertex_workers.h"
#include "video_core/renderer_gx2/keys.h"
#include "video_core/renderer_gx2/core/renderer_gx2.h"

namespace AudioCore { // dsp_interface.cpp
extern std::string wiiu_audio_dump_path;
} // namespace AudioCore
extern bool wiiu_entropy_fixed; // compat/entropy.cpp
extern int wiiu_fs_delay_pct;   // fs/file.cpp
extern int gpu_present_angle, gpu_present_flip; // output/emu_window_wiiu.cpp

namespace App {

using AppStorage::Key;
using AppStorage::KeyNum;
using AppStorage::KeyOn;

namespace {
bool fastmem_key = false;

// Battery runs repeat exactly: fixed clock (2000-01-01), tick counter and entropy
void ApplyDeterministic() {
    auto& values = Settings::values;
    values.init_clock = Settings::InitClock::FixedTime;
    values.init_ticks_type = Settings::InitTicks::Fixed;
    values.init_ticks_override = 0;
    // Async HLE work (file reads etc.) otherwise measures host time to time the wake-up
    values.deterministic_async_operations = true;
    values.async_fs_operations = false;
    wiiu_entropy_fixed = true;
    LOG_INFO(Frontend, "Deterministic: fixed clock, ticks and entropy; synchronous HLE I/O");
}

// The frame limiter, file resizing and the fixed emulator settings
void ApplyFrontendSettings() {
    auto& values = Settings::values;
    // framelimit=<percent>: Citra's frame limiter (100 by default; 0 = off). It sleeps
    // whenever emulated time gets ahead, though the console runs MK7 well below full speed
    if (!Key("framelimit").empty())
        values.frame_limit.SetValue(std::atof(Key("framelimit").c_str()));
    // noresize (default 1): files grow by writing zeros. wut's ftruncate seeks to the new length
    // first, which fails past the end of a file on the console (Pokemon OR's first-run extdata:
    // "the SD card couldn't be recognized"), and Cemu's Linux host FS asserts on it.
    // noresize=0: ftruncate (A/B)
    FileUtil::g_resize_by_writing = KeyOn("noresize", true);
    if (!Key("limitlag").empty())
        Core::FrameLimiter::max_lag_override =
            std::chrono::milliseconds(std::atoi(Key("limitlag").c_str()));
    values.use_cpu_jit = false;
    values.use_shader_jit = false;
    values.is_new_3ds = false;
    // AX audio without SDL, SDL2 audio with it; noaudio=1 turns it off
    values.output_type = KeyOn("noaudio", false) ? AudioCore::SinkType::Null
#ifdef CITRA_WIIU_GX2_FRONTEND
                         : GX2Output::Active()       ? AudioCore::SinkType::WiiUAX
#endif
                                                     : AudioCore::SinkType::SDL2;
    values.layout_option = Settings::LayoutOption::LargeScreen;
    values.use_vsync = false;
    for (const auto& service_module : Service::service_module_map) {
        values.lle_modules.emplace(service_module.name, false);
    }
}

// HLE services and memory: GSP interrupt delays (A/B), the Circle Pad Pro, the dspasync join log
void ApplyHleKeys() {
    Memory::g_dsp_log = KeyOn("dspjoinlog", false);     // pa26: what triggers each dspasync join
    Service::GSP::g_irq_extra_ns = 1000ull * std::strtoull(Key("irqdelay", "0").c_str(), nullptr, 10); // pa32 bet G
    Service::IR::g_circle_pad_pro = KeyOn("cpp", false); // Circle Pad Pro attached (ir:USER)
    // cpudata E21 (timing tolerance): every non-VBlank GPU interrupt N guest instructions later
    Service::GSP::g_irq_extra_cycles = std::strtoull(Key("irqdelayi", "0").c_str(), nullptr, 10);
}

// The DSP and AX output: async DSP on core 0, double-buffered results, AX core and priorities
void ApplyAudioKeys() {
    // dspasync=1: audio frames computed on core 0, exact (the guest waits on any DSP access)
    AudioCore::g_dsp_async = KeyOn("dspasync", true);
    AudioCore::g_dsp_inline = KeyOn("dspinline", false); // BB4 A/B
    AudioCore::g_dsp_spin = KeyOn("dspspin", false);     // BB4 A/B
    // pa7/pa8: AX (and its interrupt thread) on core 0, off the GPU thread's core: MK7 +5.1..5.9%,
    // NSMB2 -1.2%, exact, no playback underruns. axcore=2: as before
    AudioCore::g_ax_core = static_cast<int>(std::strtol(Key("axcore", WiiUPerf::g_core0_off ? "2" : "0").c_str(), nullptr, 10));
    AudioCore::g_dsp_prio = static_cast<int>(std::strtol(Key("dspprio", "15").c_str(), nullptr, 10)); // pa8 A/B
    AudioCore::g_dsp_early = static_cast<int>(std::strtol(Key("dspearly", "0").c_str(), nullptr, 10)); // pa28 design B
    AudioCore::g_dsp_dbuf = KeyOn("dspdbuf", true); // design D: double-buffered results (timing change)
}
} // namespace

void ApplyDefaultSettings() {
    // GX2 renderer (renderer=software for the reference renderer)
    const bool gx2 = Key("renderer", "gx2") == "gx2";
    Settings::values.graphics_api = gx2 ? Settings::GraphicsAPI::GX2 : Settings::GraphicsAPI::Software;
    GX2::ApplyKeys(AppStorage::Keys(), gx2, Battery::Active());
    GX2Output::g_release_blank = KeyOn("relblank", false);
    ApplyFrontendSettings();
    wiiu_fs_delay_pct = std::atoi(Key("fsdelay", "100").c_str());
    ARMul_State::g_exclusive_check = KeyOn("exclusive", true); // LDREX/STREX as before: exclusive=0
    if (Battery::Active() && Battery::Flag("deterministic", true))
        ApplyDeterministic();
}

void ApplyStartupKeys(bool split) {
    // GPU present (GX2): the screens go from GPU surfaces straight to the TV/GamePad (default;
    // gx2present=0 copies them through emulated memory)
    {
        const bool on = KeyOn("gx2present", true);
        GX2::RendererGX2::SetGpuPresent(on);
        if (on)
            LOG_INFO(Frontend, "GX2 GPU present on (angle {}, flip {})", gpu_present_angle,
                     gpu_present_flip);
    }
    // core0off (2026-12-08 core-0 stalls): our worker threads on core 2 instead of core 0 (read before any start)
    WiiUPerf::g_core0_off = KeyOn("core0off", false);
    // Parallel vertex shading on the cores without the PICA work (vsthreads=N, default 2).
    // vstgpucore=N overrides the PICA core the helpers avoid (A/B runs)
    {
        const u32 helpers = KeyNum("vsthreads", 2);
        u32 gpu_core = split ? 2 : 1;
        if (!Key("vstgpucore").empty())
            gpu_core = KeyNum("vstgpucore", 0) % 3;
        Pica::VertexWorkers::Start(helpers, gpu_core);
    }
    LOG_INFO(Frontend, "Renderer: {}", static_cast<int>(Settings::values.graphics_api.GetValue()) == 3 ? "GX2" : "software");
    // audio_dump=1 writes the DSP output to <SD folder>/audio.raw (s16 stereo, BE)
    if (KeyOn("audio_dump", false))
        AudioCore::wiiu_audio_dump_path = AppStorage::HomePath("audio.raw");
}

void ApplyCpuKeys(bool split) {
    // P3 GPU thread: gputhread=1 (the split turns it on with the JIT).
    // P4 ARM JIT (default; jit=0 for dyncom). Its code runs only on the codegen core: on the
    // console that is core 1, so the emulation thread goes there and the GPU thread is on when
    // this thread is elsewhere (the split puts it on core 2)
    bool gputhread = KeyOn("gputhread", false);
    ArmJitPPC::ApplyKeys(AppStorage::Keys());
    // p113: fastmem + dspasync on, MK7 play +2.6% (steady +3.9%), NSMB2 +1.7%, video and audio
    // hashes identical
    fastmem_key = KeyOn("fastmem", true); // C4: guest memory window (console; Cemu: off)
    Kernel::g_fm_layout = KeyOn("fmlayout", true); // C4: 128 KB-aligned code/stack placement
    ArmJitPPC::g_trace = udplog_raw;
    if (ArmJitPPC::g_enabled) {
        const u32 codegen_core = OSGetCodegenCore();
        gputhread = codegen_core != OSGetCoreId();
        EmuThread::core = codegen_core;
        LOG_INFO(Frontend, "ARM JIT on: codegen core {}, main core {}, GPU thread {}",
                 codegen_core, OSGetCoreId(), gputhread ? "on" : "off");
    } else if (split) {
        EmuThread::core = 1; // this thread is on core 2
    }
    if (split)
        LOG_INFO(Frontend, "gx2core2: SDL/GX2/GPU work on core {}, ProcUI on core 1, emulation on core {}",
                 OSGetCoreId(), EmuThread::core);
    VideoCore::GpuThread::ApplyKeys(AppStorage::Keys(), gputhread);
    ApplyHleKeys();
    ApplyAudioKeys();
}

bool FastmemKey() {
    return fastmem_key;
}

} // namespace App
