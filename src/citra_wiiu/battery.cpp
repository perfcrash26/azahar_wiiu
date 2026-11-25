// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cstdio>
#include <fmt/format.h>
#include <cstdlib>
#include <map>
#include <mutex>
#include <tuple>
#include <sstream>
#include <sys/stat.h>
#include "citra_wiiu/battery.h"
#include "common/file_util.h"
#include "common/logging/log.h"
#include "core/core.h"
#include "video_core/gpu.h"
#include "video_core/renderer_software/renderer_software.h"
#ifdef __WIIU__
#include "common/settings.h"
#include "video_core/renderer_gx2/renderer_gx2.h"
#endif

namespace AudioCore { // dsp_interface.cpp
extern u32 wiiu_audio_hash;
extern u64 wiiu_audio_frames;
extern u64 wiiu_audio_nonzero;
} // namespace AudioCore

namespace Battery {

namespace {
bool active = false;
std::string id = "0", name, dir, run_dir, last;
int run_n = 0, run_of = 0;
std::map<std::string, std::string> values; // global lines, then the run's keys on top
std::vector<std::string> pending_log;

std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    std::size_t a = s.find_first_not_of(" \t");
    return a == std::string::npos ? std::string{} : s.substr(a);
}

std::string ReadFirstLine(const std::string& path) {
    std::string text;
    if (FileUtil::ReadFileToString(true, path, text) == 0)
        return {};
    return Trim(text.substr(0, text.find('\n')));
}

void WriteText(const std::string& path, const std::string& text) {
    if (std::FILE* f = std::fopen(path.c_str(), "w")) {
        std::fputs(text.c_str(), f);
        std::fclose(f);
    }
}

void Note(const std::string& line) {
    pending_log.push_back(line);
}

void ParseKeys(const std::string& text, char sep) {
    std::stringstream in(text);
    std::string item;
    while (std::getline(in, item, sep)) {
        item = Trim(item);
        const std::size_t eq = item.find('=');
        if (eq != std::string::npos)
            values[Trim(item.substr(0, eq))] = Trim(item.substr(eq + 1));
    }
}
} // namespace

bool Select(const std::string& sd_home, const std::string& content, const std::string& force_run) {
    std::string text;
    std::string cfg;
    for (const std::string& path : {sd_home + "battery.cfg", content + "battery.cfg"}) {
        if (FileUtil::ReadFileToString(true, path, text) > 0) {
            cfg = path;
            break;
        }
    }
    if (cfg.empty())
        return false;

    std::vector<std::string> runs;
    std::stringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        line = Trim(line.substr(0, line.find('#')));
        if (line.empty())
            continue;
        if (line.rfind("run=", 0) == 0)
            runs.push_back(line.substr(4));
        else
            ParseKeys(line, '\n');
    }
    if (runs.empty())
        return false;
    if (values.count("battery"))
        id = values["battery"];

    const std::string root = sd_home + "battery/";
    dir = root + id + "/";
    mkdir(root.c_str(), 0777);
    mkdir(dir.c_str(), 0777);

    if (!force_run.empty()) {
        for (std::size_t i = 0; i < runs.size(); i++) {
            if (Trim(runs[i].substr(0, runs[i].find(';'))) != force_run)
                continue;
            name = force_run;
            if (const std::size_t semi = runs[i].find(';'); semi != std::string::npos)
                ParseKeys(runs[i].substr(semi + 1), ';');
            run_n = run_of = static_cast<int>(i) + 1; // never relaunches
            run_dir = dir + name + "/";
            FileUtil::DeleteDirRecursively(run_dir);
            mkdir(run_dir.c_str(), 0777);
            active = true;
            Note("[battery] " + id + " run " + name + " (reference, " + cfg + ")");
            return true;
        }
        Note("[battery] no run named " + force_run);
        return false;
    }

    // A run that started but never wrote its result crashed or hung
    if (const std::string crashed = ReadFirstLine(dir + "pending.txt"); !crashed.empty()) {
        Note("RESULT " + crashed + " status=CRASH");
        WriteText(dir + "last.txt", crashed + ": status=CRASH\n");
    }

    int next = std::atoi(ReadFirstLine(dir + "next.txt").c_str());
    if (next < 0 || next >= static_cast<int>(runs.size()))
        next = 0;
    // Written before the run, so a crash or hang moves on to the next one
    WriteText(dir + "next.txt", std::to_string((next + 1) % runs.size()) + "\n");
    last = ReadFirstLine(dir + "last.txt");

    const std::string& run = runs[next];
    name = Trim(run.substr(0, run.find(';')));
    if (const std::size_t semi = run.find(';'); semi != std::string::npos)
        ParseKeys(run.substr(semi + 1), ';');
    run_n = next + 1;
    run_of = static_cast<int>(runs.size());
    WriteText(dir + "pending.txt", name + "\n");

    run_dir = dir + name + "/";
    if (Flag("fresh", true))
        FileUtil::DeleteDirRecursively(run_dir);
    mkdir(run_dir.c_str(), 0777);

    active = true;
    Note("[battery] " + id + " run " + std::to_string(run_n) + "/" + std::to_string(run_of) +
         ": " + name + " (" + cfg + ")");
    Note("[battery] previous: " + (last.empty() ? std::string("-") : last));
    std::string keys;
    for (const auto& [k, v] : values)
        keys += " " + k + "=" + v;
    Note("[battery] settings:" + keys);
    return true;
}

