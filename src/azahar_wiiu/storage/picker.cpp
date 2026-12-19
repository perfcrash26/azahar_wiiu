// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cctype>
#include <vector>
#include <dirent.h>
#include <gx2/event.h>
#include <gx2/state.h>
#include "azahar_wiiu/output/gx2_output.h"
#include "azahar_wiiu/storage/picker.h"
#include "azahar_wiiu/storage/settings.h"
#include "azahar_wiiu/ui/ui.h"
#include "common/common_types.h"
#include "common/logging/log.h"

namespace Picker {
namespace {

using namespace AzaharUi;

// The menu is drawn on the ui canvas (426x240, scaled 3x on the TV, 2x on the GamePad, point sampling)
constexpr int LIST_Y = 28, ROW_H = 10;
constexpr int ROWS = (H - LIST_Y - 24) / ROW_H;
constexpr int COLS = W / GLYPH_W - 2;
constexpr int NAME_COLS = 32; // gametitles: file names cut here, the titles after them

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

std::string Shorten(const std::string& name, int cols) {
    std::string shown = name.substr(0, name.rfind('.'));
    if (static_cast<int>(shown.size()) > cols)
        shown = shown.substr(0, cols - 3) + "...";
    return shown;
}

// gametitles: the file names on this page share a column (at most NAME_COLS), the titles follow it
int NameColumn(const std::vector<std::string>& games, const GameTitles& titles, int top) {
    int cols = 0;
    bool any_title = false;
    for (int i = top; i < top + ROWS && i < static_cast<int>(games.size()); i++) {
        cols = std::max(cols, static_cast<int>(Shorten(games[i], NAME_COLS).size()));
        any_title |= !titles.Get(i).empty();
    }
    return any_title ? cols : 0;
}

void RenderTitle(Canvas& canvas, int y, int name_cols, const std::string& title, bool selected) {
    const int cols = COLS - name_cols - 2;
    if (title.empty() || cols < 4)
        return;
    const std::string shown =
        static_cast<int>(title.size()) > cols ? title.substr(0, cols - 3) + "..." : title;
    canvas.Text(GLYPH_W * (1 + name_cols + 2), y, shown, selected ? TEXT : HINT);
}

void Render(Canvas& canvas, const std::vector<std::string>& games, const GameTitles& titles,
            int selected, int top, const std::string& dir) {
    canvas.Clear();
    // "Azahar Exp4 diag (build 2734, 8622acc17)": a photo of the menu names the exact build
    const std::string title = "Azahar " + Version::Level() + " " + Version::Build() + " - choose a game";
    canvas.Text(GLYPH_W, 8, Shorten(title, COLS), TITLE);
    if (games.empty()) {
        canvas.Text(GLYPH_W, LIST_Y, "No games found.", TEXT);
        canvas.Text(GLYPH_W, LIST_Y + 2 * ROW_H, "Put .cci, .cxi, .3ds or .3dsx files in", TEXT);
        canvas.Text(GLYPH_W, LIST_Y + 3 * ROW_H, Shorten(dir + ".", COLS), TEXT);
        canvas.Text(GLYPH_W, H - 16, "A: back to the Wii U Menu", HINT);
        return;
    }
    const int name_cols = NameColumn(games, titles, top); // 0: no titles, names as before
    for (int row = 0; row < ROWS && top + row < static_cast<int>(games.size()); row++) {
        const int i = top + row;
        const int y = LIST_Y + row * ROW_H;
        if (i == selected)
            canvas.Fill(GLYPH_W / 2, y - 1, W - GLYPH_W, ROW_H, HIGHLIGHT);
        canvas.Text(GLYPH_W, y, Shorten(games[i], name_cols ? NAME_COLS : COLS),
                    i == selected ? SELECTED_TEXT : TEXT);
        if (name_cols)
            RenderTitle(canvas, y, name_cols, titles.Get(i), i == selected);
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
    Screen screen;
    GameTitles titles(AppStorage::KeyOn("gametitles", true), dir, games, AppStorage::HomePath("titles.txt"));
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

        titles.Step();
        Render(canvas, games, titles, selected, top, dir);
        screen.Show(canvas);
        GX2WaitForVsync();
    }
    LOG_INFO(Frontend, "Game picker: {}", chosen.empty() ? "nothing chosen" : chosen);
    if (!chosen.empty() && AppStorage::KeyOn("loadscreen", true))
        LoadScreen::Arm(chosen, titles.Get(selected));
    return chosen;
}

} // namespace Picker
