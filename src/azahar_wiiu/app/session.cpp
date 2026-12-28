// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstdlib>
#include <exception>
#include <vector>
#include <sys/stat.h>
#include <fmt/format.h>
#include "azahar_wiiu/app/session.h"
#include "azahar_wiiu/battery/battery.h"
#include "azahar_wiiu/battery/input_script.h"
#include "azahar_wiiu/diag/measure.h"
#include "azahar_wiiu/diag/run_watch.h"
#include "azahar_wiiu/input/input_wiiu.h"
#include "azahar_wiiu/output/gx2_output.h"
#include "azahar_wiiu/storage/settings.h"
#include "azahar_wiiu/storage/states.h"
#include "azahar_wiiu/ui/ui.h"
#include "common/logging/log.h"
#include "common/wiiu/home.h"
#include "common/scm_rev.h"
#include "common/wiiu/perf.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/fastmem/fastmem.h"
#include "core/core.h"
#include "core/loader/loader.h"
#include "core/memory.h"
#include "core/wiiu/waitskip/waitskip.h"
#include "core/hw/y2r.h"
#include "core/hw/y2r_prof.h"
#include "video_core/wiiu/diag/reg_census.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"
#include "video_core/wiiu/vsh/vertex_workers.h"
#include "video_core/renderer_gx2/pixel/shader_cache.h"

namespace AudioCore { // dsp_interface.cpp
extern u64 wiiu_audio_frames;
extern u64 wiiu_audio_nonzero;
} // namespace AudioCore

