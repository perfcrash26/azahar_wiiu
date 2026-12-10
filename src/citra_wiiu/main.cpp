// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <atomic>
#include <cstdio>
#include <functional>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <map>
#include <string>
#include <vector>
#include <SDL.h>
#include <fmt/format.h>
#include <coreinit/debug.h>
#include <coreinit/dynload.h>
#include <coreinit/codegen.h>
#include <coreinit/core.h>
#include <coreinit/cache.h>
#include <coreinit/foreground.h>
#include <coreinit/memorymap.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <proc_ui/procui.h>
#include <sysapp/launch.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <malloc.h>
#include <new>
#include <csignal>
#include "citra_wiiu/battery.h"
#include "citra_wiiu/emu_window_wiiu.h"
#include "citra_wiiu/fastmem_tools.h"
#include "citra_wiiu/guest_threads.h"
#include "citra_wiiu/gx2_output.h"
#include "citra_wiiu/input_script.h"
#include "citra_wiiu/input_wiiu.h"
#include "audio_core/wiiu_ax_sink.h"
#include "citra_wiiu/picker.h"
#include "citra_wiiu/udplog.h"
#include "common/file_util.h"
#include "common/logging/backend.h"
#include "common/logging/filter.h"
#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "common/wiiu_home.h"
#include "common/settings.h"
#include "audio_core/hle/hle.h"
#include "citra_wiiu/d0_count.h"
#include "common/wiiu_perf.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "video_core/pica/vertex_workers.h"
#include "video_core/rasterizer_cache/surface_base.h"
#include "core/core.h"
#include "common/feature_keys.h"
#include "core/hle/kernel/process.h"
#include "core/wiiu_fastmem.h"
#include "core/memory.h"
#include "core/hle/service/gsp/gsp_gpu.h"
#include "video_core/renderer_gx2/gx2_shader_cache.h"
#include "video_core/renderer_gx2/gx2_async_compile.h"
#include "video_core/renderer_gx2/gx2_util.h"
#include "video_core/renderer_gx2/renderer_gx2.h"
namespace GX2 {
extern bool g_tex_memo; // gx2_rasterizer.h (texmemo)
extern bool g_vs_memo;  // gx2_rasterizer.h (vsmemo)
extern bool g_fetch_memo; // gx2_rasterizer.h (fetchmemo)
} // namespace GX2
#include "core/frontend/applets/default_applets.h"
#include "core/frontend/image_interface.h"
#include "core/hle/service/service.h"
#include "input_common/main.h"
#include "video_core/gpu_irq_predictor.h"
#include "video_core/gpu_thread.h"
#include "video_core/wiiu_meas.h"
#include "video_core/gpu_write_map.h"
#include "video_core/shader/shader_interpreter.h"
#include "video_core/shader/generator/glsl_shader_decompiler.h"
#include "video_core/gpu.h"
#include "video_core/renderer_gx2/gx2_keys.h"
#include "video_core/shader/generator/glsl_fs_shader_gen.h"

// User data (sysdata, saves, config, log) lives in sd:/wiiu/azahar/ (see common/wiiu_home.h)
#define WIIU_HOME Common::WiiUHome
#define WIIU_CONTENT "fs:/vol/content/"

#ifdef CITRA_WIIU_OPHIST
void WiiUOphistReport(); // arm_dyncom_interpreter.cpp
#endif

namespace AudioCore { // dsp_interface.cpp
extern std::string wiiu_audio_dump_path;
extern u64 wiiu_audio_frames;
extern u64 wiiu_audio_nonzero;
} // namespace AudioCore
extern bool wiiu_entropy_fixed; // entropy.cpp
extern int wiiu_fs_delay_pct;   // fs/file.cpp

static ssize_t OSReportWrite(struct _reent*, void*, const char* ptr, size_t len) {
    // Cemu's OSReport doesn't handle "%.*s", so pass null-terminated chunks.
    // ANSI colour codes from the log backend are dropped (ESC '[' ... letter).
    static bool in_escape = false;
    char buf[1024];
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        const char c = ptr[i];
        if (in_escape) {
            in_escape = !((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'));
            continue;
        }
        if (c == '\x1b') {
            in_escape = true;
            continue;
        }
        buf[n++] = c;
        if (n == sizeof(buf) - 1) {
            buf[n] = '\0';
            OSReport("%s", buf);
            n = 0;
        }
    }
    if (n) {
        buf[n] = '\0';
        OSReport("%s", buf);
    }
    return len;
}

static devoptab_t osreport_devoptab = {
    .name = "osreport",
    .write_r = OSReportWrite,
};

// First line of a text file, trimmed; empty if the file is missing
static std::string ReadLine(const std::string& path) {
    std::string text;
    if (FileUtil::ReadFileToString(true, path, text) == 0)
        return {};
    text = text.substr(0, text.find_first_of("\r\n"));
    while (!text.empty() && text.back() == ' ')
        text.pop_back();
    return text;
}

// Once per card: run-time addresses of coreinit's functions (names from coreinit-names.txt in
// the WUHB content), so profiler PCs in OS code can be named
static void DumpCoreinitExports() {
    const std::string out_path = WIIU_HOME("coreinit-exports.txt");
    std::string names;
    if (FileUtil::Exists(out_path) ||
        FileUtil::ReadFileToString(true, WIIU_CONTENT "coreinit-names.txt", names) == 0)
        return;
    OSDynLoad_Module module = nullptr;
    if (OSDynLoad_Acquire("coreinit.rpl", &module) != OS_DYNLOAD_OK)
        return;
    std::FILE* f = std::fopen(out_path.c_str(), "w");
    int found = 0;
    std::size_t pos = 0;
    while (f && pos < names.size()) {
        std::size_t end = names.find('\n', pos);
        if (end == std::string::npos)
            end = names.size();
        const std::string name = names.substr(pos, end - pos);
        pos = end + 1;
        void* addr = nullptr;
        if (!name.empty() && OSDynLoad_FindExport(module, OS_DYNLOAD_EXPORT_FUNC, name.c_str(),
                                                  &addr) == OS_DYNLOAD_OK && addr) {
            std::fprintf(f, "%08x %s\n", static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(addr)),
                         name.c_str());
            found++;
        }
    }
    if (f)
        std::fclose(f);
    OSDynLoad_Release(module);
    LOG_INFO(Frontend, "coreinit exports: {} written to {}", found, out_path);
}

