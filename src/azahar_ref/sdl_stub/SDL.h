// No-joystick SDL stand-in for reference builds without SDL2 (the PowerPC qemu build): batteries
// drive input from scripts only, so there are never any joysticks.
#pragma once
#include <cstdint>
#define SDL_INIT_JOYSTICK 0x200u
struct SDL_Joystick;
inline int SDL_InitSubSystem(std::uint32_t) { return 0; }
inline int SDL_NumJoysticks() { return 0; }
inline SDL_Joystick* SDL_JoystickOpen(int) { return nullptr; }
inline void SDL_JoystickClose(SDL_Joystick*) {}
inline void SDL_JoystickUpdate() {}
inline int SDL_JoystickNumButtons(SDL_Joystick*) { return 0; }
inline int SDL_JoystickNumAxes(SDL_Joystick*) { return 0; }
inline std::uint8_t SDL_JoystickGetButton(SDL_Joystick*, int) { return 0; }
inline std::int16_t SDL_JoystickGetAxis(SDL_Joystick*, int) { return 0; }
