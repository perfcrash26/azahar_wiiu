// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <map>
#include "azahar_wiiu/battery/battery.h"
#include "azahar_wiiu/output/gx2_output.h"
#include "azahar_wiiu/storage/picker.h"
#include "azahar_wiiu/storage/settings.h"
#include "azahar_wiiu/ui/ui.h"
#include "common/file_util.h"
#include "common/wiiu/home.h"

namespace AppStorage {

namespace {
constexpr char Content[] = "fs:/vol/content/";

// One option set. A battery run reads its keys; a normal launch reads settings.txt (SD folder
// wins over the content) with the same key=value syntax, one per line or ';'-separated. The
// defaults are the console-proven settings, so a normal launch runs like the battery kits.
const std::map<std::string, std::string>& PlaySettings() {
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
const FrontendKeys keys;

// The battery run's game: an app in the content, or a path relative to the SD root
std::string BatteryApplication() {
    if (const std::string app = Battery::Get("app"); !app.empty())
        return ContentPath(app);
    return Common::WiiUSdPath(Battery::Get("game"));
}

// game.txt (an absolute fs:/ path, or a path relative to the SD root, e.g.
// "wiiu/perfcrash26/azahar/games/game.cci"), else a boot.* file
std::string NamedApplication() {
    if (const std::string file = SettingFile("game.txt"); !file.empty()) {
        const std::string game = Common::WiiUSdPath(ReadLine(file));
        if (!game.empty())
            return game;
    }
    for (const std::string path : {ContentPath("boot.3dsx"), HomePath("boot.3dsx"), HomePath("boot.cci"),
                                   HomePath("boot.cxi"), HomePath("boot.3ds")}) {
        if (FileUtil::Exists(path))
            return path;
    }
    return {};
}
} // namespace

std::string ContentPath(const std::string& name) {
    return Content + name;
}

std::string HomePath(const std::string& name) {
    return Common::WiiUHome(name.c_str());
}

std::string ReadLine(const std::string& path) {
    std::string text;
    if (FileUtil::ReadFileToString(true, path, text) == 0)
        return {};
    text = text.substr(0, text.find_first_of("\r\n"));
    while (!text.empty() && text.back() == ' ')
        text.pop_back();
    return text;
}

std::string SettingFile(const char* name) {
    for (const std::string dir : {HomePath(), ContentPath()}) {
        if (FileUtil::Exists(dir + name))
            return dir + name;
    }
    return {};
}

const Common::FeatureKeys& Keys() {
    return keys;
}

std::string Key(const char* key, const char* def) {
    return keys.Get(key, def);
}

bool KeyOn(const char* key, bool def) {
    return keys.On(key, def);
}

u32 KeyNum(const char* key, u32 def) {
    return keys.Num(key, def);
}

std::string FindApplication(int argc, char** argv) {
    if (argc > 1)
        return argv[1];
    if (Battery::Active())
        return BatteryApplication();
    if (const std::string named = NamedApplication(); !named.empty())
        return named;
    // Otherwise the splash (key splash) and the game picker: <SD folder>/games/, the last game picked
    // selected
    if (GX2Output::Active()) {
        if (KeyOn("splash", true))
            AzaharUi::Splash::Show();
        const std::string game = Picker::Choose(HomePath("games/"), ReadLine(HomePath("last_game.txt")));
        if (!game.empty())
            FileUtil::WriteStringToFile(true, HomePath("last_game.txt"), game + "\n");
        return game;
    }
    return {};
}

} // namespace AppStorage
