// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstdlib>
#include <sstream>
#include "azahar_wiiu/battery/config.h"

namespace Battery::Config {

std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    std::size_t a = s.find_first_not_of(" \t");
    return a == std::string::npos ? std::string{} : s.substr(a);
}

void ParseKeys(const std::string& text, char sep, Keys& out) {
    std::stringstream in(text);
    std::string item;
    while (std::getline(in, item, sep)) {
        item = Trim(item);
        const std::size_t eq = item.find('=');
        if (eq != std::string::npos)
            out[Trim(item.substr(0, eq))] = Trim(item.substr(eq + 1));
    }
}

File Parse(const std::string& text) {
    File file;
    std::stringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        line = Trim(line.substr(0, line.find('#')));
        if (line.empty())
            continue;
        if (line.rfind("run=", 0) == 0)
            file.runs.push_back(line.substr(4));
        else
            ParseKeys(line, '\n', file.globals);
    }
    return file;
}

std::string RunName(const std::string& run) {
    return Trim(run.substr(0, run.find(';')));
}

void AddRunKeys(const std::string& run, Keys& out) {
    if (const std::size_t semi = run.find(';'); semi != std::string::npos)
        ParseKeys(run.substr(semi + 1), ';', out);
}

int FindRun(const std::vector<std::string>& runs, const std::string& name) {
    for (std::size_t i = 0; i < runs.size(); i++) {
        if (RunName(runs[i]) == name)
            return static_cast<int>(i);
    }
    return -1;
}

int NextRun(const std::string& next_txt, std::size_t runs) {
    const int next = std::atoi(next_txt.c_str());
    return next < 0 || next >= static_cast<int>(runs) ? 0 : next;
}

bool IsOn(const std::string& value) {
    return value != "0" && value != "false" && value != "no";
}

std::vector<u32> ParseFrames(const std::string& list) {
    std::vector<u32> out;
    std::stringstream in(list);
    std::string item;
    while (std::getline(in, item, ','))
        if (const long v = std::atol(item.c_str()); v > 0)
            out.push_back(static_cast<u32>(v));
    return out;
}

} // namespace Battery::Config
