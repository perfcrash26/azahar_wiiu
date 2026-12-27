// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <atomic>
#include <memory>
#include <gx2/event.h>
#include "azahar_wiiu/ui/ui.h"
#include "common/logging/log.h"
#include "common/wiiu/home.h"
#include "core/core.h"

namespace AzaharUi::LoadScreen {

namespace {
constexpr int COLS = W / GLYPH_W - 2;
constexpr int STAGES_Y = 56, STAGE_H = 14, NOTE_Y = 112;
constexpr u32 HOLD_CAP_MS = 60000; // the loading screen drops after this even if the game has shown nothing

bool armed = false;
std::string game_name; // the SMDH title, else the file name
std::string file_name;
std::atomic<bool> holding = false; // FirstFrame shown, held until the game draws (Hold)
u32 hold_start = 0;
u32 hold_seconds = 0;
std::unique_ptr<Screen> hold_screen;

std::string Clip(const std::string& text, int cols) {
    return static_cast<int>(text.size()) > cols ? text.substr(0, cols - 3) + "..." : text;
}

// `text` in lines of at most `cols` characters, broken at spaces where it can
std::vector<std::string> Wrap(const std::string& text, int cols) {
    std::vector<std::string> lines;
    std::string rest = text;
    while (static_cast<int>(rest.size()) > cols) {
        std::size_t cut = rest.rfind(' ', cols);
        if (cut == std::string::npos || cut == 0)
            cut = cols;
        lines.push_back(rest.substr(0, cut));
        rest = rest.substr(rest[cut] == ' ' ? cut + 1 : cut);
    }
    if (!rest.empty())
        lines.push_back(rest);
    return lines;
}

void DrawHeader(Canvas& canvas) {
    canvas.Clear();
    canvas.Text(GLYPH_W, 8, Clip(game_name, COLS), TITLE);
    if (file_name != game_name)
        canvas.Text(GLYPH_W, 20, Clip(file_name, COLS), HINT);
}

// `seconds`: the time the current stage has taken, shown once past 0
void DrawStages(Canvas& canvas, Stage stage, u32 seconds = 0) {
    static constexpr const char* LABELS[] = {"reading file", "starting game", "first frame"};
    const int current = static_cast<int>(stage);
    for (int i = 0; i < 3; i++) {
        const int y = STAGES_Y + i * STAGE_H;
        if (i < current)
            canvas.Text(GLYPH_W * 2, y, std::string("+ ") + LABELS[i], HINT);
        else if (i == current)
            canvas.Text(GLYPH_W * 2, y,
                        std::string("> ") + LABELS[i] + "..." +
                            (seconds ? " " + std::to_string(seconds) + " s" : ""),
                        SELECTED_TEXT);
        else
            canvas.Text(GLYPH_W * 2, y, std::string("  ") + LABELS[i], HINT);
    }
    if (stage == Stage::FirstFrame) {
        canvas.Text(GLYPH_W * 2, NOTE_Y, "Shaders build in the background as the game needs them:", TEXT);
        canvas.Text(GLYPH_W * 2, NOTE_Y + 10, "the first minutes of a new game may stutter.", TEXT);
    }
}

std::string ResultText(u32 result) {
    using Status = Core::System::ResultStatus;
    switch (static_cast<Status>(result)) {
    case Status::ErrorGetLoader:
        return "Not a 3DS game file this build can read.";
    case Status::ErrorSystemMode:
        return "Could not read the game's system mode (damaged or encrypted file?).";
    case Status::ErrorLoader_ErrorEncrypted:
        return "The game is encrypted: use a decrypted copy.";
    case Status::ErrorLoader_ErrorInvalidFormat:
        return "The game file is damaged or in a format this build cannot read.";
    case Status::ErrorLoader_ErrorGbaTitle:
        return "GBA Virtual Console games are not supported.";
    case Status::ErrorSystemFiles:
        return "3DS system files are missing (" AZAHAR_WIIU_HOME_SD "sysdata/).";
    case Status::ErrorN3DSApplication:
        return "This game needs a New 3DS.";
    default:
        return "The game could not be loaded.";
    }
}

// A frame on both screens; the texture is freed once the GPU is done with it
void ShowOnce(const Canvas& canvas) {
    Screen screen;
    screen.Show(canvas);
}
} // namespace

void Arm(const std::string& path, const std::string& title) {
    const std::size_t slash = path.rfind('/');
    file_name = slash == std::string::npos ? path : path.substr(slash + 1);
    game_name = title.empty() ? file_name : title;
    armed = true;
    Show(Stage::ReadingFile);
}

void Show(Stage stage) {
    if (!armed)
        return;
    Canvas canvas;
    DrawHeader(canvas);
    DrawStages(canvas, stage);
    ShowOnce(canvas);
    if (stage == Stage::FirstFrame) { // up until the game draws something (Hold)
        armed = false;
        holding = true;
        hold_start = GX2Output::Ticks();
        hold_seconds = 0;
    }
}

bool Holding() {
    return holding;
}

bool Hold(bool drawn) {
    if (!holding)
        return false;
    const u32 ms = GX2Output::Ticks() - hold_start;
    if (drawn || ms >= HOLD_CAP_MS) {
        holding = false;
        hold_screen.reset();
        LOG_INFO(Frontend, "Loading screen: {} after {} ms", drawn ? "the game draws" : "cap reached", ms);
        return false;
    }
    if (ms / 1000 != hold_seconds) { // the elapsed seconds, once a second
        hold_seconds = ms / 1000;
        if (!hold_screen)
            hold_screen = std::make_unique<Screen>();
        Canvas canvas;
        DrawHeader(canvas);
        DrawStages(canvas, Stage::FirstFrame, hold_seconds);
        hold_screen->Show(canvas);
    }
    return true;
}

void Failed(u32 result, const std::string& details) {
    if (!armed)
        return;
    armed = false;
    Canvas canvas;
    DrawHeader(canvas);
    canvas.Text(GLYPH_W * 2, STAGES_Y, "Could not start the game.", TITLE);
    int y = STAGES_Y + STAGE_H;
    const std::string reason = ResultText(result) + " (code " + std::to_string(result) + ")";
    for (const std::string& line : Wrap(reason, COLS - 2)) {
        canvas.Text(GLYPH_W * 2, y, line, TEXT);
        y += 10;
    }
    for (const std::string& line : Wrap(details, COLS - 2)) {
        if (y > H - 32)
            break;
        canvas.Text(GLYPH_W * 2, y, line, HINT);
        y += 10;
    }
    canvas.Text(GLYPH_W, H - 16, "Press A to return to the Wii U Menu", HINT);
    LOG_INFO(Frontend, "Loading screen: load failed ({}), waiting for a button", result);
    Screen screen;
    // Buttons already held count only once released
    u32 previous = ReadButtons();
    while (GX2Output::ProcessMessages()) {
        const u32 buttons = ReadButtons();
        if (buttons & ~previous)
            break;
        previous = buttons;
        screen.Show(canvas);
        GX2WaitForVsync();
    }
}

} // namespace AzaharUi::LoadScreen
