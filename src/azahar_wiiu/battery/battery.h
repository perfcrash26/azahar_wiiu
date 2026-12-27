// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <string>
#include <vector>
#include "common/common_types.h"

// Battery: one app runs a list of test runs unattended, one run per launch (fresh process each
// time), and relaunches itself until the list is done. battery.cfg (bundled in the WUHB, or in
// the app's data folder, common/wiiu/home.h) holds "key=value" lines for every run plus one "run=" line per run:
//
//   battery=p1                                   battery id: names the state files
//   deterministic=1                              fixed clock, ticks and entropy (default 1)
//   run=hello;app=hello.3dsx;seconds=30;hash=60,120
//   run=nsmb2;game=wiiu/perfcrash26/azahar/games/nsmb2.cci;input=nsmb2-boot.txt;seconds=300;hash=300,600
//
// Run keys: app (a .3dsx in the WUHB content), game (path relative to the SD root), input
// (input script in the content), seconds (wall-clock cap), frames (stop at that emulated frame),
// hash (frames at which to print video/audio hashes), tv_both, noaudio, fresh (default 1: an
// empty user directory per run, so saves don't carry over and hashes repeat).
// seedhome (default 0): the run directory starts with a copy of the SD folder's sdmc/, nand/ and
// sysdata/ (the player's saves), which is only read.
//
// State in <SD folder>/battery/<id>/: next.txt (number of the next run, written before the
// run starts so a crash or hang moves on), pending.txt (run in progress: a crash leaves it),
// last.txt (previous result). "<SD folder>/battery-norelaunch" returns to the menu after
// each run instead of relaunching (Cemu harness).
namespace Core {
class System;
}

namespace Battery {

// Reads battery.cfg and picks this launch's run (or the run named `force_run`, without touching
// the state files: the Linux reference runner). Call before logging starts; messages are kept
// until FlushLog().
bool Select(const std::string& sd_home, const std::string& content,
            const std::string& force_run = {});
void FlushLog();
bool Active();

const std::string& Name();
// Run key, or `def` when the run doesn't set it
std::string Get(const std::string& key, const std::string& def = {});
bool Flag(const std::string& key, bool def = false);
std::vector<u32> Frames(const std::string& key);
// Directory for this run's user data and profile (ends in '/')
const std::string& RunDir();
// seedhome=1 and the copy into RunDir() failed: why (the run stops with status=SEEDFAIL); else empty
const std::string& SeedError();

// The current screen image (RGBA8, rotated to landscape, `height` rows of 4-byte pixels per
// column: what the frontend uploads) from whichever renderer runs; nullptr if none yet
const std::vector<u8>* ScreenPixels(Core::System& system, int screen_id, u32* height);

// Hashes both screens (RGBA bytes) and the DSP output so far, logs a HASH line and returns
// "v<frame>=<hash> a<frame>=<hash>". Same code in the Wii U and the reference build.
std::string Checkpoint(Core::System& system, u32 frame);
// Emulation thread, at the vblank of `frame` (VideoCore::SetVBlankHook): keeps the DSP hash and
// counters for Checkpoint, which may run later on the GPU thread
void SnapAudio(u32 frame);

// Prints and stores the RESULT line
void Result(const std::string& status, const std::string& fields);
// More runs to go and relaunching allowed
bool WantRelaunch();

} // namespace Battery
