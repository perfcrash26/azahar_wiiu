// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstdint>
#include <memory>
#include <SDL.h>
#include "azahar_wiiu/app/app.h"
#include "azahar_wiiu/app/session.h"
#include "azahar_wiiu/battery/battery.h"
#include "azahar_wiiu/diag/coreinit_exports.h"
#include "azahar_wiiu/input/input_wiiu.h"
#include "azahar_wiiu/output/gx2_output.h"
#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "core/core.h"
#include "core/frontend/applets/default_applets.h"
#include "core/frontend/image_interface.h"
#include "input_common/main.h"

int main(int argc, char** argv);

namespace App {

namespace {
void LogBuild() {
    LOG_INFO(Frontend, "Azahar Wii U {} {} ({})", Common::g_scm_branch, Common::g_scm_desc,
             Common::g_build_date);
    // Load address of the code, to map the profiler's host PCs to the ELF (link address of main
    // minus this = offset)
    LOG_INFO(Frontend, "anchor main={:08x}", reinterpret_cast<std::uintptr_t>(&main));
}

// GX2 (the SDL-free frontend) or SDL video and joysticks
bool InitVideo() {
    if (GX2Output::Active())
        return GX2Output::Init();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_JOYSTICK) < 0) {
        LOG_CRITICAL(Frontend, "SDL_Init failed: {}", SDL_GetError());
        return false;
    }
    return true;
}

void InitInput() {
    InputCommon::Init();
    InputWiiU::Init();
    InputWiiU::SetScriptOnly(Battery::Active() && Battery::Flag("deterministic", true));
}
} // namespace

int AppMain(const Launch& launch) {
    LogBuild();
    DumpCoreinitExports();
    Battery::FlushLog();
    if (!InitVideo())
        return 1;
    ApplyDefaultSettings();
    ApplyStartupKeys(launch.split);
    InitInput();

    auto& system = Core::System::GetInstance();
    Frontend::RegisterDefaultApplets(system);
    system.RegisterImageInterface(std::make_shared<Frontend::ImageInterface>());
    int ret = 0;
    {
        Session session(system, launch);
        ret = session.Run();
    }
    return ExitApp(ret, launch.split);
}

} // namespace App
