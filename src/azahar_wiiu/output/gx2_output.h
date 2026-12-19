// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include "common/common_types.h"

struct GX2Texture;

// The SDL-free Wii U frontend's video output (the default when built with
// CITRA_WIIU_GX2_FRONTEND; battery key / content file "sdl" for the SDL path): GX2 set up directly, TV and GamePad scan buffers, ProcUI foreground
// handling, and the 3DS screens drawn as textured quads.
namespace GX2Output {

/// True when the frontend runs without SDL (chosen once at start)
bool Active();
void SetActive(bool on);
/// gx2core2 split: the main thread (core 1) owns ProcUI; this module, on the GX2 thread, then
/// leaves ProcUI alone (no init, callbacks or message pumping); HOME goes through the handshake below
void SetExternalProcUI(bool on);
/// relblank=1: TV/DRC output off before the foreground (scan buffers) is released (A/B)
extern bool g_release_blank;

/// gx2core2 HOME handshake. The main thread (it pumps ProcUI) calls HomeRelease() on
/// RELEASE_FOREGROUND: the GX2 thread, at its next ProcessMessages, waits for its GPU work and
/// frees the foreground; HomeRelease returns true once it has (false after timeout_ms, e.g. the
/// GX2 thread is gone). Then HomeResume() (back in the foreground: the GX2 thread takes the
/// foreground again and goes on) or HomeQuit() (ProcUI is exiting: ProcessMessages returns false).
bool HomeRelease(u32 timeout_ms);
void HomeResume();
void HomeQuit();

/// ProcUI + GX2 + scan buffers; false if anything failed
bool Init();
void Shutdown();

enum class Target { TV, GamePad };

/// Starts drawing a target (cleared to black). Output size: TV 1280x720, GamePad 854x480.
void Begin(Target target);
/// Draws `texture` into the pixel rectangle (x, y, w, h) of the current target. u[i], v[i] are
/// the texture coordinates (0-1) of the corners top-left, top-right, bottom-right, bottom-left.
/// Alpha is sampled as 1 (the 3DS screens have none).
void Draw(const GX2Texture& texture, int x, int y, int w, int h, const float u[4],
          const float v[4]);
/// Ends the current target (copied to its scan buffer)
void End();
/// Swaps the scan buffers; the backend's GX2 state is reset afterwards
void Swap();

/// A linear RGBA8 texture the CPU fills (the CPU screens): Upload copies `pixels` (rows of
/// width * 4 bytes) into it
struct CpuTexture {
    GX2Texture* texture = nullptr;
    u32 width = 0, height = 0;
    void Create(u32 width, u32 height);
    void Upload(const u8* pixels);
    void Destroy();
};

/// ProcUI messages, once a frame. Returns false when the app must exit. While in the background
/// (HOME menu) it blocks until the app is back in the foreground or told to exit.
bool ProcessMessages();

/// End of the app: relaunch (battery) or go to the Wii U Menu, and wait for ProcUI to exit
void ExitTo(bool relaunch);

/// Milliseconds since start (replaces SDL_GetTicks)
u32 Ticks();

} // namespace GX2Output
