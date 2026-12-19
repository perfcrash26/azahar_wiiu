// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <sstream>
#include "azahar_wiiu/battery/input_script.h"
#include "azahar_wiiu/input/input_wiiu.h"
#include "common/file_util.h"
#include "common/logging/log.h"

namespace InputScript {

namespace {
std::vector<Action> actions;
std::size_t next_log = 0; // index of the next log/exit action not yet fired
} // namespace

bool Load(const std::string& path) {
    std::string text;
    if (FileUtil::ReadFileToString(true, path, text) == 0)
        return false;
    std::istringstream lines(text);
    std::string line;
    int line_no = 0;
    while (std::getline(lines, line)) {
        line_no++;
        line = line.substr(0, line.find('#'));
        std::istringstream in(line);
        Action action;
        std::string verb;
        if (!(in >> action.frame >> verb))
            continue;
        std::transform(verb.begin(), verb.end(), verb.begin(), ::tolower);
        if (verb == "press") {
            std::string name;
            in >> name;
            std::transform(name.begin(), name.end(), name.begin(), ::toupper);
            action.type = Action::Type::Press;
            action.button_mask = InputWiiU::ButtonBit(name);
            if (!action.button_mask) {
                LOG_ERROR(Frontend, "input script line {}: unknown button {}", line_no, name);
                continue;
            }
            in >> action.frames;
        } else if (verb == "touch") {
            action.type = Action::Type::Touch;
            if (!(in >> action.x >> action.y)) {
                LOG_ERROR(Frontend, "input script line {}: touch needs x y", line_no);
                continue;
            }
            in >> action.frames;
        } else if (verb == "stick") {
            action.type = Action::Type::Stick;
            if (!(in >> action.x >> action.y)) {
                LOG_ERROR(Frontend, "input script line {}: stick needs x y", line_no);
                continue;
            }
            in >> action.frames;
        } else if (verb == "log") {
            action.type = Action::Type::Log;
            std::getline(in >> std::ws, action.text);
        } else if (verb == "exit") {
            action.type = Action::Type::Exit;
        } else {
            LOG_ERROR(Frontend, "input script line {}: unknown action {}", line_no, verb);
            continue;
        }
        action.frames = std::max<u32>(action.frames, 1);
        actions.push_back(action);
    }
    std::stable_sort(actions.begin(), actions.end(),
                     [](const Action& a, const Action& b) { return a.frame < b.frame; });
    LOG_INFO(Frontend, "Input script {}: {} actions", path, actions.size());
    return true;
}

bool Active() {
    return !actions.empty();
}

State Step(u32 frame) {
    State state;
    int stick_x = 0, stick_y = 0;
    for (const Action& action : actions) {
        if (action.frame > frame)
            break;
        const bool held = frame < action.frame + action.frames;
        switch (action.type) {
        case Action::Type::Press:
            if (held)
                state.buttons |= action.button_mask;
            break;
        case Action::Type::Stick:
            if (held) {
                stick_x = std::clamp(action.x, -100, 100);
                stick_y = std::clamp(action.y, -100, 100);
            }
            break;
        case Action::Type::Touch:
            if (held) {
                state.touch = true;
                state.x = std::clamp(action.x, 0, 319);
                state.y = std::clamp(action.y, 0, 239);
            }
            break;
        default:
            break;
        }
    }
    InputWiiU::SetScriptStick(stick_x, stick_y);
    // One-shot actions fire once, in order
    while (next_log < actions.size() && actions[next_log].frame <= frame) {
        const Action& action = actions[next_log++];
        if (action.type == Action::Type::Log)
            LOG_INFO(Frontend, "SCRIPT {} {}", frame, action.text);
        else if (action.type == Action::Type::Exit) {
            LOG_INFO(Frontend, "SCRIPT {} exit", frame);
            state.exit = true;
        }
    }
    return state;
}

} // namespace InputScript