namespace App {

using AppStorage::Key;
using AppStorage::KeyOn;

namespace {
u32 BatteryNum(const char* key) {
    return static_cast<u32>(std::atoi(Battery::Get(key).c_str()));
}
} // namespace

Session::Session(Core::System& system_, const Launch& launch_)
    : system(system_), launch(launch_), path(AppStorage::FindApplication(launch_.argc, launch_.argv)),
      // "tv_both" shows both screens on the TV (playing without the GamePad)
      window(system_, KeyOn("tv_both", false)) {}

int Session::Run() {
    SetUpWindow();
    ApplyCpuKeys(launch.split);
    Measure::Configure();
    if (path.empty()) {
        LOG_CRITICAL(Frontend, "No game: none picked, or none in {}games/", AppStorage::HomePath());
        ret = 1;
        status = "LOADFAIL";
    } else if (launch.battery && !Battery::SeedError().empty()) {
        LOG_CRITICAL(Frontend, "seedhome copy failed: {}", Battery::SeedError());
        ret = 1;
        status = "SEEDFAIL";
    } else {
        LoadAndRun();
    }
    Finish();
    return ret;
}

// Input script, battery checkpoints and the play window
void Session::SetUpWindow() {
    const std::string script = Battery::Active()
                                   ? (Battery::Get("input").empty()
                                          ? std::string{}
                                          : AppStorage::ContentPath(Battery::Get("input")))
                                   : AppStorage::SettingFile("input.txt");
    if (!script.empty())
        InputScript::Load(script);
    stop_frame = BatteryNum("frames");
    window.SetCheckpoints(Battery::Frames("hash"), stop_frame);
    window.SetPlayWindow(BatteryNum("ffwd"), BatteryNum("play_from"));
}

void Session::LoadAndRun() {
    if (!LoadGame()) {
        ret = 1;
        status = "LOADFAIL";
        return;
    }
    system.RegisterCoreLoopThreadId();
    StartProfiler();
    // autoexit.txt = seconds: quit cleanly after that long (unattended runs)
    const std::string autoexit_file = AppStorage::SettingFile("autoexit.txt");
    autoexit_ms = launch.battery ? std::atoi(Battery::Get("seconds").c_str()) * 1000
                  : autoexit_file.empty() ? 0
                                          : std::atoi(AppStorage::ReadLine(autoexit_file).c_str()) * 1000;
    if (autoexit_ms)
        LOG_INFO(Frontend, "Auto-exit after {} s", autoexit_ms / 1000);
    LoadState();
    SetUpSaveState();
    AzaharUi::LoadScreen::Show(AzaharUi::LoadScreen::Stage::FirstFrame); // held until the game draws
    start_ms = GX2Output::Ticks();
    load_ms = start_ms;
    RunEmulation();
}

// System::Load, the game's shader cache, the fastmem window (and the measurement hooks around it)
bool Session::LoadGame() {
    LOG_INFO(Frontend, "Loading {}", path);
    const auto result = system.Load(window, path);
    const bool ok = result == Core::System::ResultStatus::Success;
    if (ok)
        AzaharUi::LoadScreen::Show(AzaharUi::LoadScreen::Stage::StartingGame); // picked games only
    // Compiled GX2 shaders on the SD card, one file per game (title ID): only the running
    // game's shaders are read into memory. shadercache=0 turns the cache off
    if (ok && KeyOn("shadercache", true)) {
        u64 title_id = 0;
        system.GetAppLoader().ReadProgramId(title_id);
        const std::string dir = AppStorage::HomePath("shadercache");
        ::mkdir(dir.c_str(), 0777);
        GX2::ShaderCache::SetPath(fmt::format("{}/{:016X}.bin", dir, title_id));
    }
    Fastmem::g_sticky = KeyOn("fmsticky", false); // core-0 stall hunt: no runtime remaps
    if (ok) {
        StartFastmem();
        // y2rfast (Exp7; default on, y2rfast=0 turns it off): bit-exact fast Y2R conversion (core/hw/y2r_fast.h)
        HW::Y2R::g_fast = KeyOn("y2rfast", true);
#ifndef CITRA_WIIU_RELEASE
        // fbprof (diag builds; core/hw/y2r_prof.h): Y2RPROF lines (the GPU side reads the key in GX2::ApplyKeys)
        HW::Y2R::Prof::g_on = KeyOn("fbprof", false);
#endif
        // waitskip (Exp7; default on, waitskip=0 turns it off): the uMovie player busy-wait ends the
        // slice when idle (core/wiiu/waitskip)
        if (KeyOn("waitskip", true))
            AzaharWiiU::WaitSkip::Start(system);
    } else {
        LOG_CRITICAL(Frontend, "Failed to load {}: {} {}", path, static_cast<int>(result),
                     system.GetStatusDetails());
        AzaharUi::LoadScreen::Failed(static_cast<u32>(result), system.GetStatusDetails());
    }
    return ok;
}

void Session::StartFastmem() {
    if (FastmemKey() && Fastmem::Start(system.Memory().GetFCRAMPointer(0), Memory::FCRAM_N3DS_SIZE,
                                       KeyOn("fmdebug", false)))
        Fastmem::Rebuild(system.Memory().GetCurrentPageTable().get());
}

// The profiler (diag builds): bucket timing, sampler, idle spinners, watchdog
void Session::StartProfiler() {
    static const std::string profile_path =
        (launch.battery ? Battery::RunDir() : AppStorage::HomePath()) + "profile.txt";
    WiiUPerf::SetProfilePath(profile_path.c_str());
    // bucket timing: on in batteries (measurements), off for players (p60: MK7 +2.6%)
    WiiUPerf::g_scopes = !WiiUPerf::kRelease && KeyOn("scopes", launch.battery); // release: never
    if (!WiiUPerf::kRelease) { // pa16 test keys: diag builds only
        WiiUPerf::g_spin_c1_us = static_cast<std::uint32_t>(std::atoi(Key("c1spin", "0").c_str()));
        WiiUPerf::g_spin_c2_us = static_cast<std::uint32_t>(std::atoi(Key("c2spin", "0").c_str()));
    }
    WiiUPerf::g_spin_mask = static_cast<std::uint32_t>(std::strtoul(Battery::Get("spinmask", "7").c_str(), nullptr, 10)); // pa32 bet X
    // release builds: no idle spinners, no sampler, no watchdog (no key turns them on)
    WiiUPerf::g_watchdog = !WiiUPerf::kRelease && KeyOn("watchdog", true);
    WiiUPerf::SetOptions(
        !WiiUPerf::kRelease && KeyOn("spinners", true),
        !WiiUPerf::kRelease && KeyOn("sampler", true),
        std::atoi(Battery::Get("instr_from", "600").c_str()));
    WiiUPerf::SetSlowFrameMs(std::atoi(Battery::Get("slowms", "0").c_str()));
    WiiUPerf::Init();
}

// Save states (battery): loadstate=<file> starts the run from a state (the frame count continues
// from the saved frame). Files are relative to the SD root; states are endian-specific, so make
// them with this PPC build (Cemu). The revision check is skipped (stateanyrev=0 keeps it): states
// survive rebuilds that keep the serialized layout.
void Session::LoadState() {
    if (launch.battery && Battery::Flag("stateanyrev", true))
        setenv("AZAHAR_STATE_ANYREV", "1", 1);
    if (!launch.battery || Battery::Get("loadstate").empty())
        return;
    const std::string file = Common::WiiUSdPath(Battery::Get("loadstate"));
    const u32 t0 = GX2Output::Ticks();
    u32 frame = 0;
    std::vector<u8> buffer;
    bool ok = AppStorage::ReadStateFile(file, frame, buffer);
    try {
        ok = ok && system.LoadStateBuffer(std::move(buffer));
    } catch (const std::exception& e) {
        LOG_CRITICAL(Frontend, "STATE load failed: {}", e.what());
        ok = false;
    }
    if (ok) {
        window.SetFrame(frame);
        Fastmem::Rebuild(system.Memory().GetCurrentPageTable().get(), true);
        EmuWindow_WiiU::ResetAudioHash(); // audio_from=<frame> in the straight runs
    }
    LOG_INFO(Frontend, "STATE loaded {} at frame {}: {} ({} ms)", file, frame, ok,
             GX2Output::Ticks() - t0);
    if (!ok) {
        status = "STATEFAIL";
        ret = 1;
    }
}

// audio_from=<frame>; savestate=<frame> + statefile=<file> writes one after that frame (GPU thread off)
void Session::SetUpSaveState() {
    if (!launch.battery)
        return;
    window.audio_from = BatteryNum("audio_from");
    if (!Battery::Get("savestate").empty()) {
        window.save_at = BatteryNum("savestate");
        save_file = Common::WiiUSdPath(Battery::Get("statefile"));
    }
}

void Session::SaveState() {
    if (!window.save_requested)
        return;
    std::string file = save_file;
    const bool hotkey = window.hotkey_save;
    if (hotkey) {
        // Save-state hotkey: <data folder>/states/<game>-<frame>.state
        file = AppStorage::HotkeyStatePath(path, window.EmulatedFrames());
        window.hotkey_save = false;
    }
    window.save_requested = false;
    if (file.empty())
        return;
    const u32 t0 = GX2Output::Ticks();
    std::vector<u8> buffer;
    try {
        buffer = system.SaveStateBuffer();
    } catch (const std::exception& e) {
        LOG_CRITICAL(Frontend, "STATE save failed: {}", e.what());
    }
    const bool ok = !buffer.empty() && AppStorage::WriteStateFile(file, window.EmulatedFrames(), buffer);
    LOG_INFO(Frontend, "STATE saved {} bytes at frame {} to {}: {} ({} ms)",
             buffer.size(), window.EmulatedFrames(), file, ok,
             GX2Output::Ticks() - t0);
    if (hotkey) {
        if (ok)
            InputWiiU::Rumble(); // confirmation on the GamePad
    } else if (!ok) {
        status = "STATEFAIL";
    }
}

void Session::SaveStateIfAsked() {
    if (!VideoCore::GpuThread::Enabled())
        SaveState();
    else if (window.save_requested && (!save_file.empty() || window.hotkey_save))
        // With the GPU thread (JIT): save on it, the emulation thread waiting
        // and the queue drained (rasterizer flushes run on their own thread)
        VideoCore::GpuThread::RunSync([this] { SaveState(); }, 3);
}

void Session::RunEmulation() {
    if (VideoCore::GpuThread::Enabled()) {
        EmuThread::Run([this] { Loop(); });
    } else {
        Loop();
        SaveState(); // the stop frame is usually the save frame
    }
}

void Session::Loop() {
    RunWatch watch;
    if (Fastmem::g_base && Fastmem::g_debug)
        Fastmem::SelfTest("emulation thread"); // fmdebug: the JIT's core too
    while (window.IsOpen() && status != "STATEFAIL") {
        SaveStateIfAsked();
        if (AutoExitDue())
            break;
        const u32 frame = window.EmulatedFrames();
        watch.Frame(system, frame, GX2Output::Ticks());
        if (!Step())
            break;
    }
}

bool Session::AutoExitDue() {
    if (!autoexit_ms || GX2Output::Ticks() - start_ms < autoexit_ms)
        return false;
    LOG_INFO(Frontend, "Auto-exit");
    // With a frame target, running out of time means it wasn't reached
    if (stop_frame)
        status = "TIMEOUT";
    return true;
}

// One System::RunLoop; false when the run ends
bool Session::Step() {
    const auto run_status = system.RunLoop();
    if (run_status == Core::System::ResultStatus::ShutdownRequested)
        return false;
    if (run_status != Core::System::ResultStatus::Success) {
        LOG_CRITICAL(Frontend, "Emulation stopped: {} {}", static_cast<int>(run_status),
                     system.GetStatusDetails());
        ret = 1;
        status = "ERROR";
        return false;
    }
    return true;
}

// Profiler and measurement reports, the battery RESULT line, the core's shutdown
void Session::Finish() {
    WiiUPerf::SetPhase("run-loop-done");
    WiiUPerf::Shutdown(); // sampler alarm and spinners off before anything is torn down
    if (const u32 frames = window.EmulatedFrames(); frames > 0) {
        WiiUPerf::Report(frames, true);
        Measure::Report(frames);
        Pica::RegCensus::LogEnd(); // regcensus: the run total
        const double secs = GX2Output::Ticks() / 1000.0;
        LOG_INFO(Frontend, "RUN SUMMARY frames={} seconds={:.1f} avg_fps={:.2f}", frames,
                 secs, frames / secs);
    }
    if (launch.battery) {
        const u32 frames = window.EmulatedFrames();
        const double run_s = load_ms ? (GX2Output::Ticks() - load_ms) / 1000.0 : 0.0;
        Battery::Result(status,
                        fmt::format("frames={} seconds={:.1f} fps={:.2f} load_ms={} "
                                    "{} audio_frames={} audio_nonzero={} build={} {}",
                                    frames, run_s, run_s > 0 ? frames / run_s : 0.0, load_ms, window.PlayFps(),
                                    AudioCore::wiiu_audio_frames,
                                    AudioCore::wiiu_audio_nonzero, Common::g_scm_desc,
                                    window.Hashes()));
    }
    WiiUPerf::SetPhase("system-shutdown");
    system.Shutdown();
    Pica::VertexWorkers::Stop();
    WiiUPerf::SetPhase("window-close");
}

} // namespace App