// A setting file can come with the WUHB (content) or sit in the SD folder (SD wins)
static std::string SettingFile(const char* name) {
    for (const std::string dir : {WIIU_HOME(), std::string(WIIU_CONTENT)}) {
        if (FileUtil::Exists(dir + name))
            return dir + name;
    }
    return {};
}

// One option set. A battery run reads its keys; a normal launch reads settings.txt (SD folder
// wins over the content) with the same key=value syntax, one per line or ';'-separated. The
// defaults are the console-proven settings, so a normal launch runs like the battery kits.
static const std::map<std::string, std::string>& PlaySettings() {
    static const std::map<std::string, std::string> values = [] {
        std::map<std::string, std::string> out;
        std::string text;
        if (const std::string file = SettingFile("settings.txt"); !file.empty())
            FileUtil::ReadFileToString(true, file, text);
        for (std::size_t pos = 0; pos < text.size();) {
            std::size_t end = text.find_first_of(";\r\n", pos);
            if (end == std::string::npos)
                end = text.size();
            const std::string item = text.substr(pos, end - pos);
            pos = end + 1;
            const std::size_t eq = item.find('=');
            if (item.empty() || item[0] == '#')
                continue;
            if (eq == std::string::npos)
                out[item] = "1";
            else
                out[item.substr(0, eq)] = item.substr(eq + 1);
        }
        return out;
    }();
    return values;
}


static bool g_fastmem_key = false;

// The feature switches: a battery run's battery.cfg entry, else settings.txt
class FrontendKeys final : public Common::FeatureKeys {
public:
    std::string Get(const char* key, const char* def = "") const override {
        if (Battery::Active())
            return Battery::Get(key, def);
        const auto& values = PlaySettings();
        const auto it = values.find(key);
        return it == values.end() ? def : it->second;
    }
};
static const FrontendKeys g_keys;

static std::string Key(const char* key, const char* def = "") {
    return g_keys.Get(key, def);
}

static bool KeyOn(const char* key, bool def) {
    return g_keys.On(key, def);
}

static u32 KeyNum(const char* key, u32 def) {
    return g_keys.Num(key, def);
}

// P3: the emulation thread (ARM, HLE, kernel, timing) on core 2; GX2, SDL and the PICA work stay
// on the main thread on core 1 (GX2 runs on the core that set it up)
namespace EmuThread {
OSThread thread;
alignas(16) u8 stack[1024 * 1024];
std::function<void()> body;
std::atomic<bool> done{false};

int Main(int, const char**) {
    WiiUPerf::SetEmuThread();
    body();
    VideoCore::GpuThread::WaitIdle();
    done = true;
    VideoCore::GpuThread::Wake();
    return 0;
}

// The emulation core: 2, or with the ARM JIT the codegen core (its code runs only there)
u32 core = 2;

void Run(std::function<void()> loop) {
    body = std::move(loop);
    const OSThreadAttributes affinity = core == 0   ? OS_THREAD_ATTRIB_AFFINITY_CPU0
                                        : core == 1 ? OS_THREAD_ATTRIB_AFFINITY_CPU1
                                                    : OS_THREAD_ATTRIB_AFFINITY_CPU2;
    OSCreateThread(&thread, Main, 0, nullptr, stack + sizeof(stack), sizeof(stack), 16, affinity);
    OSSetThreadName(&thread, "Citra emulation");
    OSResumeThread(&thread);
    VideoCore::GpuThread::Serve(done);
    int result = 0;
    OSJoinThread(&thread, &result);
}
} // namespace EmuThread

static std::string FindApplication(int argc, char** argv) {
    if (argc > 1)
        return argv[1];
    if (Battery::Active()) {
        if (const std::string app = Battery::Get("app"); !app.empty())
            return WIIU_CONTENT + app;
        return Common::WiiUSdPath(Battery::Get("game"));
    }
    // game.txt names the game: an absolute fs:/ path, or a path relative to the SD root
    // (e.g. "wiiu/azahar/games/game.cci")
    if (const std::string file = SettingFile("game.txt"); !file.empty()) {
        const std::string game = Common::WiiUSdPath(ReadLine(file));
        if (!game.empty())
            return game;
    }
    for (const std::string path : {std::string(WIIU_CONTENT "boot.3dsx"), WIIU_HOME("boot.3dsx"),
                                   WIIU_HOME("boot.cci"), WIIU_HOME("boot.cxi"), WIIU_HOME("boot.3ds")}) {
        if (FileUtil::Exists(path))
            return path;
    }
    // Otherwise the game picker: <SD folder>/games/, the last game picked selected
    if (GX2Output::Active()) {
        const std::string game = Picker::Choose(WIIU_HOME("games/"), ReadLine(WIIU_HOME("last_game.txt")));
        if (!game.empty())
            FileUtil::WriteStringToFile(true, WIIU_HOME("last_game.txt"), game + "\n");
        return game;
    }
    return {};
}

