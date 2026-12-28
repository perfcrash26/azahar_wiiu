// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Headless Linux reference runner for the Wii U battery (src/azahar_wiiu/battery/battery.h): runs one
// battery entry with exactly the Wii U frontend's emulation settings and input path, and prints
// the same HASH / RESULT lines. Little-endian, so a hash that differs from the Wii U build's
// points at a big-endian bug (or a host floating-point difference).
//
//   azahar_ref <content-dir/> <sd-root/> <out-dir/> <run-name> [stop-frame]
//
// Environment switches are AZAHAR_<name>; the old CITRA_<name> still works (common/wiiu/env.h).
//
// content-dir holds battery.cfg, .3dsx files and input scripts (the WUHB content); sd-root is
// where game= paths start (wiiu/perfcrash26/azahar/games/...); out-dir gets battery/<id>/<run>/ (user data).
// Without stop-frame it stops at the run's last hash frame (or frames=); seconds= is ignored.

#include <algorithm>
#include <atomic>
#include <csignal>
#include <execinfo.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <fmt/format.h>
#include "common/wiiu/env.h"
#include "azahar_wiiu/battery/battery.h"
#include "azahar_wiiu/diag/guest_threads.h"
#include "azahar_wiiu/battery/input_script.h"
#include "azahar_wiiu/input/input_wiiu.h"
#include "common/file_util.h"
#include "common/logging/backend.h"
#include "common/logging/filter.h"
#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "common/settings.h"
#include "core/arm/dyncom/guest_prof.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/skyeye_common/armstate.h"
#include "core/core.h"
#include "core/frontend/applets/default_applets.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/image_interface.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/thread.h"
#include "core/hle/service/service.h"
#include "input_common/main.h"
#include "core/wiiu/waitskip/waitskip.h"
#include "core/hw/y2r.h"
#include "video_core/gpu.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"
#include "video_core/pica/pica_core.h"
#include "video_core/wiiu/vsh/vertex_workers.h"
#include "video_core/shader/shader_interpreter.h"

extern int wiiu_fs_delay_pct; // fs/file.cpp

bool wiiu_entropy_fixed = false; // read by the cfg/ssl services (src/common/wiiu_perf.h)

static u32 g_prof_from = 0; // AZAHAR_PROF=<frame>

namespace AudioCore { // dsp_interface.cpp
extern std::string wiiu_audio_dump_path;
extern u64 wiiu_audio_frames;
extern u64 wiiu_audio_nonzero;
} // namespace AudioCore

namespace {

// Same layout and input handling as EmuWindow_WiiU (1280x720 TV, large-screen layout), minus SDL
class EmuWindow_Ref : public Frontend::EmuWindow {
public:
    EmuWindow_Ref(Core::System& system_, std::vector<u32> hash_frames_, u32 stop_at_)
        : system(system_), hash_frames(std::move(hash_frames_)), stop_at(stop_at_) {
        UpdateCurrentFramebufferLayout(1280, 720);
        VideoCore::SetVBlankHook([this] { OnVBlank(); });
    }
    ~EmuWindow_Ref() override {
        VideoCore::SetVBlankHook(nullptr);
    }

    // Emulation thread, at each vblank: the input script and the audio snapshot follow emulated
    // time. In PollEvents they ran on the GPU thread when it is on (0-2 frames late), so the
    // emulated time at which the game saw a scripted press depended on the GPU thread's progress.
    void OnVBlank() {
        input_frames++;
        Battery::SnapAudio(input_frames);
        u32 script_buttons = 0;
        bool touch = false;
        int touch_x = 0, touch_y = 0;
        if (InputScript::Active()) {
            const InputScript::State state = InputScript::Step(input_frames);
            script_buttons = state.buttons;
            touch = state.touch;
            touch_x = state.x;
            touch_y = state.y;
            if (state.exit)
                is_open = false;
        }
        SetTouch(touch, touch_x, touch_y);
        InputWiiU::Poll(script_buttons);
    }

