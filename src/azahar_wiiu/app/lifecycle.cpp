// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// gx2core2 (the default with the SDL-free frontend; gx2core2=0 turns it off): this thread (core 1)
// only runs ProcUI; SDL, GX2 and the GPU work run on the app thread on core 2. With the JIT the
// emulation thread then keeps core 1 (the codegen core) and the GPU thread is on. SDL sees ProcUI
// already running and leaves it to us. HOME pauses through GX2Output's handshake (this thread <->
// the GX2 thread); HOME -> Close ends the process.

#include <atomic>
#include <cstdio>
#include <coreinit/foreground.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <proc_ui/procui.h>
#include <sysapp/launch.h>
#include "azahar_wiiu/app/app.h"
#include "azahar_wiiu/battery/battery.h"
#include "azahar_wiiu/output/gx2_output.h"
#include "common/wiiu/udplog.h"
#include "video_core/wiiu/gpu_thread/idle_rules.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"

namespace App {

namespace {
namespace AppThread {
OSThread thread;
alignas(16) u8 stack[4 * 1024 * 1024];
std::atomic<bool> done{false};
Launch launch;
int ret;

int Main(int, const char**) {
    ret = AppMain(launch);
    done = true;
    return 0;
}

void Start(const Launch& l) {
    launch = l;
    OSCreateThread(&thread, Main, 0, nullptr, stack + sizeof(stack), sizeof(stack), 16,
                   OS_THREAD_ATTRIB_AFFINITY_CPU2);
    OSSetThreadName(&thread, "Azahar app (SDL, GX2)");
    OSResumeThread(&thread);
}
} // namespace AppThread

// Every ProcUI status change goes to the UDP log (HOME -> Close debugging)
void Note(const char* what) {
    char line[96];
    const int n = std::snprintf(line, sizeof(line), "[azahar procui] %s", what);
    if (n > 0)
        udplog_raw(line, n);
}

void Sleep(u32 ms) {
    OSSleepTicks(OSMillisecondsToTicks(ms));
}

// Never hand the foreground back while GX2 still uses it: wait for the GX2 thread (it answers at
// its next frame; HOME during loading waits for the first one)
void WaitForGx2Release() {
    for (u32 tries = 1; GX2Output::Active() && !AppThread::done &&
                        !GX2Output::HomeRelease(VideoCore::IdleRules::HomeWaitMs);
         tries++) {
        if (VideoCore::IdleRules::PollDue(tries)) // no frame for a second: a hung game, or a long load
            VideoCore::GpuThread::PollWhenIdle();
    }
}

// In the background: wait for the foreground again (resume, false) or ProcUI's exit (true)
bool WaitInBackground() {
    for (ProcUIStatus last = PROCUI_STATUS_RELEASE_FOREGROUND;;) {
        const ProcUIStatus status = ProcUIProcessMessages(TRUE);
        if (status != last) {
            char what[48];
            std::snprintf(what, sizeof(what), "background status %d", static_cast<int>(status));
            Note(what);
            last = status;
        }
        if (status == PROCUI_STATUS_IN_FOREGROUND) {
            GX2Output::HomeResume();
            return false;
        }
        if (status == PROCUI_STATUS_EXITING) {
            Note("exiting: HomeQuit");
            GX2Output::HomeQuit();
            return true;
        }
        if (status == PROCUI_STATUS_RELEASE_FOREGROUND)
            ProcUIDrawDoneRelease();
        Sleep(10);
    }
}

// HOME: the GX2 thread frees the foreground (GX2Output::HomeRelease), we tell ProcUI, then wait
// for the foreground again or ProcUI's exit. True when ProcUI is exiting (HOME -> Close)
bool ServeProcUI() {
    while (!AppThread::done) {
        if (ProcUIProcessMessages(TRUE) == PROCUI_STATUS_RELEASE_FOREGROUND) {
            Note("release-foreground: waiting for the GX2 thread");
            WaitForGx2Release();
            Note("gx2 released; ProcUIDrawDoneRelease");
            ProcUIDrawDoneRelease();
            if (WaitInBackground())
                return true;
        }
        Sleep(10);
    }
    return false;
}

// After the app thread: relaunch (battery) or the menu, then ProcUI until it says EXITING
void LeaveToMenu() {
    // SDL is gone (GX2 shut down on core 2): its foreground callbacks must not run now
    ProcUIClearCallbacks();
    if (Battery::WantRelaunch())
        SYSRelaunchTitle(0, nullptr);
    else
        SYSLaunchMenu();
    for (bool exiting = false; !exiting;) {
        switch (ProcUIProcessMessages(TRUE)) {
        case PROCUI_STATUS_RELEASE_FOREGROUND:
            ProcUIDrawDoneRelease();
            break;
        case PROCUI_STATUS_EXITING:
            exiting = true;
            break;
        default:
            Sleep(5);
            break;
        }
    }
}
} // namespace

int RunSplit(const Launch& launch) {
    if (GX2Output::Active())
        GX2Output::SetExternalProcUI(true);
    ProcUIInit(&OSSavesDone_ReadyToRelease);
    AppThread::Start(launch);
    // HOME -> Close: the GX2 thread parks for good once the foreground is gone (a GX2 call after
    // that froze the console), so no orderly shutdown: a moment for the log, then end the process
    // (ProcUI is EXITING, so that returns to the Wii U Menu)
    if (ServeProcUI()) {
        Sleep(300);
        Note("exit after Close (QuickExit)");
        QuickExit(0);
    }
    int result = 0;
    OSJoinThread(&AppThread::thread, &result);
    LeaveToMenu();
    if (GX2Output::Active() && !(launch.battery && Battery::Flag("fullexit", false)))
        QuickExit(AppThread::ret); // as on the unsplit path (ProcUI left up: _Exit ends the process)
    ProcUIShutdown();
    return AppThread::ret;
}

} // namespace App