static void ApplyDefaultSettings() {
    auto& values = Settings::values;
    // GX2 renderer (renderer=software for the reference renderer)
    const bool gx2 = Key("renderer", "gx2") == "gx2";
    values.graphics_api = gx2 ? Settings::GraphicsAPI::GX2 : Settings::GraphicsAPI::Software;
    GX2::ApplyKeys(g_keys, gx2, Battery::Active());
    GX2Output::g_release_blank = KeyOn("relblank", false);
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
    // Battery runs repeat exactly: fixed clock (2000-01-01), tick counter and entropy
    wiiu_fs_delay_pct = std::atoi(Key("fsdelay", "100").c_str());
    if (Battery::Active() && Battery::Flag("deterministic", true)) {
        values.init_clock = Settings::InitClock::FixedTime;
        values.init_ticks_type = Settings::InitTicks::Fixed;
        values.init_ticks_override = 0;
        // Async HLE work (file reads etc.) otherwise measures host time to time the wake-up
        values.deterministic_async_operations = true;
        values.async_fs_operations = false;
        wiiu_entropy_fixed = true;
        LOG_INFO(Frontend, "Deterministic: fixed clock, ticks and entropy; synchronous HLE I/O");
    }
}

static int AppMain(int argc, char** argv, bool battery, bool split);

// gx2core2 (battery key, or a "gx2core2" file): this thread (core 1) only runs ProcUI; SDL, GX2
// and the GPU work run on an app thread on core 2. With jit=1 the emulation thread then keeps
// core 1 (the codegen core) and the GPU thread can be on. SDL sees ProcUI already running and
// leaves it to us. HOME pauses through GX2Output's handshake (main thread <-> GX2 thread).
namespace AppThread {
OSThread thread;
alignas(16) u8 stack[4 * 1024 * 1024];
std::atomic<bool> done{false};
int argc;
char** argv;
bool battery;
int ret;

int Main(int, const char**) {
    ret = AppMain(argc, argv, battery, true);
    done = true;
    return 0;
}
} // namespace AppThread

namespace {
// Exit markers (console relaunch hang after p17 mk7-fix): what runs after main returns
struct ExitMarker {
    ~ExitMarker() {
        static const char msg[] = "CITRA_STATICS_DONE";
        udplog_raw(msg, sizeof(msg) - 1);
    }
} exit_marker;

// After AppMain everything is shut down by hand (emulation, log, GX2, ProcUI). Global
// destructors and atexit handlers would then run against torn-down OS state; the console
// froze in this window 3 times (p2, p17, p26), never in Cemu. _Exit skips them and still
// runs wut's library teardown. Battery key fullexit=1: the old full exit.
[[noreturn]] void QuickExit(int ret) {
    static const char msg[] = "CITRA_QUICK_EXIT";
    udplog_raw(msg, sizeof(msg) - 1);
    fflush(stdout);
    udplog_stop();
    std::_Exit(ret);
}
} // namespace

namespace {
// Fatal-path markers (Pokemon OR "Abort called" at the title, 2026-12-03): the reason and the heap
// before the app dies, over the UDP log (the normal log does not get flushed on an abort)
void LogFatal(const char* what, const char* detail = "") {
    char msg[256];
    const struct mallinfo mi = mallinfo();
    const int n = std::snprintf(msg, sizeof msg, "CITRA_FATAL %s %s heap_used=%uMB arena=%uMB", what, detail,
                                static_cast<unsigned>(mi.uordblks >> 20), static_cast<unsigned>(mi.arena >> 20));
    if (n > 0)
        udplog_raw(msg, static_cast<std::size_t>(std::min<int>(n, sizeof msg - 1)));
}
} // namespace

int main(int argc, char** argv) {
    udplog_init();
    std::signal(SIGABRT, [](int) { LogFatal("abort (SIGABRT)"); });
    std::set_new_handler([] {
        LogFatal("operator new failed (out of memory)");
        std::set_new_handler(nullptr); // the retry throws std::bad_alloc
    });
    std::set_terminate([] {
        const char* what = "(no exception)";
        try {
            if (const auto e = std::current_exception())
                std::rethrow_exception(e);
        } catch (const std::exception& e) {
            what = e.what();
        } catch (...) {
            what = "(not a std::exception)";
        }
        LogFatal("std::terminate", what);
        std::abort();
    });
    std::atexit([] {
        static const char msg[] = "CITRA_ATEXIT";
        udplog_raw(msg, sizeof(msg) - 1);
    });
    devoptab_list[STD_OUT] = &osreport_devoptab;
    devoptab_list[STD_ERR] = &osreport_devoptab;
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);

    // CreateFullPath can't walk up to the "fs:/" device root: WiiUHomeDir makes the folder
    // Battery (battery.cfg): this launch runs one entry of the list, in its own user directory
    const bool battery = Battery::Select(WIIU_HOME(), WIIU_CONTENT);
    FileUtil::SetUserPath(battery ? Battery::RunDir() : WIIU_HOME());
    Common::Log::Initialize();
    Common::Log::SetColorConsoleBackendEnabled(true); // the only console backend
    Common::Log::Start();
    Common::Log::Filter log_filter;
    // Optional log filter override, e.g. "*:Info Service.GSP:Debug"
    std::string filter;
    if (WiiUPerf::kRelease)
        filter = "*:Critical"; // release builds: no logging (the LOG_ macros compile to nothing, common/logging/log.h)
    else if (SettingFile("log_filter.txt").empty() ||
             FileUtil::ReadFileToString(true, SettingFile("log_filter.txt"), filter) == 0)
        filter = "*:Info";
    log_filter.ParseFilterString(filter);
    Common::Log::SetGlobalFilter(log_filter);
    LOG_INFO(Frontend, "Log filter: {}", filter);
