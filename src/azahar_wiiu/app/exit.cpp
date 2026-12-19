// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// How the app ends: the exit paths after a run (menu, relaunch, Cemu teardown), the quick exit,
// and the markers the harness looks for (CITRA_EXIT, CITRA_QUICK_EXIT, ...; their names stay).

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <new>
#include <csignal>
#include <malloc.h>
#include <SDL.h>
#include <sysapp/launch.h>
#include "azahar_wiiu/app/app.h"
#include "azahar_wiiu/battery/battery.h"
#include "azahar_wiiu/input/input_wiiu.h"
#include "azahar_wiiu/output/gx2_output.h"
#include "azahar_wiiu/storage/settings.h"
#include "common/wiiu/udplog.h"
#include "common/logging/backend.h"
#include "common/logging/log.h"
#include "common/wiiu/perf.h"
#include "input_common/main.h"

namespace App {

namespace {
// Exit markers (console relaunch hang after p17 mk7-fix): what runs after main returns
struct ExitMarker {
    ~ExitMarker() {
        Marker("CITRA_STATICS_DONE");
    }
} exit_marker;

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

[[noreturn]] void OnTerminate() {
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
}

// gx2core2: GX2 is this thread's; release it before main() gives up the foreground. main()
// relaunches (or goes to the menu) after this thread ends
int ExitSplitGx2(int ret) {
    WiiUPerf::SetPhase("split-gx2-shutdown");
    Common::Log::Stop();
    GX2Output::Shutdown();
    WiiUPerf::SetPhase("split-return");
    WiiUPerf::StopWatchdog();
    return ret;
}

// GX2 frontend, ProcUI ours: relaunch for the next run, or the Wii U Menu
int ExitGx2(int ret) {
    if (Battery::WantRelaunch())
        LOG_INFO(Frontend, "[battery] relaunching for the next run");
    WiiUPerf::SetPhase(Battery::WantRelaunch() ? "relaunch-call" : "menu-call");
    Common::Log::Stop();
    if (AppStorage::KeyOn("cemuexit", false))
        GX2Output::Shutdown(); // Cemu test: no menu/relaunch, straight to the teardown
    else
        GX2Output::ExitTo(Battery::WantRelaunch());
    printf("CITRA_GX2_EXITED\n");
    WiiUPerf::SetPhase("return");
    WiiUPerf::StopWatchdog();
    return ret;
}

// SDL frontend, relaunch for the next run. SDL turns ProcUI's EXITING into SDL_QUIT (and then
// won't launch the menu itself). Wait up to 2 min for it: if SDL_Quit runs before EXITING, it
// calls SYSLaunchMenu on top of the pending relaunch (suspected console hang). The watchdog's
// phase markers show where an exit stops.
void RelaunchSdl() {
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
} // namespace

void Marker(const char* what) {
    udplog_raw(what, static_cast<int>(std::strlen(what)));
}

void InstallFatalHandlers() {
    std::signal(SIGABRT, [](int) { LogFatal("abort (SIGABRT)"); });
    std::set_new_handler([] {
        LogFatal("operator new failed (out of memory)");
        std::set_new_handler(nullptr); // the retry throws std::bad_alloc
    });
    std::set_terminate(OnTerminate);
    std::atexit([] { Marker("CITRA_ATEXIT"); });
}

// After AppMain everything is shut down by hand (emulation, log, GX2, ProcUI). Global
// destructors and atexit handlers would then run against torn-down OS state; the console
// froze in this window 3 times (p2, p17, p26), never in Cemu. _Exit skips them and still
// runs wut's library teardown. Battery key fullexit=1: the old full exit.
[[noreturn]] void QuickExit(int ret) {
    Marker("CITRA_QUICK_EXIT");
    fflush(stdout);
    udplog_stop();
    std::_Exit(ret);
}

int FinishUnsplit(int ret, bool battery) {
    printf("CITRA_MAIN_RETURN\n");
    if (GX2Output::Active() && !(battery && Battery::Flag("fullexit", false)))
        QuickExit(ret);
    return ret;
}

int ExitApp(int ret, bool split) {
    WiiUPerf::SetPhase("input-shutdown");
    InputWiiU::Shutdown();
    InputCommon::Shutdown();
    printf("CITRA_EXIT %d\n", ret);
    WiiUPerf::SetPhase("exit");
    if (split) {
        if (GX2Output::Active())
            return ExitSplitGx2(ret);
    } else if (GX2Output::Active()) {
        return ExitGx2(ret);
    } else if (Battery::WantRelaunch()) {
        RelaunchSdl();
    }
    WiiUPerf::SetPhase("log-stop");
    Common::Log::Stop();
    WiiUPerf::SetPhase("sdl-quit");
    SDL_Quit();
    WiiUPerf::SetPhase("return");
    WiiUPerf::StopWatchdog();
    return ret;
}

} // namespace App
