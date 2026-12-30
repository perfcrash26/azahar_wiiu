// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>

#include "azahar_wiiu/ui/azahar_logo.h"
#include "azahar_wiiu/ui/ui.h"
#include "common/logging/log.h"

namespace AzaharUi::Splash {

namespace {
constexpr u32 SHOW_MS = 5000; // then the game picker; A skips it
constexpr Rgb WARNING{240, 120, 90};

void Centered(Canvas& canvas, int y, const std::string& text, Rgb c, int scale = 1) {
    const int w = static_cast<int>(text.size()) * GLYPH_W * scale;
    canvas.Text((W - w) / 2, y, text, c, scale);
}

struct BlockLine {
    int y;
    std::string text;
    Rgb color;
};

// Left-aligned lines, the block centered on its longest line.
void LeftBlock(Canvas& canvas, const std::vector<BlockLine>& lines) {
    std::size_t longest = 0;
    for (const BlockLine& line : lines)
        longest = std::max(longest, line.text.size());
    const int x = (W - static_cast<int>(longest) * GLYPH_W) / 2;
    for (const BlockLine& line : lines)
        canvas.Text(x, line.y, line.text, line.color);
}

void Draw(Canvas& canvas) {
    canvas.Clear();
    canvas.Image((W - AZAHAR_LOGO_SIZE) / 2, 10, AZAHAR_LOGO_SIZE, AZAHAR_LOGO_SIZE, azahar_logo_rgba);
    Centered(canvas, 112, "Azahar 3DS Emulator", SELECTED_TEXT, 2);
    LeftBlock(canvas, {
                          {134, "Credits:", TEXT},
                          {146, "   Citra: bunnei, neobrain, many more", TEXT},
                          {158, "   Azahar: PabloMK7, OpenSauce", TEXT},
                          {170, "   Wii U port: perfcrash26 with claude", TEXT},
                          {188, Version::Line(), TITLE},
                          {206, "Experimental build. Not ready for release", WARNING},
                      });
    Centered(canvas, H - 16, "A: continue", HINT);
}
} // namespace

void Show() {
    Canvas canvas;
    Draw(canvas);
    Screen screen;
    LOG_INFO(Frontend, "Splash: {}", Version::Line());
    const u32 start = GX2Output::Ticks();
    u32 previous = ReadButtons(); // A held from launching the app counts only once released
    while (GX2Output::ProcessMessages() && GX2Output::Ticks() - start < SHOW_MS) {
        screen.Show(canvas);
        const u32 buttons = ReadButtons();
        if (buttons & ~previous & Accept)
            break;
        previous = buttons;
    }
}

} // namespace AzaharUi::Splash