#ifdef CITRA_WIIU_GX2_FRONTEND
    // SDL-free frontend by default (p15c); sdl=1 brings SDL back (then no gx2core2 split)
    GX2Output::SetActive(!KeyOn("sdl", false));
#endif
    // gx2core2: the main thread (core 1) only runs ProcUI; AppMain runs on core 2 and owns GX2
    // (it does the init itself, as in nullDC); emulation goes to the codegen core (1) with the
    // JIT, and the GPU thread is on (Bet A of the big-bets plan). HOME isn't supported there yet.
    // The default since p39 (with predicted interrupts: MK7 +88%, NSMB2 +54%) whenever the
    // SDL-free frontend is on; gx2core2=0 turns it off
    const bool split_mode = GX2Output::Active() && KeyOn("gx2core2", true);
    if (!split_mode) {
        const int ret = AppMain(argc, argv, battery, false);
        printf("CITRA_MAIN_RETURN\n");
        if (GX2Output::Active() && !(battery && Battery::Flag("fullexit", false)))
            QuickExit(ret);
        return ret;
    }

    if (GX2Output::Active())
        GX2Output::SetExternalProcUI(true);
    ProcUIInit(&OSSavesDone_ReadyToRelease);
    AppThread::argc = argc;
    AppThread::argv = argv;
    AppThread::battery = battery;
    OSCreateThread(&AppThread::thread, AppThread::Main, 0, nullptr,
                   AppThread::stack + sizeof(AppThread::stack), sizeof(AppThread::stack), 16,
                   OS_THREAD_ATTRIB_AFFINITY_CPU2);
    OSSetThreadName(&AppThread::thread, "Citra app (SDL, GX2)");
    OSResumeThread(&AppThread::thread);
    // HOME: the GX2 thread frees the foreground (GX2Output::HomeRelease), we tell ProcUI, then
    // wait for the foreground again (resume) or ProcUI's exit (quit)
    bool procui_exiting = false;
    // Every ProcUI status change goes to the UDP log (HOME -> Close debugging)
    const auto note = [](const char* what) {
        char line[96];
        const int n = std::snprintf(line, sizeof(line), "[citra procui] %s", what);
        if (n > 0)
            udplog_raw(line, n);
    };
    while (!AppThread::done) {
        if (ProcUIProcessMessages(TRUE) == PROCUI_STATUS_RELEASE_FOREGROUND) {
            note("release-foreground: waiting for the GX2 thread");
            // Never hand the foreground back while GX2 still uses it: wait for the GX2 thread
            // (it answers at its next frame; HOME during loading waits for the first one)
            while (GX2Output::Active() && !AppThread::done && !GX2Output::HomeRelease(100)) {
            }
            note("gx2 released; ProcUIDrawDoneRelease");
            ProcUIDrawDoneRelease();
            for (ProcUIStatus last = PROCUI_STATUS_RELEASE_FOREGROUND;;) {
                const ProcUIStatus status = ProcUIProcessMessages(TRUE);
                if (status != last) {
                    char what[48];
                    std::snprintf(what, sizeof(what), "background status %d", static_cast<int>(status));
                    note(what);
                    last = status;
                }
                if (status == PROCUI_STATUS_IN_FOREGROUND) {
                    GX2Output::HomeResume();
                    break;
                }
                if (status == PROCUI_STATUS_EXITING) {
                    note("exiting: HomeQuit");
                    procui_exiting = true;
                    GX2Output::HomeQuit();
                    break;
                }
                if (status == PROCUI_STATUS_RELEASE_FOREGROUND)
                    ProcUIDrawDoneRelease();
                OSSleepTicks(OSMillisecondsToTicks(10));
            }
            if (procui_exiting)
                break;
        }
        OSSleepTicks(OSMillisecondsToTicks(10));
    }
    // HOME -> Close: the GX2 thread parks for good once the foreground is gone (a GX2 call after
    // that froze the console), so no orderly shutdown: a moment for the log, then end the process
    // (ProcUI is EXITING, so that returns to the Wii U Menu)
    if (procui_exiting) {
        OSSleepTicks(OSMillisecondsToTicks(300));
        note("exit after Close (QuickExit)");
        QuickExit(0);
    }
    int result = 0;
    OSJoinThread(&AppThread::thread, &result);
    // SDL is gone (GX2 shut down on core 2): its foreground callbacks must not run now
    ProcUIClearCallbacks();
    if (!procui_exiting) {
        if (Battery::WantRelaunch())
            SYSRelaunchTitle(0, nullptr);
        else
            SYSLaunchMenu();
    }
    for (bool exiting = procui_exiting; !exiting;) {
        switch (ProcUIProcessMessages(TRUE)) {
        case PROCUI_STATUS_RELEASE_FOREGROUND:
            ProcUIDrawDoneRelease();
            break;
        case PROCUI_STATUS_EXITING:
            exiting = true;
            break;
        default:
            OSSleepTicks(OSMillisecondsToTicks(5));
            break;
        }
    }
    if (GX2Output::Active() && !(battery && Battery::Flag("fullexit", false)))
        QuickExit(AppThread::ret); // as on the unsplit path (ProcUI left up: _Exit ends the process)
    ProcUIShutdown();
    return AppThread::ret;
}

