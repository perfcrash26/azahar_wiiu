// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <sys/stat.h>
#include "azahar_wiiu/ui/ui.h"
#include "common/file_util.h"
#include "common/logging/log.h"
#include "core/loader/loader.h"

namespace AzaharUi {

namespace {
// Each frame: up to this many files checked (stat), at most one title read
constexpr int CHECKS_PER_FRAME = 4;

// The SMDH short title of a game file; empty for files without a readable one (encrypted,
// unknown format, no icon)
std::string ReadTitle(const std::string& path) {
    try {
        const auto loader = Loader::GetLoader(path);
        std::vector<u8> icon;
        if (!loader || loader->ReadIcon(icon) != Loader::ResultStatus::Success)
            return {};
        return TitleText::FromSmdh(icon.data(), icon.size());
    } catch (...) {
        return {};
    }
}
} // namespace

GameTitles::GameTitles(bool on_, const std::string& dir_, const std::vector<std::string>& games_,
                       const std::string& cache_file_)
    : on(on_), dir(dir_), games(games_), cache_file(cache_file_), titles(games_.size()) {
    if (!on)
        return;
    std::string text;
    if (FileUtil::Exists(cache_file))
        FileUtil::ReadFileToString(true, cache_file, text);
    cache = TitleText::Parse(text);
    // Shown at once; checked against the file sizes frame by frame (Step)
    for (std::size_t i = 0; i < games.size(); i++) {
        if (const auto it = cache.find(games[i]); it != cache.end())
            titles[i] = it->second.title;
    }
}

GameTitles::~GameTitles() {
    if (dirty)
        Save();
}

const std::string& GameTitles::Get(std::size_t i) const {
    static const std::string none;
    return i < titles.size() ? titles[i] : none;
}

void GameTitles::Step() {
    if (!on)
        return;
    int reads = 0;
    for (int checks = 0; checks < CHECKS_PER_FRAME && reads == 0 && next < games.size(); checks++, next++) {
        const std::string& name = games[next];
        struct stat st {};
        if (::stat((dir + name).c_str(), &st) != 0)
            continue;
        const u64 size = static_cast<u64>(st.st_size);
        if (const std::string* title = TitleText::Lookup(cache, name, size)) {
            titles[next] = *title;
            continue;
        }
        titles[next] = ReadTitle(dir + name);
        cache[name] = TitleText::Entry{size, titles[next]};
        dirty = true;
        reads++;
        LOG_INFO(Frontend, "Game title: {} -> \"{}\"", name, titles[next]);
    }
    if (next == games.size() && dirty)
        Save();
}

// titles.txt with the entries of the games in the folder now
void GameTitles::Save() {
    TitleText::Cache kept;
    for (const std::string& name : games) {
        if (const auto it = cache.find(name); it != cache.end())
            kept.insert(*it);
    }
    const std::string text = TitleText::Serialize(kept);
    if (FileUtil::WriteStringToFile(true, cache_file, text) != text.size())
        LOG_WARNING(Frontend, "Game titles: could not write {}", cache_file);
    dirty = false;
}

} // namespace AzaharUi
