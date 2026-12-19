// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <gx2/event.h>
#include <padscore/kpad.h>
#include <vpad/input.h>
#include "azahar_wiiu/ui/font6x8.h"
#include "azahar_wiiu/ui/ui.h"

namespace AzaharUi {

Canvas::Canvas() : pixels(W * H * 4) {}

void Canvas::Clear() {
    Fill(0, 0, W, H, BACKGROUND);
}

void Canvas::Fill(int x, int y, int w, int h, Rgb c) {
    for (int py = std::max(y, 0); py < std::min(y + h, H); py++) {
        for (int px = std::max(x, 0); px < std::min(x + w, W); px++)
            Put(px, py, c);
    }
}

void Canvas::Text(int x, int y, const std::string& text, Rgb c, int scale) {
    for (const char ch : text) {
        const auto& glyph = picker_font6x8[static_cast<u8>(ch)];
        for (int row = 0; row < GLYPH_H; row++) {
            for (int col = 0; col < GLYPH_W; col++) {
                if (glyph[row] & (0x20 >> col))
                    Fill(x + col * scale, y + row * scale, scale, scale, c);
            }
        }
        x += GLYPH_W * scale;
    }
}

void Canvas::Image(int x, int y, int w, int h, const u8* rgba) {
    for (int iy = 0; iy < h; iy++) {
        for (int ix = 0; ix < w; ix++) {
            const u8* s = &rgba[(iy * w + ix) * 4];
            const int px = x + ix, py = y + iy;
            if (s[3] == 0 || px < 0 || py < 0 || px >= W || py >= H)
                continue;
            u8* d = &pixels[(py * W + px) * 4];
            const int a = s[3];
            Put(px, py, Rgb{static_cast<u8>((s[0] * a + d[0] * (255 - a)) / 255),
                            static_cast<u8>((s[1] * a + d[1] * (255 - a)) / 255),
                            static_cast<u8>((s[2] * a + d[2] * (255 - a)) / 255)});
        }
    }
}

void Canvas::Put(int x, int y, Rgb c) {
    if (x < 0 || y < 0 || x >= W || y >= H)
        return;
    u8* p = &pixels[(y * W + x) * 4];
    p[0] = c.r;
    p[1] = c.g;
    p[2] = c.b;
    p[3] = 255;
}

Screen::Screen() {
    texture.Create(W, H);
}

Screen::~Screen() {
    GX2DrawDone(); // the GPU is done with the texture
    texture.Destroy();
}

void Screen::Show(const Canvas& canvas) {
    static const float u[4] = {0.0f, 1.0f, 1.0f, 0.0f};
    static const float v[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    GX2DrawDone(); // the last frame's draws are done with the texture
    texture.Upload(canvas.Data());
    GX2Output::Begin(GX2Output::Target::TV);
    GX2Output::Draw(*texture.texture, 1, 0, W * 3, H * 3, u, v);
    GX2Output::End();
    GX2Output::Begin(GX2Output::Target::GamePad);
    GX2Output::Draw(*texture.texture, 1, 0, W * 2, H * 2, u, v);
    GX2Output::End();
    GX2Output::Swap();
}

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

} // namespace AzaharUi