namespace RingBench {
// Gate 1 (ringbench=1): the cost of handing draw-sized packets from core 2 to a consumer on core 0
// through a single-producer single-consumer ring (what a split GPU thread would do per draw)
struct alignas(64) Packet {
    u64 stamp;
    u32 words[14];
};
constexpr u32 Slots = 1024, Count = 200000;
Packet ring[Slots];
alignas(64) std::atomic<u32> head{0};
alignas(64) std::atomic<u32> tail{0};
u64 consumer_ns = 0, latency_ns = 0, sum = 0;
OSThread consumer;
alignas(16) u8 consumer_stack[64 * 1024];

u64 NowNs() {
    return static_cast<u64>(OSTicksToNanoseconds(OSGetSystemTime()));
}

int Consume(int, const char**) {
    const u64 t0 = NowNs();
    for (u32 n = 0; n < Count; n++) {
        u32 t = tail.load(std::memory_order_relaxed);
        while (head.load(std::memory_order_acquire) == t) {
        }
        const Packet& p = ring[t % Slots];
        u64 s = 0;
        for (u32 w : p.words)
            s += w;
        sum += s;
        latency_ns += NowNs() - p.stamp;
        tail.store(t + 1, std::memory_order_release);
    }
    consumer_ns = NowNs() - t0;
    return 0;
}

void Run() {
    head = 0, tail = 0, latency_ns = 0;
    OSCreateThread(&consumer, Consume, 0, nullptr, consumer_stack + sizeof(consumer_stack),
                   sizeof(consumer_stack), 16, OS_THREAD_ATTRIB_AFFINITY_CPU0);
    OSResumeThread(&consumer);
    const u64 t0 = NowNs();
    for (u32 n = 0; n < Count; n++) {
        const u32 h = head.load(std::memory_order_relaxed);
        while (h - tail.load(std::memory_order_acquire) >= Slots) {
        }
        Packet& p = ring[h % Slots];
        for (u32 w = 0; w < 14; w++)
            p.words[w] = n + w;
        p.stamp = NowNs();
        head.store(h + 1, std::memory_order_release);
    }
    const u64 producer_ns = NowNs() - t0;
    int result = 0;
    OSJoinThread(&consumer, &result);
    LOG_INFO(Frontend,
             "RINGBENCH core {} -> core 0, {} packets of 64 B: producer {:.0f} ns/packet, consumer {:.0f} "
             "ns/packet, mean latency {:.1f} us (sum {})",
             OSGetCoreId(), Count, double(producer_ns) / Count, double(consumer_ns) / Count,
             latency_ns / 1000.0 / Count, sum);
}
} // namespace RingBench

