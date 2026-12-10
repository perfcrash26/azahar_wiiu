// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <vector>
#include <dirent.h>
#include <gx2/event.h>
#include <gx2/state.h>
#include <padscore/kpad.h>
#include <vpad/input.h>
#include "citra_wiiu/gx2_output.h"
#include "citra_wiiu/picker.h"
#include "citra_wiiu/picker_font.h"
#include "common/common_types.h"
#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "common/wiiu_perf.h"

namespace Picker {
namespace {

// The menu is drawn at 426x240 and scaled 3x on the TV, 2x on the GamePad (point sampling)
constexpr int W = 426, H = 240;
constexpr int GLYPH_W = 6, GLYPH_H = 8;
constexpr int LIST_Y = 28, ROW_H = 10;
constexpr int ROWS = (H - LIST_Y - 24) / ROW_H;
constexpr int COLS = W / GLYPH_W - 2;

enum Button : u32 { Up = 1, Down = 2, Left = 4, Right = 8, Accept = 16 };

struct Rgb {
    u8 r, g, b;
};
constexpr Rgb BACKGROUND{16, 16, 24}, TEXT{200, 200, 200}, TITLE{240, 200, 80},
    HIGHLIGHT{40, 70, 130}, SELECTED_TEXT{255, 255, 255}, HINT{130, 130, 140};

class Canvas {
public:
    Canvas() : pixels(W * H * 4) {}

    void Clear() {
        Fill(0, 0, W, H, BACKGROUND);
    }

    void Fill(int x, int y, int w, int h, Rgb c) {
        for (int py = std::max(y, 0); py < std::min(y + h, H); py++) {
            for (int px = std::max(x, 0); px < std::min(x + w, W); px++)
                Put(px, py, c);
        }
    }

    void Text(int x, int y, const std::string& text, Rgb c) {
        for (const char ch : text) {
            const auto& glyph = picker_font6x8[static_cast<u8>(ch)];
            for (int row = 0; row < GLYPH_H; row++) {
                for (int col = 0; col < GLYPH_W; col++) {
                    if (glyph[row] & (0x20 >> col))
                        Put(x + col, y + row, c);
                }
            }
            x += GLYPH_W;
        }
    }

    const u8* Data() const {
        return pixels.data();
    }

private:
    void Put(int x, int y, Rgb c) {
        if (x < 0 || y < 0 || x >= W || y >= H)
            return;
        u8* p = &pixels[(y * W + x) * 4];
        p[0] = c.r;
        p[1] = c.g;
        p[2] = c.b;
        p[3] = 255;
    }