    void PollEvents() override {
        emulated_frames++;
        if (g_prof_from && emulated_frames == g_prof_from) { // AZAHAR_PROF=<frame>: count from here
            GuestProf::Reset();
            LOG_INFO(Frontend, "GPROF counting from frame {}", emulated_frames);
        }
        if (std::find(hash_frames.begin(), hash_frames.end(), emulated_frames) !=
            hash_frames.end())
            hashes += (hashes.empty() ? "" : " ") + Battery::Checkpoint(system, emulated_frames);
        if (stop_at && emulated_frames >= stop_at)
            is_open = false;
        if (save_at && emulated_frames == save_at)
            save_requested = true;
        // AZAHAR_SKIP_DRAWS=1: script development only. Draws (vertex shading + software
        // rasterizing, most of the PC's time) run only in the 8 frames before each checkpoint;
        // emulation and timing are unchanged, the dumped frames show what the game shows
        static const bool skip_draws = Common::AzaharEnv("SKIP_DRAWS") != nullptr;
        if (skip_draws) {
            bool near = false;
            for (const u32 h : hash_frames)
                near = near || (h > emulated_frames && h - emulated_frames <= 8);
            system.GPU().PicaCore().skip_draws = !near;
        }
        // Battery ffwd=N, as on the Wii U: no draws before frame N except the 8 before a checkpoint
        static const u32 ffwd = static_cast<u32>(std::atoi(Battery::Get("ffwd").c_str()));
        if (ffwd) {
            bool draw = emulated_frames + 1 >= ffwd;
            for (const u32 h : hash_frames)
                draw = draw || (h > emulated_frames && h - emulated_frames <= 8);
            system.GPU().PicaCore().ffwd = !draw;
        }
    }

    bool IsOpen() const {
        return is_open;
    }
    u32 EmulatedFrames() const {
        return emulated_frames;
    }
    const std::string& Hashes() const {
        return hashes;
    }
    // AZAHAR_SAVE_AT / AZAHAR_LOAD: save states for script development (the main loop saves)
    u32 save_at = 0;
    bool save_requested = false;
    void SetFrame(u32 frame) {
        emulated_frames = frame;
        input_frames = frame;
    }

private:
    void SetTouch(bool down, int x, int y) {
        if (down) {
            const auto& r = GetFramebufferLayout().bottom_screen;
            const unsigned fx = r.left + static_cast<unsigned>(x) * r.GetWidth() / 320;
            const unsigned fy = r.top + static_cast<unsigned>(y) * r.GetHeight() / 240;
            if (touching)
                TouchMoved(fx, fy);
            else
                touching = TouchPressed(fx, fy);
        } else if (touching) {
            TouchReleased();
            touching = false;
        }
    }

