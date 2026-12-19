// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstdint>
#include <cstdio>
#include <coreinit/dynload.h>
#include "azahar_wiiu/diag/coreinit_exports.h"
#include "azahar_wiiu/storage/settings.h"
#include "common/file_util.h"
#include "common/logging/log.h"

// Once per card: run-time addresses of coreinit's functions (names from coreinit-names.txt in
// the WUHB content), so profiler PCs in OS code can be named
void DumpCoreinitExports() {
    const std::string out_path = AppStorage::HomePath("coreinit-exports.txt");
    std::string names;
    if (FileUtil::Exists(out_path) ||
        FileUtil::ReadFileToString(true, AppStorage::ContentPath("coreinit-names.txt"), names) == 0)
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