    std::vector<u8> pixels;
};

bool IsGame(const std::string& name) {
    const std::size_t dot = name.rfind('.');
    if (dot == std::string::npos || name[0] == '.')
        return false;
    std::string ext = name.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
    return ext == "cci" || ext == "cxi" || ext == "3ds" || ext == "3dsx";
}

std::vector<std::string> ListGames(const std::string& dir) {
    std::vector<std::string> games;
    std::string path = dir;
    if (path.size() > 1 && path.back() == '/')
        path.pop_back();
    if (DIR* d = opendir(path.c_str())) {
        while (const dirent* entry = readdir(d)) {
            if (entry->d_type != DT_DIR && IsGame(entry->d_name))
                games.emplace_back(entry->d_name);
        }
        closedir(d);
    }
    std::sort(games.begin(), games.end(), [](const std::string& a, const std::string& b) {
        return std::lexicographical_compare(
            a.begin(), a.end(), b.begin(), b.end(), [](unsigned char x, unsigned char y) {
                return std::tolower(x) < std::tolower(y);
            });
    });
    return games;
}

// Held buttons of the GamePad and every Pro / Classic Controller, as Button bits
u32 ReadButtons() {
    u32 bits = 0;
    VPADStatus vpad{};
    VPADReadError error = VPAD_READ_SUCCESS;
    if (VPADRead(VPAD_CHAN_0, &vpad, 1, &error) > 0 && error == VPAD_READ_SUCCESS) {
        const u32 h = vpad.hold;
        bits |= (h & (VPAD_BUTTON_UP | VPAD_STICK_L_EMULATION_UP)) ? Up : 0;
        bits |= (h & (VPAD_BUTTON_DOWN | VPAD_STICK_L_EMULATION_DOWN)) ? Down : 0;
        bits |= (h & (VPAD_BUTTON_LEFT | VPAD_BUTTON_L | VPAD_BUTTON_ZL)) ? Left : 0;
        bits |= (h & (VPAD_BUTTON_RIGHT | VPAD_BUTTON_R | VPAD_BUTTON_ZR)) ? Right : 0;
        bits |= (h & (VPAD_BUTTON_A | VPAD_BUTTON_PLUS)) ? Accept : 0;
    }
    for (int chan = 0; chan < 4; chan++) {
        KPADStatus kpad{};
        KPADError kerror = KPAD_ERROR_OK;
        if (KPADReadEx(static_cast<KPADChan>(chan), &kpad, 1, &kerror) == 0 ||
            kerror != KPAD_ERROR_OK)
            continue;
        if (kpad.extensionType == WPAD_EXT_PRO_CONTROLLER) {
            const u32 h = kpad.pro.hold;
            bits |= (h & (WPAD_PRO_BUTTON_UP | WPAD_PRO_STICK_L_EMULATION_UP)) ? Up : 0;
            bits |= (h & (WPAD_PRO_BUTTON_DOWN | WPAD_PRO_STICK_L_EMULATION_DOWN)) ? Down : 0;
            bits |= (h & (WPAD_PRO_BUTTON_LEFT | WPAD_PRO_TRIGGER_L | WPAD_PRO_TRIGGER_ZL)) ? Left : 0;
            bits |= (h & (WPAD_PRO_BUTTON_RIGHT | WPAD_PRO_TRIGGER_R | WPAD_PRO_TRIGGER_ZR)) ? Right : 0;
            bits |= (h & (WPAD_PRO_BUTTON_A | WPAD_PRO_BUTTON_PLUS)) ? Accept : 0;
        } else if (kpad.extensionType == WPAD_EXT_CLASSIC) {
            const u32 h = kpad.classic.hold;
            bits |= (h & (WPAD_CLASSIC_BUTTON_UP | WPAD_CLASSIC_STICK_L_EMULATION_UP)) ? Up : 0;
            bits |= (h & (WPAD_CLASSIC_BUTTON_DOWN | WPAD_CLASSIC_STICK_L_EMULATION_DOWN)) ? Down : 0;
            bits |= (h & (WPAD_CLASSIC_BUTTON_LEFT | WPAD_CLASSIC_BUTTON_L | WPAD_CLASSIC_BUTTON_ZL)) ? Left : 0;
            bits |= (h & (WPAD_CLASSIC_BUTTON_RIGHT | WPAD_CLASSIC_BUTTON_R | WPAD_CLASSIC_BUTTON_ZR)) ? Right : 0;
            bits |= (h & (WPAD_CLASSIC_BUTTON_A | WPAD_CLASSIC_BUTTON_PLUS)) ? Accept : 0;
        }
    }
    return bits;
}

std::string Shorten(const std::string& name, int cols) {
    std::string shown = name.substr(0, name.rfind('.'));
    if (static_cast<int>(shown.size()) > cols)
        shown = shown.substr(0, cols - 3) + "...";
    return shown;
}

// "Azahar Exp3 (build 2734, 8622acc17)": the release tag (citra-exp3 -> Exp3; dev builds: "dev"), the build
// number and the commit, so a photo of the menu says exactly which build is on the card
std::string VersionTitle() {
    std::string version = Common::g_build_version;
    if (version.empty() || version == "0")
        version = "dev";
    else if (version.rfind("citra-", 0) == 0)
        version = version.substr(6);
    if (version.rfind("exp", 0) == 0)
        version[0] = 'E';
    if (version != "dev" && !WiiUPerf::kRelease)
        version += " diag"; // builds before the final Exp release keep logging and profiling on
    std::string commit = Common::g_scm_rev; // full hash (GIT-COMMIT or git), or UNKNOWN
    if (commit.size() > 9)
        commit = commit.substr(0, 9);
    return "Azahar " + version + " (build " + Common::g_build_number + ", " + commit + ")";
}

void Render(Canvas& canvas, const std::vector<std::string>& games, int selected, int top,
            const std::string& dir) {
    canvas.Clear();
    canvas.Text(GLYPH_W, 8, Shorten(VersionTitle() + " - choose a game", COLS), TITLE);
    if (games.empty()) {
        canvas.Text(GLYPH_W, LIST_Y, "No games found.", TEXT);
        canvas.Text(GLYPH_W, LIST_Y + 2 * ROW_H, "Put .cci, .cxi, .3ds or .3dsx files in", TEXT);
        canvas.Text(GLYPH_W, LIST_Y + 3 * ROW_H, Shorten(dir + ".", COLS), TEXT);
        canvas.Text(GLYPH_W, H - 16, "A: back to the Wii U Menu", HINT);
        return;
    }
    for (int row = 0; row < ROWS && top + row < static_cast<int>(games.size()); row++) {
        const int i = top + row;
        const int y = LIST_Y + row * ROW_H;
        if (i == selected)
            canvas.Fill(GLYPH_W / 2, y - 1, W - GLYPH_W, ROW_H, HIGHLIGHT);
        canvas.Text(GLYPH_W, y, Shorten(games[i], COLS), i == selected ? SELECTED_TEXT : TEXT);
    }
    canvas.Text(GLYPH_W, H - 16,
                "A: start   Up/Down: choose   L/R: page   (" + std::to_string(selected + 1) + "/" +
                    std::to_string(games.size()) + ")",
                HINT);
}

} // namespace

std::string Choose(const std::string& dir, const std::string& last) {
    const std::vector<std::string> games = ListGames(dir);
    LOG_INFO(Frontend, "Game picker: {} games in {}", games.size(), dir);
    int selected = 0;
    for (std::size_t i = 0; i < games.size(); i++) {
        if (dir + games[i] == last)
            selected = static_cast<int>(i);
    }
    const int count = static_cast<int>(games.size());
    int top = 0;

    Canvas canvas;
    GX2Output::CpuTexture texture;
    texture.Create(W, H);
    const float u[4] = {0.0f, 1.0f, 1.0f, 0.0f};
    const float v[4] = {0.0f, 0.0f, 1.0f, 1.0f};

    // Buttons held at start (e.g. A from launching the app) count only once released
    u32 previous = ReadButtons();
    u32 repeat_at = 0;
    std::string chosen;
    bool done = false;
    while (!done && GX2Output::ProcessMessages()) {
        const u32 now = GX2Output::Ticks();
        const u32 buttons = ReadButtons();
        u32 pressed = buttons & ~previous;
        if (buttons != previous) {
            repeat_at = now + 400;
        } else if ((buttons & (Up | Down | Left | Right)) && now >= repeat_at) {
            pressed |= buttons & (Up | Down | Left | Right);
            repeat_at = now + 80;
        }
        previous = buttons;

        if (pressed & Accept) {
            if (count > 0)
                chosen = dir + games[selected];
            done = true;
        } else if (count > 0) {
            if (pressed & Up)
                selected = (selected + count - 1) % count;
            if (pressed & Down)
                selected = (selected + 1) % count;
            if (pressed & Left)
                selected = std::max(selected - ROWS, 0);
            if (pressed & Right)
                selected = std::min(selected + ROWS, count - 1);
        }
        top = std::clamp(top, selected - ROWS + 1, selected);

        Render(canvas, games, selected, top, dir);
        GX2DrawDone(); // the last frame's draws are done with the texture
        texture.Upload(canvas.Data());
        GX2Output::Begin(GX2Output::Target::TV);
        GX2Output::Draw(*texture.texture, 1, 0, W * 3, H * 3, u, v);
        GX2Output::End();
        GX2Output::Begin(GX2Output::Target::GamePad);
        GX2Output::Draw(*texture.texture, 1, 0, W * 2, H * 2, u, v);
        GX2Output::End();
        GX2Output::Swap();
        GX2WaitForVsync();
    }
    texture.Destroy();
    LOG_INFO(Frontend, "Game picker: {}", chosen.empty() ? "nothing chosen" : chosen);
    return chosen;
}

} // namespace Picker