    Core::System& system;
    std::vector<u32> hash_frames;
    u32 stop_at = 0;
    u32 emulated_frames = 0; // presents (GPU thread when it is on)
    u32 input_frames = 0;    // vblanks (emulation thread)
    std::atomic<bool> is_open{true};
    bool touching = false;
    std::string hashes;
};

// Must match App::ApplyDefaultSettings() in src/azahar_wiiu/app/keys_apply.cpp (except the audio sink)
void ApplySettings() {
    auto& values = Settings::values;
    values.graphics_api = Settings::GraphicsAPI::Software;
    values.use_cpu_jit = false;
    values.use_shader_jit = false;
    values.is_new_3ds = false;
    values.output_type = AudioCore::SinkType::Null;
    values.layout_option = Settings::LayoutOption::LargeScreen;
    values.use_vsync = false;
    for (const auto& service_module : Service::service_module_map) {
        values.lle_modules.emplace(service_module.name, false);
    }
    if (Battery::Flag("deterministic", true)) {
        values.init_clock = Settings::InitClock::FixedTime;
        values.init_ticks_type = Settings::InitTicks::Fixed;
        values.init_ticks_override = 0;
        values.deterministic_async_operations = true;
        values.async_fs_operations = false;
        wiiu_entropy_fixed = true;
        LOG_INFO(Frontend, "Deterministic: fixed clock, ticks and entropy; synchronous HLE I/O");
    }
#if defined(__powerpc__) && !defined(__powerpc64__)
    // P4 ARM->PPC JIT (PowerPC qemu reference only): battery key jit=1 or AZAHAR_JIT=1
    ArmJitPPC::g_enabled = Battery::Flag("jit", false) || Common::AzaharEnv("JIT") != nullptr;
    LOG_INFO(Frontend, "ARM JIT {}", ArmJitPPC::g_enabled ? "on" : "off");
#endif
    // AZAHAR_PROF=<frame>: guest-code profile (GPROF lines) from that emulated frame on, any host (it
    // counts in the interpreter, so not with the PowerPC JIT on). Was inside the PowerPC block above.
    g_prof_from = Common::AzaharEnv("PROF") ? static_cast<u32>(std::strtoul(Common::AzaharEnv("PROF"), nullptr, 10)) : 0;
    GuestProf::g_on = g_prof_from != 0; // (counters reset at that frame)
    if (g_prof_from)
        LOG_INFO(Frontend, "GPROF from frame {}", g_prof_from);
    // Decoded shader interpreter (results must match): AZAHAR_FASTVS=0 or battery key fastvs=0 off
    if (const char* v = Common::AzaharEnv("FASTVS"))
        Pica::Shader::g_decoded_interpreter = std::atoi(v) != 0;
    else if (Battery::Active())
        Pica::Shader::g_decoded_interpreter = Battery::Flag("fastvs", true);
    LOG_INFO(Frontend, "Decoded shader interpreter {}", Pica::Shader::g_decoded_interpreter ? "on" : "off");
    // Parallel vertex shading (results must match): battery key vsthreads=N or AZAHAR_VSTHREADS=N
    if (const char* v = Common::AzaharEnv("VSTHREADS"))
        Pica::VertexWorkers::Start(static_cast<u32>(std::atoi(v)));
    else if (Battery::Active())
        Pica::VertexWorkers::Start(static_cast<u32>(std::atoi(Battery::Get("vsthreads").c_str())));
    // Bisecting the deterministic settings: AZAHAR_FREE=clock|ticks|entropy undoes one of them
    if (const char* v = Common::AzaharEnv("FREE")) {
        const std::string free{v};
        if (free == "clock")
            values.init_clock = Settings::InitClock::SystemTime;
        if (free == "ticks")
            values.init_ticks_type = Settings::InitTicks::Random;
        if (free == "entropy")
            wiiu_entropy_fixed = false;
        LOG_INFO(Frontend, "Deterministic except {}", free);
    }
    ARMul_State::g_exclusive_check = Battery::Flag("exclusive", true);
    wiiu_fs_delay_pct = std::atoi(Battery::Get("fsdelay", "100").c_str());
    if (const char* v = Common::AzaharEnv("FS_DELAY_PCT"))
        wiiu_fs_delay_pct = std::atoi(v);
    // Bisecting: AZAHAR_ASYNC_FS=0|1 and AZAHAR_DET_ASYNC=0|1 override the two HLE I/O settings
    if (const char* v = Common::AzaharEnv("ASYNC_FS"))
        values.async_fs_operations = v[0] == '1';
    if (const char* v = Common::AzaharEnv("DET_ASYNC"))
        values.deterministic_async_operations = v[0] == '1';
    LOG_INFO(Frontend, "HLE I/O: async_fs={} deterministic_async={}",
             values.async_fs_operations.GetValue(), values.deterministic_async_operations.GetValue());
    // No frame limiting on the PC: as fast as it goes (doesn't change emulated time)
    values.frame_limit = 0;
}

std::string Slash(std::string s) {
    if (!s.empty() && s.back() != '/')
        s += '/';
    return s;
}

} // namespace

#ifdef CITRA_WIIU_OPHIST
void WiiUOphistReport(); // arm_dyncom_interpreter.cpp
#endif

