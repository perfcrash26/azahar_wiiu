// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// One game session: pick and load the game, start the profiler, load / save states, run the
// emulation loop (here or on the emulation thread), then the results and the core's shutdown.

#include <string>
#include "azahar_wiiu/app/app.h"
#include "azahar_wiiu/output/emu_window_wiiu.h"

namespace Core {
class System;
}

namespace App {

class Session {
public:
    // Finds the game (may show the game picker, so before the window draws anything)
    Session(Core::System& system, const Launch& launch);
    // The whole session; returns the app's exit code (0 = OK)
    int Run();

private:
    void SetUpWindow();
    void LoadAndRun();
    bool LoadGame();
    void StartFastmem();
    void StartProfiler();
    void LoadState();
    void SetUpSaveState();
    void SaveState();
    void SaveStateIfAsked();
    void RunEmulation();
    void Loop();
    bool AutoExitDue();
    bool Step();
    void Finish();

    Core::System& system;
    const Launch launch;
    const std::string path;
    EmuWindow_WiiU window;
    int ret = 0;
    std::string status = "OK";
    u32 load_ms = 0;
    u32 start_ms = 0;
    u32 stop_frame = 0;
    u32 autoexit_ms = 0;
    std::string save_file;
};

} // namespace App
