// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// The menu screens of the SDL-free frontend (GX2Output): a 426x240 canvas with a 6x8 font, scaled
// 3x on the TV and 2x on the GamePad, and the buttons that drive it.
//
//   Canvas, Screen, ReadButtons   canvas.cpp
//   GameTitles                    game_titles.cpp (pure parts: title_text.h)
//   LoadScreen                    load_screen.cpp
//   Splash                        splash.cpp (logo: azahar_logo.h)
//   Version                       version.cpp

#include <string>
#include <vector>
#include "azahar_wiiu/output/gx2_output.h"
#include "azahar_wiiu/ui/title_text.h"
#include "common/common_types.h"

namespace AzaharUi {

constexpr int W = 426, H = 240;
constexpr int GLYPH_W = 6, GLYPH_H = 8;

struct Rgb {
    u8 r, g, b;
};
constexpr Rgb BACKGROUND{16, 16, 24}, TEXT{200, 200, 200}, TITLE{240, 200, 80},
    HIGHLIGHT{40, 70, 130}, SELECTED_TEXT{255, 255, 255}, HINT{130, 130, 140};

/// RGBA8 pixels, W x H; text in the 6x8 font (printable ASCII), `scale` times larger
class Canvas {
public:
    Canvas();
    void Clear();
    void Fill(int x, int y, int w, int h, Rgb c);
    void Text(int x, int y, const std::string& text, Rgb c, int scale = 1);
    /// A w x h RGBA8 image, blended over the canvas by its alpha
    void Image(int x, int y, int w, int h, const u8* rgba);
    const u8* Data() const {
        return pixels.data();
    }

private:
    void Put(int x, int y, Rgb c);
    std::vector<u8> pixels;
};

/// The canvas on the TV (3x) and the GamePad (2x), through a CPU texture it owns
class Screen {
public:
    Screen();
    ~Screen();
    Screen(const Screen&) = delete;
    Screen& operator=(const Screen&) = delete;
    /// One frame: waits for the last frame's draws, uploads, draws both targets and swaps
    void Show(const Canvas& canvas);

private:
    GX2Output::CpuTexture texture;
};

enum Button : u32 { Up = 1, Down = 2, Left = 4, Right = 8, Accept = 16 };

/// Held buttons of the GamePad and every Pro / Classic Controller, as Button bits
u32 ReadButtons();

/// The game picker's titles (key gametitles): each game file's SMDH short title, for the 6x8 font.
/// Cached in `cache_file` (titles.txt, see title_text.h) and shown at once; Step() checks a few
/// files a frame (size) and reads at most one missing or stale title. Off: no titles, no file
/// access.
class GameTitles {
public:
    GameTitles(bool on, const std::string& dir, const std::vector<std::string>& games,
               const std::string& cache_file);
    /// Saves the cache if it changed
    ~GameTitles();
    GameTitles(const GameTitles&) = delete;
    GameTitles& operator=(const GameTitles&) = delete;

    /// The title of games[i]; empty when unknown or none
    const std::string& Get(std::size_t i) const;
    /// Once a frame
    void Step();

private:
    void Save();

    const bool on;
    const std::string dir;
    const std::vector<std::string> games;
    const std::string cache_file;
    TitleText::Cache cache;
    std::vector<std::string> titles;
    std::size_t next = 0;
    bool dirty = false;
};

/// The build: Level() "Exp4 diag" (AZAHAR_WIIU_LEVEL, " diag" unless a release build), Build()
/// "(build 2734, 8622acc17)", Line() "Version 2126.2  Exp4 diag  (build ...)" (AZAHAR_WIIU_BASE)
namespace Version {
std::string Level();
std::string Build();
std::string Line();
} // namespace Version

/// The splash screen (key splash): the logo, the version line, the authors, the Azahar / Citra credit line and the
/// experimental-build warning, for 3 s or until A, before the game picker. Battery runs and named games never see it.
namespace Splash {
void Show();
} // namespace Splash

/// The loading screen (key loadscreen): after a game is picked, its name and the loading stage on
/// the menu canvas, left up until the game draws a screen (or 60 s). Only after Arm (the picker):
/// battery runs and other starts never see it.
namespace LoadScreen {
enum class Stage { ReadingFile, StartingGame, FirstFrame };
/// The picked game (full path; its title, or empty): draws the first stage
void Arm(const std::string& path, const std::string& title);
/// Draws `stage` when armed; FirstFrame disarms and starts the hold below
void Show(Stage stage);
/// The present hook (output): while Holding(), Hold(drawn) is true when the present should be
/// skipped, the loading screen kept up (with the seconds waited, redrawn once a second). `drawn`:
/// the game shows a screen it rendered; that, or 60 s, ends the hold.
bool Holding();
bool Hold(bool drawn);
/// When armed: the load result (a Core::System::ResultStatus) and details as text, until a button
/// is pressed or the app is closing; disarms
void Failed(u32 result, const std::string& details);
} // namespace LoadScreen

} // namespace AzaharUi
