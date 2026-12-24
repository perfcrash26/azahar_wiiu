// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <string>
#include "common/common_types.h"

namespace InputWiiU {

/// Registers the "wiiu" input engine and maps the 3DS controls to the first controller
void Init();

/// Reads controller state (all connected controllers) and ORs in extra buttons, e.g. from an
/// input script; call once per frame from the emulation thread
void Poll(u32 extra_buttons = 0);

/// Battery runs: ignore the controllers (and GamePad touch), only scripted input counts, so a
/// drifting stick or a stray touch can't change the run
void SetScriptOnly(bool script_only);
bool ScriptOnly();

/// Circle Pad from the input script, -100 to 100, y up (0 0: the controller's)
void SetScriptStick(int x, int y);

/// Button bit for a 3DS button name (A, B, X, Y, L, R, ZL, ZR, UP, DOWN, LEFT, RIGHT, START,
/// SELECT); 0 if unknown
u32 ButtonBit(const std::string& name);

/// SDL-free frontend: GamePad touch in 854x480 GamePad pixels (read by Poll); false if none
bool Touch(int* x, int* y);

/// Save-state hotkey held: the left stick click (not mapped to any 3DS button), on any pad;
/// the frontend saves after ~1 s
bool SaveHotkeyHeld();
/// Save-state hotkey pressed: one GamePad TV button press since the last call (native frontend
/// only; false otherwise); the frontend saves at once
bool SaveHotkeyPressed();
/// A short GamePad rumble (save-state confirmation)
void Rumble();
void Shutdown();

} // namespace InputWiiU
