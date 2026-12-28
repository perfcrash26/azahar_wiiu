// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <atomic>
#include <string>
#include <utility>
#include <vector>
#include "azahar_wiiu/input/save_hotkey.h"
#include "azahar_wiiu/output/gx2_output.h"
#include "core/frontend/emu_window.h"

struct SDL_Window;
struct SDL_Renderer;
struct SDL_Texture;
struct SDL_Rect;
struct GX2Texture;

namespace Core {
class System;
}

class EmuWindow_WiiU : public Frontend::EmuWindow {
public:
    EmuWindow_WiiU(Core::System& system, bool tv_both_screens);
    ~EmuWindow_WiiU() override;

    void PollEvents() override;

    bool IsOpen() const {
        return is_open;
    }

    /// Emulated frames so far (one per PollEvents)
    u32 EmulatedFrames() const {
        return emulated_frames;
    }

    /// Battery: print video/audio hashes at these emulated frames, stop at stop_frame (0 = no)
    void SetCheckpoints(std::vector<u32> frames, u32 stop_frame) {
        hash_frames = std::move(frames);
        stop_at = stop_frame;
    }
    /// "v<frame>=<hash> a<frame>=<hash> ..." for the checkpoints reached
    const std::string& Hashes() const {
        return hashes;
    }
    /// Battery: fast-forward (no draws) to frame ffwd, and time the frames from play_from on
    void SetPlayWindow(u32 ffwd, u32 from) {
        ffwd_until = ffwd;
        play_from = from ? from : ffwd;
    }
    /// "fps_play=<fps> play_frames=<n>" (fps_play=- when the window wasn't reached)
    std::string PlayFps() const;
    bool ReachedStopFrame() const {
        return stop_at && emulated_frames >= stop_at;
    }
    /// Battery save states: savestate=<frame> asks the main loop to save after that frame;
    /// a loaded state continues the frame count from the saved frame
    u32 save_at = 0;
    bool save_requested = false;
    // Save-state hotkey (left stick click held ~1 s, GamePad TV press): a state named after the game and frame
    bool hotkey_save = false;
    InputWiiU::SaveHotkey hotkey;
    /// Battery audio_from=<frame>: the audio hash and counters start over after that frame, so runs
    /// from a save state (made at that frame) and straight runs hash the same audio
    u32 audio_from = 0;
    static void ResetAudioHash();
    void SetFrame(u32 frame) {
        emulated_frames = frame;
        input_frames = frame;
        polled_at = frame;
    }

private:
    void Checkpoint();
    void OnVBlank();
    void StepInput(u32 frame, bool finger);
    /// HOME and the controllers (plain app): PollEvents' input half, without a new frame
    void PollInput();

    struct Output {
        SDL_Window* window = nullptr;
        SDL_Renderer* renderer = nullptr;
        SDL_Texture* top = nullptr;
        SDL_Texture* bottom = nullptr;
        // GPU present: an SDL texture per screen whose GX2Texture is swapped for the emulated
        // display surface each frame (the original is put back before SDL frees it)
        struct Alias {
            SDL_Texture* texture = nullptr;
            int w = 0, h = 0;
            void* saved = nullptr; // the SDL texture's own GX2Texture (heap copy)
        };
        Alias alias[3];
        bool Create(const char* title, int w, int h, u32 flags);
        void Destroy();
    };
    /// GPU present of screen `id` into `dst` (landscape); false: use the CPU path
    bool DrawGpuScreen(Output& out, int id, const SDL_Rect& dst);

    void Present();
    /// SDL-free frontend: the screens straight to the TV and GamePad scan buffers
    void PresentNative();
    /// GPU present of screen `id` into a landscape rectangle (GX2 output); false: CPU path
    bool DrawGpuScreenNative(int id, int x, int y, int w, int h);
    bool GameDrawn();
    void DrawCpuScreenNative(int id, GX2Output::CpuTexture& texture, int x, int y, int w, int h);
    void BlitScreen(int id, SDL_Texture* texture);
    std::pair<unsigned, unsigned> BottomToLayout(int x, int y) const;
    void SetTouch(bool down, int x, int y);

    Core::System& system;
    Output tv;
    Output gamepad;
    bool native = false; // SDL-free frontend (GX2Output::Active)
    GX2Output::CpuTexture native_top, native_bottom;
    bool tv_both_screens = false;
    std::atomic<bool> is_open{true};
    bool touching = false;
    bool finger_down = false;
    int finger_x = 0, finger_y = 0;
    u32 frame_count = 0;
    u32 fps_ticks = 0;
    u32 emulated_frames = 0; // presents (GPU thread when it is on)
    std::atomic<u32> input_frames{0}; // vblanks (emulation thread)
    // Idle input (plain app): the vblank of the last input poll, and whether one is queued. A game
    // waiting for a button without drawing (Pokemon OR's first-run prompt) presents no frames, so
    // PollEvents never ran: A and HOME were never read and the console sat black
    std::atomic<u32> polled_at{0};
    std::atomic<bool> idle_poll_queued{false};
    u32 perf_ticks = 0;
    std::vector<u32> hash_frames;
    u32 stop_at = 0;
    u32 ffwd_until = 0, play_from = 0, play_ticks = 0, play_start_frame = 0;
    u32 steady_ticks = 0, steady_start_frame = 0; // fps_steady: from steady= seconds into the play window
    bool ffwd_on = false;
    void UpdatePlayWindow();
    std::string hashes;
};