static int AppMain(int argc, char** argv, bool battery, bool split) {
    LOG_INFO(Frontend, "Azahar Wii U {} {} ({})", Common::g_scm_branch, Common::g_scm_desc,
             Common::g_build_date);
    // Load address of the code, to map the profiler's host PCs to the ELF (link address of main
    // minus this = offset)
    LOG_INFO(Frontend, "anchor main={:08x}", reinterpret_cast<std::uintptr_t>(&main));
    DumpCoreinitExports();
    Battery::FlushLog();

    if (GX2Output::Active()) {
        if (!GX2Output::Init())
            return 1;
    } else if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_JOYSTICK) < 0) {
        LOG_CRITICAL(Frontend, "SDL_Init failed: {}", SDL_GetError());
        return 1;
    }

    ApplyDefaultSettings();
    // GPU present (GX2): the screens go from GPU surfaces straight to the TV/GamePad (default;
    // gx2present=0 copies them through emulated memory)
    {
        extern int gpu_present_angle, gpu_present_flip; // emu_window_wiiu.cpp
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
    // Compiled GX2 shaders, shared by all runs (battery key shadercache=0 turns it off)
    if (KeyOn("shadercache", true))
        GX2::ShaderCache::SetPath(WIIU_HOME("shadercache.bin"));
    LOG_INFO(Frontend, "Renderer: {}", static_cast<int>(Settings::values.graphics_api.GetValue()) == 3 ? "GX2" : "software");
    // audio_dump=1 writes the DSP output to <SD folder>/audio.raw (s16 stereo, BE)
    if (KeyOn("audio_dump", false))
        AudioCore::wiiu_audio_dump_path = WIIU_HOME("audio.raw");
    InputCommon::Init();
    InputWiiU::Init();
    InputWiiU::SetScriptOnly(Battery::Active() && Battery::Flag("deterministic", true));

    auto& system = Core::System::GetInstance();
    Frontend::RegisterDefaultApplets(system);
    system.RegisterImageInterface(std::make_shared<Frontend::ImageInterface>());

    int ret = 0;
    std::string status = "OK";
    u32 load_ms = 0;
    {
        // The game (may show the game picker, so before the window draws anything)
        const std::string path = FindApplication(argc, argv);
        // "tv_both" shows both screens on the TV (playing without the GamePad)
        EmuWindow_WiiU window(system, KeyOn("tv_both", false));
        const std::string script = Battery::Active()
                                       ? (Battery::Get("input").empty()
                                              ? std::string{}
                                              : WIIU_CONTENT + Battery::Get("input"))
                                       : SettingFile("input.txt");
        if (!script.empty())
            InputScript::Load(script);
        const u32 stop_frame = std::atoi(Battery::Get("frames").c_str());
        window.SetCheckpoints(Battery::Frames("hash"), stop_frame);
        window.SetPlayWindow(static_cast<u32>(std::atoi(Battery::Get("ffwd").c_str())),
                             static_cast<u32>(std::atoi(Battery::Get("play_from").c_str())));
        // P3 GPU thread: gputhread=1 (the split turns it on with the JIT).
        // P4 ARM JIT (default; jit=0 for dyncom). Its code runs only on the codegen core: on the
        // console that is core 1, so the emulation thread goes there and the GPU thread is on when
        // this thread is elsewhere (the split puts it on core 2)
        bool gputhread = KeyOn("gputhread", false);
        ArmJitPPC::ApplyKeys(g_keys);
        // p113: fastmem + dspasync on, MK7 play +2.6% (steady +3.9%), NSMB2 +1.7%, video and audio
        // hashes identical
        g_fastmem_key = KeyOn("fastmem", true); // C4: guest memory window (console; Cemu: off)
        Kernel::g_fm_layout = KeyOn("fmlayout", true); // C4: 128 KB-aligned code/stack placement
        D0::Enable(KeyOn("d0", false)); // D0: GX2 call + PICA register write counts
        WiiUMeas::g_repeat = WiiUMeas::g_on && Battery::Flag("measrep", false);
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
        VideoCore::GpuThread::ApplyKeys(g_keys, gputhread);
        // dspasync=1: audio frames computed on core 0, exact (the guest waits on any DSP access)
        AudioCore::g_dsp_async = KeyOn("dspasync", true);
        AudioCore::g_dsp_inline = KeyOn("dspinline", false); // BB4 A/B
        AudioCore::g_dsp_spin = KeyOn("dspspin", false);     // BB4 A/B
        Memory::g_dsp_log = KeyOn("dspjoinlog", false);     // pa26: what triggers each dspasync join
        Service::GSP::g_irq_extra_ns = 1000ull * std::strtoull(Key("irqdelay", "0").c_str(), nullptr, 10); // pa32 bet G
        // pa7/pa8: AX (and its interrupt thread) on core 0, off the GPU thread's core: MK7 +5.1..5.9%,
        // NSMB2 -1.2%, exact, no playback underruns. axcore=2: as before
        AudioCore::g_ax_core = static_cast<int>(std::strtol(Key("axcore", WiiUPerf::g_core0_off ? "2" : "0").c_str(), nullptr, 10));
        AudioCore::g_dsp_prio = static_cast<int>(std::strtol(Key("dspprio", "15").c_str(), nullptr, 10)); // pa8 A/B
        AudioCore::g_dsp_early = static_cast<int>(std::strtol(Key("dspearly", "0").c_str(), nullptr, 10)); // pa28 design B
        AudioCore::g_dsp_dbuf = KeyOn("dspdbuf", true); // design D: double-buffered results (timing change)
        if (KeyOn("ringbench", false)) // gate 1 (split GPU thread): hand-off cost, at startup
            RingBench::Run();
        if (KeyOn("fmprobe", false)) // R1: misaligned byte-reversed accesses (alignment check removal)
            Fastmem::AlignProbe();
        if (path.empty()) {
            LOG_CRITICAL(Frontend, "No game: none picked, or none in {}games/", WIIU_HOME());
            ret = 1;
            status = "LOADFAIL";
        } else {
            LOG_INFO(Frontend, "Loading {}", path);
            const auto result = system.Load(window, path);
            if (result == Core::System::ResultStatus::Success && g_fastmem_key &&
                Fastmem::Start(system.Memory().GetFCRAMPointer(0), Memory::FCRAM_N3DS_SIZE,
                               KeyOn("fmdebug", false)))
                Fastmem::Rebuild(system.Memory().GetCurrentPageTable().get());
            if (result != Core::System::ResultStatus::Success) {
                LOG_CRITICAL(Frontend, "Failed to load {}: {} {}", path, static_cast<int>(result),
                             system.GetStatusDetails());
                ret = 1;
                status = "LOADFAIL";
            } else {
                system.RegisterCoreLoopThreadId();
                static const std::string profile_path =
                    (battery ? Battery::RunDir() : WIIU_HOME()) + "profile.txt";
                WiiUPerf::SetProfilePath(profile_path.c_str());
                // bucket timing: on in batteries (measurements), off for players (p60: MK7 +2.6%)
                WiiUPerf::g_scopes = !WiiUPerf::kRelease && KeyOn("scopes", battery); // release: never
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
                // autoexit.txt = seconds: quit cleanly after that long (unattended runs)
                const std::string autoexit_file = SettingFile("autoexit.txt");
                const u32 autoexit_ms =
                    battery ? std::atoi(Battery::Get("seconds").c_str()) * 1000
                    : autoexit_file.empty() ? 0
                                            : std::atoi(ReadLine(autoexit_file).c_str()) * 1000;
                if (autoexit_ms)
                    LOG_INFO(Frontend, "Auto-exit after {} s", autoexit_ms / 1000);
                // Save states (battery): loadstate=<file> starts the run from a state (the frame
                // count continues from the saved frame); savestate=<frame> + statefile=<file>
                // writes one after that frame (GPU thread off). Files are relative to the SD
                // root; states are endian-specific, so make them with this PPC build (Cemu).
                // The revision check is skipped (stateanyrev=0 keeps it): states survive rebuilds
                // that keep the serialized layout.
                if (battery && Battery::Flag("stateanyrev", true))
                    setenv("CITRA_STATE_ANYREV", "1", 1);
                if (battery && !Battery::Get("loadstate").empty()) {
                    const std::string file = Common::WiiUSdPath(Battery::Get("loadstate"));
                    const u32 t0 = GX2Output::Ticks();
                    bool ok = false;
                    u32 frame = 0;
                    if (std::FILE* f = std::fopen(file.c_str(), "rb")) {
                        std::fseek(f, 0, SEEK_END);
                        const long size = std::ftell(f);
                        std::fseek(f, 0, SEEK_SET);
                        std::vector<u8> buffer(size > 4 ? static_cast<std::size_t>(size - 4) : 0);
                        ok = std::fread(&frame, 4, 1, f) == 1 &&
                             std::fread(buffer.data(), 1, buffer.size(), f) == buffer.size();
                        std::fclose(f);
                        try {
                            ok = ok && system.LoadStateBuffer(std::move(buffer));
                        } catch (const std::exception& e) {
                            LOG_CRITICAL(Frontend, "STATE load failed: {}", e.what());
                            ok = false;
                        }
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
                if (battery)
                    window.audio_from =
                        static_cast<u32>(std::atoi(Battery::Get("audio_from").c_str()));
                std::string save_file;
                if (battery && !Battery::Get("savestate").empty()) {
                    window.save_at = static_cast<u32>(std::atoi(Battery::Get("savestate").c_str()));
                    save_file = Common::WiiUSdPath(Battery::Get("statefile"));
                }
                const auto save_state = [&] {
                    if (!window.save_requested)
                        return;
                    std::string file = save_file;
                    const bool hotkey = window.hotkey_save;
                    if (hotkey) {
                        // Save-state hotkey: sd:/wiiu/azahar/states/<game>-<frame>.state
                        std::string stem = path.substr(path.find_last_of('/') + 1);
                        stem = stem.substr(0, stem.find_last_of('.'));
                        const std::string dir = Common::WiiUSdPath("wiiu/azahar/states");
                        ::mkdir(dir.c_str(), 0777);
                        file = dir + "/" + stem + "-" + std::to_string(window.EmulatedFrames()) + ".state";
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
                    bool ok = !buffer.empty();
                    if (std::FILE* f = ok ? std::fopen(file.c_str(), "wb") : nullptr) {
                        const u32 frame = window.EmulatedFrames();
                        ok = std::fwrite(&frame, 4, 1, f) == 1 &&
                             std::fwrite(buffer.data(), 1, buffer.size(), f) == buffer.size();
                        ok = std::fclose(f) == 0 && ok;
                    } else {
                        ok = false;
                    }
                    LOG_INFO(Frontend, "STATE saved {} bytes at frame {} to {}: {} ({} ms)",
                             buffer.size(), window.EmulatedFrames(), file, ok,
                             GX2Output::Ticks() - t0);
                    if (hotkey) {
                        if (ok)
                            InputWiiU::Rumble(); // confirmation on the GamePad
                    } else if (!ok) {
                        status = "STATEFAIL";
                    }
                };
                const u32 start_ms = GX2Output::Ticks();
                load_ms = start_ms;
                u32 fmprobe_frame = static_cast<u32>(std::strtoul(Key("fmprobe").c_str(), nullptr, 10));
                u32 fmcount_frame = 0;
                u32 stall_frame = ~0u, stall_ms = 0, stall_dumps = 0;
                u32 threaddump_frame = static_cast<u32>(std::strtoul(Key("threaddump").c_str(), nullptr, 10));
                const auto run_loop = [&] {
                if (Fastmem::g_base && Fastmem::g_debug)
                    Fastmem::SelfTest("emulation thread"); // fmdebug: the JIT's core too
                while (window.IsOpen() && status != "STATEFAIL") {
                    if (!VideoCore::GpuThread::Enabled())
                        save_state();
                    else if (window.save_requested && (!save_file.empty() || window.hotkey_save))
                        // With the GPU thread (JIT): save on it, the emulation thread waiting
                        // and the queue drained (rasterizer flushes run on their own thread)
                        VideoCore::GpuThread::RunSync([&] { save_state(); }, 3);
                    if (autoexit_ms && GX2Output::Ticks() - start_ms >= autoexit_ms) {
                        LOG_INFO(Frontend, "Auto-exit");
                        // With a frame target, running out of time means it wasn't reached
                        if (stop_frame)
                            status = "TIMEOUT";
                        break;
                    }
                    if (ArmJitPPC::g_fmcount && window.EmulatedFrames() != fmcount_frame) {
                        fmcount_frame = window.EmulatedFrames();
                        FastmemTools::FastmemCountFrame(system);
                    }
                    if (fmprobe_frame && window.EmulatedFrames() >= fmprobe_frame) {
                        fmprobe_frame = 0;
                        FastmemTools::FastmemProbe(system);
                    }
                    // threaddump=<frame>: one GUESTTHREAD dump at that frame (debug)
                    if (threaddump_frame && window.EmulatedFrames() >= threaddump_frame) {
                        threaddump_frame = 0;
                        GuestThreads::Dump(system, "threaddump");
                    }
                    // A stall (no new frame for 10 s, then 40 s, then 160 s): which emulated
                    // threads wait on what (GUESTTHREAD lines)
                    if (const u32 f = window.EmulatedFrames(); f != stall_frame) {
                        stall_frame = f;
                        stall_ms = GX2Output::Ticks();
                        stall_dumps = 0;
                    } else if (stall_dumps < 3 &&
                               GX2Output::Ticks() - stall_ms >= 10000u << (stall_dumps * 2)) {
                        GuestThreads::Dump(system, "no new frame");
                        stall_dumps++;
                    }
                    const auto run_status = system.RunLoop();
                    if (run_status == Core::System::ResultStatus::ShutdownRequested)
                        break;
                    if (ArmJitPPC::g_bench_done) { // H1 replayed guest stores: the run ends here
                        status = "BENCH";
                        break;
                    }
                    if (run_status != Core::System::ResultStatus::Success) {
                        LOG_CRITICAL(Frontend, "Emulation stopped: {} {}",
                                     static_cast<int>(run_status),
                                     system.GetStatusDetails());
                        ret = 1;
                        status = "ERROR";
                        break;
                    }
                }
                };
                if (VideoCore::GpuThread::Enabled()) {
                    EmuThread::Run(run_loop);
                } else {
                    run_loop();
                    save_state(); // the stop frame is usually the save frame
                }
            }
        }
        WiiUPerf::SetPhase("run-loop-done");
        WiiUPerf::Shutdown(); // sampler alarm and spinners off before anything is torn down
        if (const u32 frames = window.EmulatedFrames(); frames > 0) {
            WiiUPerf::Report(frames, true);
            D0::Report(frames);
#ifdef CITRA_WIIU_OPHIST
            WiiUOphistReport();
#endif
            const double secs = GX2Output::Ticks() / 1000.0;
            LOG_INFO(Frontend, "RUN SUMMARY frames={} seconds={:.1f} avg_fps={:.2f}", frames,
                     secs, frames / secs);
        }
        if (battery) {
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

    WiiUPerf::SetPhase("input-shutdown");
    InputWiiU::Shutdown();
    InputCommon::Shutdown();
    printf("CITRA_EXIT %d\n", ret);
    WiiUPerf::SetPhase("exit");
    if (split) {
        // main() relaunches (or goes to the menu) after this thread ends
        if (GX2Output::Active()) {
            // GX2 is this thread's: release it here, before main() gives up the foreground
            WiiUPerf::SetPhase("split-gx2-shutdown");
            Common::Log::Stop();
            GX2Output::Shutdown();
            WiiUPerf::SetPhase("split-return");
            WiiUPerf::StopWatchdog();
            return ret;
        }
    } else if (GX2Output::Active()) {
        // Relaunch for the next run, or the Wii U Menu; ProcUI is ours
        if (Battery::WantRelaunch())
            LOG_INFO(Frontend, "[battery] relaunching for the next run");
        WiiUPerf::SetPhase(Battery::WantRelaunch() ? "relaunch-call" : "menu-call");
        Common::Log::Stop();
        if (KeyOn("cemuexit", false))
            GX2Output::Shutdown(); // Cemu test: no menu/relaunch, straight to the teardown
        else
            GX2Output::ExitTo(Battery::WantRelaunch());
        printf("CITRA_GX2_EXITED\n");
        WiiUPerf::SetPhase("return");
        WiiUPerf::StopWatchdog();
        return ret;
    } else if (Battery::WantRelaunch()) {
        // Relaunch for the next run. SDL turns ProcUI's EXITING into SDL_QUIT (and then won't
        // launch the menu itself). Wait up to 2 min for it: if SDL_Quit runs before EXITING, it
        // calls SYSLaunchMenu on top of the pending relaunch (suspected console hang). The
        // watchdog's phase markers show where an exit stops.
        LOG_INFO(Frontend, "[battery] relaunching for the next run");
        WiiUPerf::SetPhase("relaunch-call");
        SYSRelaunchTitle(0, nullptr);
        WiiUPerf::SetPhase("relaunch-pump");
        SDL_Event event;
        bool quit = false;
        for (u32 start = GX2Output::Ticks(); !quit && GX2Output::Ticks() - start < 120000;) {
            while (SDL_PollEvent(&event)) {
                if (event.type == SDL_QUIT)
                    quit = true;
                else if (event.type == SDL_APP_WILLENTERBACKGROUND)
                    WiiUPerf::SetPhase("relaunch-background");
            }
            SDL_Delay(5);
        }
        WiiUPerf::SetPhase(quit ? "relaunch-quit-seen" : "relaunch-no-quit");
    }
    WiiUPerf::SetPhase("log-stop");
    Common::Log::Stop();
    WiiUPerf::SetPhase("sdl-quit");
    SDL_Quit();
    WiiUPerf::SetPhase("return");
    WiiUPerf::StopWatchdog();
    return ret;
}
