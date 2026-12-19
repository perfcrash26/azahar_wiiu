// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Entry point: UDP log, fatal handlers, stdout / stderr to OSReport, the battery run and the log,
// then AppMain here or (gx2core2) on the app thread. The module map is in app.h.

#include <cstdio>
#include <string>
#include <coreinit/debug.h>
#include <sys/iosupport.h>
#include "azahar_wiiu/app/app.h"
#include "azahar_wiiu/battery/battery.h"
#include "azahar_wiiu/output/gx2_output.h"
#include "azahar_wiiu/storage/settings.h"
#include "common/wiiu/udplog.h"
#include "common/file_util.h"
#include "common/logging/backend.h"
#include "common/logging/filter.h"
#include "common/logging/log.h"
#include "common/wiiu/perf.h"

namespace {
ssize_t OSReportWrite(struct _reent*, void*, const char* ptr, size_t len) {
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

devoptab_t osreport_devoptab = {
    .name = "osreport",
    .write_r = OSReportWrite,
};

void RouteStdioToOSReport() {
    devoptab_list[STD_OUT] = &osreport_devoptab;
    devoptab_list[STD_ERR] = &osreport_devoptab;
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
}

// The log backend and its filter: release builds log nothing (the LOG_ macros compile to nothing,
// common/logging/log.h); else log_filter.txt (e.g. "*:Info Service.GSP:Debug"), default *:Info
void StartLog() {
    Common::Log::Initialize();
    Common::Log::SetColorConsoleBackendEnabled(true); // the only console backend
    Common::Log::Start();
    Common::Log::Filter log_filter;
    std::string filter;
    if (WiiUPerf::kRelease)
        filter = "*:Critical";
    else if (AppStorage::SettingFile("log_filter.txt").empty() ||
             FileUtil::ReadFileToString(true, AppStorage::SettingFile("log_filter.txt"), filter) == 0)
        filter = "*:Info";
    log_filter.ParseFilterString(filter);
    Common::Log::SetGlobalFilter(log_filter);
    LOG_INFO(Frontend, "Log filter: {}", filter);
}
} // namespace

int main(int argc, char** argv) {
    udplog_init();
    App::InstallFatalHandlers();
    RouteStdioToOSReport();

    // Battery (battery.cfg): this launch runs one entry of the list, in its own user directory
    // (CreateFullPath can't walk up to the "fs:/" device root: WiiUHomeDir makes the folder)
    App::Launch launch{argc, argv};
    launch.battery = Battery::Select(AppStorage::HomePath(), AppStorage::ContentPath());
    FileUtil::SetUserPath(launch.battery ? Battery::RunDir() : AppStorage::HomePath());
    StartLog();
#ifdef CITRA_WIIU_GX2_FRONTEND
    // SDL-free frontend by default (p15c); sdl=1 brings SDL back (then no gx2core2 split)
    GX2Output::SetActive(!AppStorage::KeyOn("sdl", false));
#endif
    // gx2core2: the main thread (core 1) only runs ProcUI; AppMain runs on core 2 and owns GX2.
    // The default since p39 (with predicted interrupts: MK7 +88%, NSMB2 +54%) whenever the
    // SDL-free frontend is on; gx2core2=0 turns it off
    launch.split = GX2Output::Active() && AppStorage::KeyOn("gx2core2", true);
    if (launch.split)
        return App::RunSplit(launch);
    return App::FinishUnsplit(App::AppMain(launch), launch.battery);
}