// Crash report: a backtrace on stderr (the log), since the container has no debugger
void CrashHandler(int sig) {
    void* frames[64];
    const int n = backtrace(frames, 64);
    const char msg[] = "CRASH signal, backtrace:\n";
    write(2, msg, sizeof(msg) - 1);
    backtrace_symbols_fd(frames, n, 2);
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

int main(int argc, char** argv) {
    std::signal(SIGSEGV, CrashHandler);
    std::signal(SIGABRT, CrashHandler);
    std::signal(SIGBUS, CrashHandler);
    std::signal(SIGFPE, CrashHandler);
    if (argc < 5) {
        std::fprintf(stderr, "usage: %s <content-dir> <sd-root> <out-dir> <run-name> [stop-frame]\n",
                     argv[0]);
        return 2;
    }
    const std::string content = Slash(argv[1]);
    const std::string sd_root = Slash(argv[2]);
    const std::string out = Slash(argv[3]);
    FileUtil::CreateFullPath(out);
    if (!Battery::Select(out, content, argv[4])) {
        std::fprintf(stderr, "no battery.cfg in %s or no run named %s\n", content.c_str(), argv[4]);
        return 2;
    }
    FileUtil::SetUserPath(Battery::RunDir());
    Common::Log::Initialize();
    Common::Log::SetColorConsoleBackendEnabled(true);
    Common::Log::Start();
    Common::Log::Filter log_filter;
    log_filter.ParseFilterString("*:Info");
    Common::Log::SetGlobalFilter(log_filter);
    LOG_INFO(Frontend, "Azahar reference {} {}", Common::g_scm_branch, Common::g_scm_desc);
    Battery::FlushLog();
    if (!Battery::SeedError().empty()) { // seedhome=1 (copies from <out>/sdmc etc.) failed
        Battery::Result("SEEDFAIL", "error=" + Battery::SeedError());
        return 1;
    }

    ApplySettings();
    // AZAHAR_AUDIO_DUMP=<file>: raw DSP output (s16 stereo, little-endian here)
    if (const char* dump = Common::AzaharEnv("AUDIO_DUMP"))
        AudioCore::wiiu_audio_dump_path = dump;
    InputCommon::Init();
    InputWiiU::Init();
    InputWiiU::SetScriptOnly(true);

    auto& system = Core::System::GetInstance();
    Frontend::RegisterDefaultApplets(system);
    system.RegisterImageInterface(std::make_shared<Frontend::ImageInterface>());

    std::vector<u32> hash_frames = Battery::Frames("hash");
    u32 stop = argc > 5 ? std::atoi(argv[5]) : std::atoi(Battery::Get("frames").c_str());
    if (!stop && !hash_frames.empty())
        stop = *std::max_element(hash_frames.begin(), hash_frames.end());

    std::string status = "OK";
    int ret = 0;
    {
        EmuWindow_Ref window(system, hash_frames, stop);
        if (const std::string input = Battery::Get("input"); !input.empty())
            InputScript::Load(content + input);
        // gputhread=1: P3, GPU work on this thread and the emulation on a second one
        VideoCore::GpuThread::Enable(Battery::Flag("gputhread", false));
        // d6=1 (with gputhread): PICA command lists decoded on a second GPU-side thread
        VideoCore::GpuThread::g_d6 = Battery::Flag("gputhread", false) && Battery::Flag("d6", false);
        std::string path = Battery::Get("app").empty() ? sd_root + Battery::Get("game")
                                                       : content + Battery::Get("app");
        LOG_INFO(Frontend, "Loading {} (stop at frame {})", path, stop);
        const auto result = system.Load(window, path);
        if (result != Core::System::ResultStatus::Success) {
            LOG_CRITICAL(Frontend, "Failed to load {}: {}", path, static_cast<int>(result));
            status = "LOADFAIL";
            ret = 1;
        } else {
            system.RegisterCoreLoopThreadId();
            // y2rfast (default on, y2rfast=0 turns it off): as the Wii U app's Session::LoadGame
            HW::Y2R::g_fast = Battery::Flag("y2rfast", true);
            // waitskip (default on, waitskip=0 turns it off): as the Wii U app's Session::LoadGame
            if (Battery::Flag("waitskip", true))
                AzaharWiiU::WaitSkip::Start(system);
            // Script development: AZAHAR_SAVE_AT=<frame> writes a save state to AZAHAR_STATE;
            // AZAHAR_LOAD=<file> starts from one (the frame count continues from the saved frame)
            const char* state_path = Common::AzaharEnv("STATE");
            if (const char* at = Common::AzaharEnv("SAVE_AT"))
                window.save_at = std::atoi(at);
            if (const char* load = Common::AzaharEnv("LOAD")) {
                if (std::FILE* f = std::fopen(load, "rb")) {
                    u32 frame = 0;
                    std::fread(&frame, 4, 1, f);
                    std::vector<u8> buffer;
                    u8 chunk[65536];
                    for (std::size_t n; (n = std::fread(chunk, 1, sizeof(chunk), f)) > 0;)
                        buffer.insert(buffer.end(), chunk, chunk + n);
                    std::fclose(f);
                    const bool ok = system.LoadStateBuffer(std::move(buffer));
                    window.SetFrame(frame);
                    LOG_INFO(Frontend, "STATE loaded {} at frame {}: {}", load, frame, ok);
                }
            }
            const auto save_state = [&] {
                if (!window.save_requested || !state_path)
                    return;
                window.save_requested = false;
                const auto buffer = system.SaveStateBuffer();
                if (std::FILE* f = std::fopen(state_path, "wb")) {
                    const u32 frame = window.EmulatedFrames();
                    std::fwrite(&frame, 4, 1, f);
                    std::fwrite(buffer.data(), 1, buffer.size(), f);
                    std::fclose(f);
                }
                LOG_INFO(Frontend, "STATE saved {} bytes at frame {} to {}", buffer.size(),
                         window.EmulatedFrames(), state_path);
            };
            const auto run_loop = [&] {
                while (window.IsOpen()) {
                    if (g_prof_from && !GuestProf::g_on && window.EmulatedFrames() >= g_prof_from)
                        GuestProf::g_on = true, LOG_INFO(Frontend, "GPROF on at frame {}", window.EmulatedFrames());
                    if (!VideoCore::GpuThread::Enabled())
                        save_state();
                    const auto run_status = system.RunLoop();
                    if (run_status == Core::System::ResultStatus::ShutdownRequested)
                        break;
                    if (run_status != Core::System::ResultStatus::Success) {
                        LOG_CRITICAL(Frontend, "Emulation stopped: {}",
                                     static_cast<int>(run_status));
                        status = "ERROR";
                        ret = 1;
                        break;
                    }
                }
            };
            if (VideoCore::GpuThread::Enabled()) {
                std::atomic<bool> emu_done{false};
                std::thread emu_thread([&] {
                    system.RegisterCoreLoopThreadId();
                    run_loop();
                    VideoCore::GpuThread::WaitIdle();
                    emu_done = true;
                    VideoCore::GpuThread::Wake();
                });
                VideoCore::GpuThread::Serve(emu_done);
                emu_thread.join();
            } else {
                run_loop();
                save_state(); // the stop frame is usually the save frame
            }
        }
        GuestProf::Report(); // AZAHAR_PROF=1
        // AZAHAR_PEEK=<hex addr>:<hex len>: dump guest words at the end (e.g. a hot loop's code)
        if (const char* peek = Common::AzaharEnv("PEEK"); peek && status == "OK") {
            u32 addr = std::strtoul(peek, nullptr, 16);
            const char* colon = std::strchr(peek, ':');
            const u32 len = colon ? std::strtoul(colon + 1, nullptr, 16) : 0x40;
            for (u32 a = addr & ~3u; a < addr + len; a += 4)
                LOG_INFO(Frontend, "PEEK {:08x}: {:08x}", a, system.Memory().Read32(a));
            for (int core = 0; core < 2; core++) {
                auto& c = system.GetCore(core);
                LOG_INFO(Frontend, "PEEK core{} pc={:08x} lr={:08x}", core, c.GetPC(), c.GetReg(14));
            }
        }
        // AZAHAR_MEMDUMP=<hex addr>:<hex len>:<file>: guest memory at the end (disassembly)
        if (const char* dump = Common::AzaharEnv("MEMDUMP")) {
            u32 addr = 0, len = 0;
            char path[200] = {};
            if (std::sscanf(dump, "%x:%x:%199s", &addr, &len, path) == 3) {
                std::vector<u8> bytes(len);
                system.Memory().ReadBlock(*system.Kernel().GetCurrentProcess(), addr, bytes.data(), len);
                if (std::FILE* f = std::fopen(path, "wb")) {
                    std::fwrite(bytes.data(), 1, len, f);
                    std::fclose(f);
                }
            }
        }
#ifdef CITRA_WIIU_OPHIST
        WiiUOphistReport();
#endif
        // AZAHAR_THREADS=1: list every guest thread and what it waits on (hang debugging)
        if (Common::AzaharEnv("THREADS"))
            GuestThreads::Dump(system, "end");
        Battery::Result(status, fmt::format("frames={} audio_frames={} audio_nonzero={} build={} {}",
                                            window.EmulatedFrames(),
                                            AudioCore::wiiu_audio_frames,
                                            AudioCore::wiiu_audio_nonzero, Common::g_scm_desc,
                                            window.Hashes()));
        system.Shutdown();
        Pica::VertexWorkers::Stop();
    }
    InputWiiU::Shutdown();
    InputCommon::Shutdown();
    std::printf("CITRA_EXIT %d\n", ret);
    Common::Log::Stop();
    return ret;
}
