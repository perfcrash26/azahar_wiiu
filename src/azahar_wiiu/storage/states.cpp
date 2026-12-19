// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstdio>
#include <sys/stat.h>
#include "azahar_wiiu/storage/states.h"
#include "common/wiiu/home.h"

namespace AppStorage {

bool ReadStateFile(const std::string& path, u32& frame, std::vector<u8>& buffer) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    buffer.assign(size > 4 ? static_cast<std::size_t>(size - 4) : 0, 0);
    const bool ok = std::fread(&frame, 4, 1, f) == 1 &&
                    std::fread(buffer.data(), 1, buffer.size(), f) == buffer.size();
    std::fclose(f);
    return ok;
}

bool WriteStateFile(const std::string& path, u32 frame, const std::vector<u8>& buffer) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f)
        return false;
    const bool ok = std::fwrite(&frame, 4, 1, f) == 1 &&
                    std::fwrite(buffer.data(), 1, buffer.size(), f) == buffer.size();
    return std::fclose(f) == 0 && ok;
}

std::string HotkeyStatePath(const std::string& game_path, u32 frame) {
    std::string stem = game_path.substr(game_path.find_last_of('/') + 1);
    stem = stem.substr(0, stem.find_last_of('.'));
    const std::string dir = Common::WiiUSdPath("wiiu/azahar/states");
    ::mkdir(dir.c_str(), 0777);
    return dir + "/" + stem + "-" + std::to_string(frame) + ".state";
}

} // namespace AppStorage
