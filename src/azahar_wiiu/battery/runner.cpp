// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The battery runner: picks this launch's run, keeps the state files and the RESULT line.
// Parsing is in config.cpp, hashes and dumps in checkpoint.cpp.

#include <chrono>
#include <cstdio>
#include <sys/stat.h>
#include "azahar_wiiu/battery/battery.h"
#include "azahar_wiiu/battery/config.h"
#include "azahar_wiiu/battery/seed_home.h"
#include "common/file_util.h"
#include "common/logging/log.h"

namespace Battery {

namespace {
bool active = false;
std::string id = "0", name, home, dir, run_dir, last, seed_error;
int run_n = 0, run_of = 0;
Config::Keys values; // global lines, then the run's keys on top
std::vector<std::string> pending_log;

std::string ReadFirstLine(const std::string& path) {
    std::string text;
    if (FileUtil::ReadFileToString(true, path, text) == 0)
        return {};
    return Config::Trim(text.substr(0, text.find('\n')));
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

// battery.cfg from the SD folder, else the content: its path, or empty when there is none
std::string ReadConfigFile(const std::string& sd_home, const std::string& content, std::string& text) {
    for (const std::string& path : {sd_home + "battery.cfg", content + "battery.cfg"}) {
        if (FileUtil::ReadFileToString(true, path, text) > 0)
            return path;
    }
    return {};
}

void MakeRunDir(bool fresh) {
    run_dir = dir + name + "/";
    if (fresh)
        FileUtil::DeleteDirRecursively(run_dir);
    mkdir(run_dir.c_str(), 0777);
}

// seedhome=1: the run folder starts with a copy of the app folder's saves, NAND and system data
// (what a normal launch reads), not empty. The app folder is only read
void SeedRunDir() {
    if (!Flag("seedhome", false))
        return;
    const auto t0 = std::chrono::steady_clock::now();
    SeedHome::Stats stats;
    const bool ok = SeedHome::Seed(home, run_dir, stats);
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0).count();
    Note("[battery] seedhome " + std::string(ok ? "ok" : "FAILED") + ": bytes=" +
         std::to_string(stats.bytes) + " files=" + std::to_string(stats.files) +
         " dirs=" + std::to_string(stats.dirs) + " skipped=" + std::to_string(stats.skipped) +
         " ms=" + std::to_string(ms) + " from " + home + (ok ? "" : " error: " + stats.error));
    if (!ok)
        seed_error = stats.error;
}

// The run named `force_run`, without touching the state files (the reference runner)
bool SelectForced(const std::vector<std::string>& runs, const std::string& force_run,
                  const std::string& cfg) {
    const int i = Config::FindRun(runs, force_run);
    if (i < 0) {
        Note("[battery] no run named " + force_run);
        return false;
    }
    name = force_run;
    Config::AddRunKeys(runs[i], values);
    run_n = run_of = i + 1; // never relaunches
    MakeRunDir(true);
    SeedRunDir();
    active = true;
    Note("[battery] " + id + " run " + name + " (reference, " + cfg + ")");
    return true;
}

// The next run in the list. next.txt is written before the run starts, so a crash or hang
// moves on to the next one
bool SelectNext(const std::vector<std::string>& runs, const std::string& cfg) {
    // A run that started but never wrote its result crashed or hung
    if (const std::string crashed = ReadFirstLine(dir + "pending.txt"); !crashed.empty()) {
        Note("RESULT " + crashed + " status=CRASH");
        WriteText(dir + "last.txt", crashed + ": status=CRASH\n");
    }
    const int next = Config::NextRun(ReadFirstLine(dir + "next.txt"), runs.size());
    WriteText(dir + "next.txt", std::to_string((next + 1) % runs.size()) + "\n");
    last = ReadFirstLine(dir + "last.txt");

    const std::string& run = runs[next];
    name = Config::RunName(run);
    Config::AddRunKeys(run, values);
    run_n = next + 1;
    run_of = static_cast<int>(runs.size());
    WriteText(dir + "pending.txt", name + "\n");
    MakeRunDir(Flag("fresh", true));
    SeedRunDir();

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
} // namespace

bool Select(const std::string& sd_home, const std::string& content, const std::string& force_run) {
    std::string text;
    const std::string cfg = ReadConfigFile(sd_home, content, text);
    if (cfg.empty())
        return false;
    Config::File file = Config::Parse(text);
    values = std::move(file.globals);
    if (file.runs.empty())
        return false;
    if (values.count("battery"))
        id = values["battery"];

    home = sd_home;
    const std::string root = sd_home + "battery/";
    dir = root + id + "/";
    mkdir(root.c_str(), 0777);
    mkdir(dir.c_str(), 0777);
    return force_run.empty() ? SelectNext(file.runs, cfg) : SelectForced(file.runs, force_run, cfg);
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
    return it == values.end() ? def : Config::IsOn(it->second);
}

std::vector<u32> Frames(const std::string& key) {
    return Config::ParseFrames(Get(key));
}

const std::string& SeedError() {
    return seed_error;
}

const std::string& RunDir() {
    return run_dir;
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
