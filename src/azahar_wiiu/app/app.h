// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// The app module's own interface (app/ only): lifecycle, threads, keys and exit.
//
//   main()        main.cpp       log, fatal handlers; runs AppMain here, or (gx2core2, the default)
//                                on the app thread while this thread serves ProcUI (lifecycle.cpp)
//   AppMain       app_main.cpp   GX2 / SDL, settings and keys, input; one Session; exit
//   Session       session.h      the game: load, states, run loop, results
//   EmuThread     emu_thread.cpp the emulation thread (JIT / GPU thread on)
//   keys          keys_apply.cpp feature keys -> settings and modules
//   exit          exit.cpp       quick exit, exit markers, fatal-path markers

#include <functional>
#include "common/common_types.h"

namespace App {

struct Launch {
    int argc = 0;
    char** argv = nullptr;
    bool battery = false; // a battery.cfg run
    bool split = false;   // gx2core2: AppMain on the app thread (core 2), ProcUI on core 1
};

// app_main.cpp
int AppMain(const Launch& launch);

// lifecycle.cpp: gx2core2 (the default with the GX2 frontend)
int RunSplit(const Launch& launch);

// keys_apply.cpp
void ApplyDefaultSettings();
void ApplyStartupKeys(bool split); // GPU present, core0off, vertex workers, audio dump
void ApplyCpuKeys(bool split);     // JIT, GPU thread, emulation core, HLE and audio keys
bool FastmemKey();

// emu_thread.cpp
namespace EmuThread {
// The emulation core: 2, or with the ARM JIT the codegen core (its code runs only there)
extern u32 core;
// Runs `loop` on the emulation thread; this thread serves the GPU thread until it ends
void Run(std::function<void()> loop);
} // namespace EmuThread

// exit.cpp
void InstallFatalHandlers();
// "CITRA_..." markers over the UDP log only (harness)
void Marker(const char* what);
// _Exit after the last log lines: global destructors and atexit handlers are skipped
[[noreturn]] void QuickExit(int ret);
// Unsplit run: after AppMain, QuickExit unless fullexit=1 (battery) or the SDL frontend
int FinishUnsplit(int ret, bool battery);
// After the run: input down, then GX2 / SDL shut down and the menu or a relaunch (by mode)
int ExitApp(int ret, bool split);

} // namespace App
