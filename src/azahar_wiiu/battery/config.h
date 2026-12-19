// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// battery.cfg parsing: pure functions (no files, no logging), host-tested
// (wiiu/tests/host/app/battery_config_test.cpp). The format is in battery.h.

#include <map>
#include <string>
#include <vector>
#include "common/common_types.h"

namespace Battery::Config {

using Keys = std::map<std::string, std::string>;

struct File {
    Keys globals;                  // key=value lines outside the runs
    std::vector<std::string> runs; // text after "run=", one per run line
};

// Whitespace (and a trailing '\r') off both ends
std::string Trim(std::string s);
// "k=v<sep>k=v...": items without '=' are ignored; later keys win
void ParseKeys(const std::string& text, char sep, Keys& out);
// The whole file: '#' starts a comment, blank lines are skipped
File Parse(const std::string& text);
// A run line's name (before the first ';') and its keys (after it), added on top of `out`
std::string RunName(const std::string& run);
void AddRunKeys(const std::string& run, Keys& out);
// Index of the run called `name`, or -1
int FindRun(const std::vector<std::string>& runs, const std::string& name);
// next.txt's number, or 0 when it is missing or out of range
int NextRun(const std::string& next_txt, std::size_t runs);
// A flag value: anything but "0", "false" and "no" is on
bool IsOn(const std::string& value);
// "60,120,..." -> frames > 0
std::vector<u32> ParseFrames(const std::string& list);

} // namespace Battery::Config
