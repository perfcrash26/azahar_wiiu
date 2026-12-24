// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <atomic>
#include <utility>
#include <SDL.h>
#ifdef CITRA_WIIU_GX2_FRONTEND
#include <padscore/kpad.h>
#include <padscore/wpad.h>
#include <vpad/input.h>
#include "azahar_wiiu/output/gx2_output.h"
#endif
#include "azahar_wiiu/input/input_wiiu.h"
#include "common/settings.h"
#include "core/frontend/input.h"

namespace InputWiiU {

namespace {

// SDL2 Wii U joystick buttons (same order as the Switch port)
enum SdlButton {
    BtnA = 0,
    BtnB,
    BtnX,
    BtnY,
    BtnLStick,
    BtnRStick,
    BtnL,
    BtnR,
    BtnZL,
    BtnZR,
    BtnPlus,
    BtnMinus,
    BtnLeft,
    BtnUp,
    BtnRight,
    BtnDown,
};

constexpr int NumAxes = 4;

std::atomic<u32> buttons{0};
bool script_only = false;
std::array<std::atomic<s16>, NumAxes> axes{};
// GamePad and Pro Controllers; buttons from all of them, sticks from the first that moves
constexpr int MaxJoysticks = 5;
std::array<SDL_Joystick*, MaxJoysticks> joysticks{};

#ifdef CITRA_WIIU_GX2_FRONTEND
// SDL-free frontend: the GamePad (VPAD) and Pro / Classic Controllers (KPAD), mapped to the same
// button bits and axes as the SDL joysticks
bool native = false;
bool touch_down = false;
int touch_x = 0, touch_y = 0;
// Save-state hotkey: a press of the GamePad TV button (its TV menu is off while the app runs); latched
// until the frontend takes it, since the console may report TV only for a short pulse
std::atomic<bool> tv_pressed{false};
bool tv_down = false;

template <std::size_t N>
u32 MapButtons(u32 hold, const std::pair<u32, int> (&map)[N]) {
    u32 bits = 0;
    for (const auto& [mask, bit] : map)
        if (hold & mask)
            bits |= 1u << bit;
    return bits;
}

constexpr std::pair<u32, int> VpadMap[] = {
    {VPAD_BUTTON_A, BtnA},           {VPAD_BUTTON_B, BtnB},         {VPAD_BUTTON_X, BtnX},
    {VPAD_BUTTON_Y, BtnY},           {VPAD_BUTTON_STICK_L, BtnLStick},
    {VPAD_BUTTON_STICK_R, BtnRStick}, {VPAD_BUTTON_L, BtnL},        {VPAD_BUTTON_R, BtnR},
    {VPAD_BUTTON_ZL, BtnZL},         {VPAD_BUTTON_ZR, BtnZR},       {VPAD_BUTTON_PLUS, BtnPlus},
    {VPAD_BUTTON_MINUS, BtnMinus},   {VPAD_BUTTON_LEFT, BtnLeft},   {VPAD_BUTTON_UP, BtnUp},
    {VPAD_BUTTON_RIGHT, BtnRight},   {VPAD_BUTTON_DOWN, BtnDown},
};

// Pro and Classic Controller buttons share their bit values
constexpr std::pair<u32, int> ProMap[] = {
    {WPAD_PRO_BUTTON_A, BtnA},           {WPAD_PRO_BUTTON_B, BtnB},
    {WPAD_PRO_BUTTON_X, BtnX},           {WPAD_PRO_BUTTON_Y, BtnY},
    {WPAD_PRO_BUTTON_STICK_L, BtnLStick}, {WPAD_PRO_BUTTON_STICK_R, BtnRStick},
    {WPAD_PRO_BUTTON_L, BtnL},           {WPAD_PRO_BUTTON_R, BtnR},
    {WPAD_PRO_BUTTON_ZL, BtnZL},         {WPAD_PRO_BUTTON_ZR, BtnZR},
    {WPAD_PRO_BUTTON_PLUS, BtnPlus},     {WPAD_PRO_BUTTON_MINUS, BtnMinus},
    {WPAD_PRO_BUTTON_LEFT, BtnLeft},     {WPAD_PRO_BUTTON_UP, BtnUp},
    {WPAD_PRO_BUTTON_RIGHT, BtnRight},   {WPAD_PRO_BUTTON_DOWN, BtnDown},
};

s16 Axis(float value, bool invert) {
    const float v = std::clamp(invert ? -value : value, -1.0f, 1.0f);
    return static_cast<s16>(v * 32767.0f);
}

void PollNative(u32 extra_buttons) {
    u32 state = extra_buttons;
    std::array<s16, NumAxes> stick{};
    bool stick_set = false;
    auto use_sticks = [&](float lx, float ly, float rx, float ry, bool first) {
        // SDL's axes: y grows downwards
        const std::array<s16, NumAxes> values{Axis(lx, false), Axis(ly, true), Axis(rx, false),
                                              Axis(ry, true)};
        bool moved = false;
        for (const s16 value : values)
            moved |= value > 8000 || value < -8000;
        if (!stick_set && (moved || first)) {
            stick = values;
            stick_set = moved;
        }
    };

    VPADStatus vpad{};
    VPADReadError error = VPAD_READ_SUCCESS;
    if (VPADRead(VPAD_CHAN_0, &vpad, 1, &error) > 0 && error == VPAD_READ_SUCCESS) {
        state |= MapButtons(vpad.hold, VpadMap);
        const bool tv = ((vpad.trigger | vpad.hold) & VPAD_BUTTON_TV) != 0;
        if (tv && !tv_down) // one save per press, however long it is held
            tv_pressed.store(true, std::memory_order_relaxed);
        tv_down = tv;
        use_sticks(vpad.leftStick.x, vpad.leftStick.y, vpad.rightStick.x, vpad.rightStick.y, true);
        VPADTouchData touch{};
        VPADGetTPCalibratedPointEx(VPAD_CHAN_0, VPAD_TP_854X480, &touch, &vpad.tpNormal);
        touch_down = touch.touched && touch.validity == VPAD_VALID;
        touch_x = touch.x;
        touch_y = touch.y;
    }
    for (int chan = 0; chan < 4; chan++) {
        KPADStatus kpad{};
        KPADError kerror = KPAD_ERROR_OK;
        if (KPADReadEx(static_cast<KPADChan>(chan), &kpad, 1, &kerror) == 0 ||
            kerror != KPAD_ERROR_OK)
            continue;
        if (kpad.extensionType == WPAD_EXT_PRO_CONTROLLER) {
            state |= MapButtons(kpad.pro.hold, ProMap);
            use_sticks(kpad.pro.leftStick.x, kpad.pro.leftStick.y, kpad.pro.rightStick.x,
                       kpad.pro.rightStick.y, false);
        } else if (kpad.extensionType == WPAD_EXT_CLASSIC) {
            state |= MapButtons(kpad.classic.hold, ProMap);
            use_sticks(kpad.classic.leftStick.x, kpad.classic.leftStick.y,
                       kpad.classic.rightStick.x, kpad.classic.rightStick.y, false);
        }
    }
    buttons.store(state, std::memory_order_relaxed);
    for (int i = 0; i < NumAxes; i++)
        axes[i].store(stick[i], std::memory_order_relaxed);
}
#endif

class Button final : public Input::ButtonDevice {
public:
    explicit Button(int button_) : button(button_) {}
    bool GetStatus() const override {
        return (buttons.load(std::memory_order_relaxed) >> button) & 1;
    }

private:
    int button;
};

class ButtonFactory final : public Input::Factory<Input::ButtonDevice> {
public:
    std::unique_ptr<Input::ButtonDevice> Create(const Common::ParamPackage& params) override {
        return std::make_unique<Button>(params.Get("button", 0));
    }
};

std::atomic<u32> script_stick{0}; // x << 16 | y (s16 each)

class Analog final : public Input::AnalogDevice {
public:
    explicit Analog(int axis_x_, int axis_y_) : axis_x(axis_x_), axis_y(axis_y_) {}
    std::tuple<float, float> GetStatus() const override {
        const u32 script = script_stick.load(std::memory_order_relaxed);
        if (script && axis_x == 0)
            return {static_cast<s16>(script >> 16) / 100.0f, static_cast<s16>(script & 0xFFFF) / 100.0f};
        const float x = axes[axis_x].load(std::memory_order_relaxed) / 32767.0f;
        const float y = axes[axis_y].load(std::memory_order_relaxed) / 32767.0f;
        return {x, -y};
    }

private:
    int axis_x;
    int axis_y;
};

class AnalogFactory final : public Input::Factory<Input::AnalogDevice> {
public:
    std::unique_ptr<Input::AnalogDevice> Create(const Common::ParamPackage& params) override {
        return std::make_unique<Analog>(params.Get("axis_x", 0), params.Get("axis_y", 1));
    }
};

std::string ButtonParam(int button) {
    return "engine:wiiu,button:" + std::to_string(button);
}

} // namespace

void SetScriptStick(int x, int y) {
    script_stick = static_cast<u32>(static_cast<u16>(x)) << 16 | static_cast<u16>(y);
}

void Init() {
    Input::RegisterFactory<Input::ButtonDevice>("wiiu", std::make_shared<ButtonFactory>());
    Input::RegisterFactory<Input::AnalogDevice>("wiiu", std::make_shared<AnalogFactory>());

    auto& profile = Settings::values.current_input_profile;
    using namespace Settings::NativeButton;
    profile.buttons[A] = ButtonParam(BtnA);
    profile.buttons[B] = ButtonParam(BtnB);
    profile.buttons[X] = ButtonParam(BtnX);
    profile.buttons[Y] = ButtonParam(BtnY);
    profile.buttons[Up] = ButtonParam(BtnUp);
    profile.buttons[Down] = ButtonParam(BtnDown);
    profile.buttons[Left] = ButtonParam(BtnLeft);
    profile.buttons[Right] = ButtonParam(BtnRight);
    profile.buttons[L] = ButtonParam(BtnL);
    profile.buttons[R] = ButtonParam(BtnR);
    profile.buttons[Start] = ButtonParam(BtnPlus);
    profile.buttons[Select] = ButtonParam(BtnMinus);
    profile.buttons[ZL] = ButtonParam(BtnZL);
    profile.buttons[ZR] = ButtonParam(BtnZR);
    profile.buttons[Home] = ButtonParam(BtnRStick);
    profile.analogs[Settings::NativeAnalog::CirclePad] = "engine:wiiu,axis_x:0,axis_y:1";
    profile.analogs[Settings::NativeAnalog::CStick] = "engine:wiiu,axis_x:2,axis_y:3";
    profile.motion_device = "engine:motion_emu";
    profile.touch_device = "engine:emu_window";

#ifdef CITRA_WIIU_GX2_FRONTEND
    native = GX2Output::Active();
    if (native) {
        KPADInit();
        VPADSetTVMenuInvalid(VPAD_CHAN_0, TRUE); // the TV button is the save-state hotkey
        WPADEnableURCC(TRUE);
        return;
    }
#endif
    SDL_InitSubSystem(SDL_INIT_JOYSTICK);
}

void SetScriptOnly(bool value) {
    script_only = value;
}

bool ScriptOnly() {
    return script_only;
}

void Poll(u32 extra_buttons) {
    if (script_only) {
        buttons.store(extra_buttons, std::memory_order_relaxed);
        return; // axes stay at 0
    }
#ifdef CITRA_WIIU_GX2_FRONTEND
    if (native) {
        PollNative(extra_buttons);
        return;
    }
#endif
    const int count = std::min(SDL_NumJoysticks(), MaxJoysticks);
    for (int i = 0; i < count; i++) {
        if (!joysticks[i])
            joysticks[i] = SDL_JoystickOpen(i);
    }
    SDL_JoystickUpdate();
    u32 state = extra_buttons;
    std::array<s16, NumAxes> stick{};
    bool stick_set = false;
    for (SDL_Joystick* joystick : joysticks) {
        if (!joystick)
            continue;
        const int num_buttons = std::min(SDL_JoystickNumButtons(joystick), 32);
        for (int i = 0; i < num_buttons; i++) {
            if (SDL_JoystickGetButton(joystick, i))
                state |= 1u << i;
        }
        std::array<s16, NumAxes> values{};
        bool moved = false;
        for (int i = 0; i < NumAxes && i < SDL_JoystickNumAxes(joystick); i++) {
            values[i] = SDL_JoystickGetAxis(joystick, i);
            moved |= values[i] > 8000 || values[i] < -8000;
        }
        if (!stick_set && (moved || joystick == joysticks[0])) {
            stick = values;
            stick_set = moved;
        }
    }
    buttons.store(state, std::memory_order_relaxed);
    for (int i = 0; i < NumAxes; i++) {
        axes[i].store(stick[i], std::memory_order_relaxed);
    }
}

bool Touch(int* x, int* y) {
#ifdef CITRA_WIIU_GX2_FRONTEND
    *x = touch_x;
    *y = touch_y;
    return native && touch_down;
#else
    return false;
#endif
}

u32 ButtonBit(const std::string& name) {
    static const std::pair<const char*, int> names[] = {
        {"A", BtnA},       {"B", BtnB},         {"X", BtnX},       {"Y", BtnY},
        {"L", BtnL},       {"R", BtnR},         {"ZL", BtnZL},     {"ZR", BtnZR},
        {"UP", BtnUp},     {"DOWN", BtnDown},   {"LEFT", BtnLeft}, {"RIGHT", BtnRight},
        {"START", BtnPlus}, {"SELECT", BtnMinus}, {"LSTICK", BtnLStick}, // (the save-state hotkey)
    };
    for (const auto& [n, bit] : names) {
        if (name == n)
            return 1u << bit;
    }
    return 0;
}

bool SaveHotkeyHeld() {
    return (buttons.load(std::memory_order_relaxed) >> BtnLStick) & 1;
}

bool SaveHotkeyPressed() {
#ifdef CITRA_WIIU_GX2_FRONTEND
    if (native)
        return tv_pressed.exchange(false, std::memory_order_relaxed);
#endif
    return false;
}

void Rumble() {
#ifdef CITRA_WIIU_GX2_FRONTEND
    static u8 pattern[15] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                             0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    VPADControlMotor(VPAD_CHAN_0, pattern, 120); // ~0.25 s
#endif
}

void Shutdown() {
    Input::UnregisterFactory<Input::ButtonDevice>("wiiu");
    Input::UnregisterFactory<Input::AnalogDevice>("wiiu");
#ifdef CITRA_WIIU_GX2_FRONTEND
    if (native) {
        VPADSetTVMenuInvalid(VPAD_CHAN_0, FALSE);
        KPADShutdown();
        return;
    }
#endif
    for (SDL_Joystick*& joystick : joysticks) {
        if (joystick)
            SDL_JoystickClose(joystick);
        joystick = nullptr;
    }
}

} // namespace InputWiiU