void FlushLog() {
    for (const std::string& line : pending_log)
        LOG_INFO(Frontend, "{}", line);
    pending_log.clear();
}

bool Active() {
    return active;
}

const std::string& Name() {
    return name;
}

std::string Get(const std::string& key, const std::string& def) {
    const auto it = values.find(key);
    return it == values.end() ? def : it->second;
}

bool Flag(const std::string& key, bool def) {
    const auto it = values.find(key);
    if (it == values.end())
        return def;
    return it->second != "0" && it->second != "false" && it->second != "no";
}

std::vector<u32> Frames(const std::string& key) {
    std::vector<u32> out;
    std::stringstream in(Get(key));
    std::string item;
    while (std::getline(in, item, ','))
        if (const long v = std::atol(item.c_str()); v > 0)
            out.push_back(static_cast<u32>(v));
    return out;
}

const std::string& RunDir() {
    return run_dir;
}

const std::vector<u8>* ScreenPixels(Core::System& system, int screen_id, u32* height) {
    auto& renderer = system.GPU().Renderer();
    const auto screen = static_cast<VideoCore::ScreenId>(screen_id);
#ifdef __WIIU__
    if (Settings::values.graphics_api.GetValue() == Settings::GraphicsAPI::GX2) {
        const auto& info = static_cast<GX2::RendererGX2&>(renderer).Screen(screen);
        *height = info.height;
        return info.pixels.empty() ? nullptr : &info.pixels;
    }
#endif
    const auto& info = static_cast<SwRenderer::RendererSoftware&>(renderer).Screen(screen);
    *height = info.height;
    return info.pixels.empty() ? nullptr : &info.pixels;
}

namespace {
std::mutex snap_mutex;
std::map<u32, std::tuple<u32, u64, u64>> audio_snaps; // frame -> hash, frames, nonzero
} // namespace

void SnapAudio(u32 frame) {
    static const std::vector<u32> hash_frames = Frames("hash");
    if (std::find(hash_frames.begin(), hash_frames.end(), frame) == hash_frames.end())
        return;
    std::scoped_lock lock{snap_mutex};
    audio_snaps[frame] = {AudioCore::wiiu_audio_hash, AudioCore::wiiu_audio_frames,
                          AudioCore::wiiu_audio_nonzero};
}

std::string Checkpoint(Core::System& system, u32 frame) {
    // The vblank snapshot when there is one (GPU thread: the DSP has run on since), else now
    std::tuple<u32, u64, u64> snap;
    bool snapped = false;
    {
        std::scoped_lock lock{snap_mutex};
        if (const auto it = audio_snaps.find(frame); it != audio_snaps.end()) {
            snap = it->second;
            snapped = true;
        }
    }
    if (!snapped)
        snap = {AudioCore::wiiu_audio_hash, AudioCore::wiiu_audio_frames,
                AudioCore::wiiu_audio_nonzero};
    const auto [a_hash, a_frames, a_nonzero] = snap;
    u32 h = 0x811C9DC5u;
    const bool dump = active && Flag("dump");
    for (const auto id : {VideoCore::ScreenId::TopLeft, VideoCore::ScreenId::Bottom}) {
        u32 height = 0;
        const auto* pixels = ScreenPixels(system, static_cast<int>(id), &height);
        if (!pixels)
            continue;
        for (const u8 b : *pixels)
            h = (h ^ b) * 0x01000193u;
        // dump=1: raw RGBA8 rows of `height` pixels (frame-<n>-<top|bottom>-<w>x<h>.rgba), to
        // compare renderers on the PC
        if (dump && height) {
            const u32 rows = static_cast<u32>(pixels->size() / (height * 4));
            const std::string path =
                fmt::format("{}frame-{}-{}-{}x{}.rgba", run_dir, frame,
                            id == VideoCore::ScreenId::TopLeft ? "top" : "bottom", height, rows);
            if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
                std::fwrite(pixels->data(), 1, pixels->size(), f);
                std::fclose(f);
            }
        }
    }
    LOG_INFO(Frontend, "HASH frame={} v={:08x} a={:08x} audio_frames={} audio_nonzero={} tick={}",
             frame, h, a_hash, a_frames, a_nonzero, VideoCore::present_ticks.load());
    return fmt::format("v{}={:08x} a{}={:08x}", frame, h, frame, a_hash);
}

void Result(const std::string& status, const std::string& fields) {
    LOG_INFO(Frontend, "RESULT {} status={} {}", name, status, fields);
    if (!active)
        return;
    WriteText(dir + "last.txt", name + ": status=" + status + " " + fields + "\n");
    std::remove((dir + "pending.txt").c_str());
    if (run_n == run_of)
        LOG_INFO(Frontend, "[battery] {} done: {} runs", id, run_of);
}

bool WantRelaunch() {
    if (!active || run_n >= run_of)
        return false;
    const std::string home = dir.substr(0, dir.rfind("battery/"));
    if (FileUtil::Exists(home + "battery-norelaunch")) {
        LOG_INFO(Frontend, "[battery] not relaunching (battery-norelaunch)");
        return false;
    }
    return true;
}

} // namespace Battery
