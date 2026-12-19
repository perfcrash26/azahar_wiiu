// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

namespace Core {
class System;
}

namespace GuestThreads {

/// One GUESTTHREAD line per emulated thread (all cores): id, name, status, PC, LR and what it waits
/// on (object type, name and id, or the arbiter address). For stalls where the game stops drawing
/// (battery key stuckdump, or automatically after 10 s without a new frame in the plain app)
void Dump(Core::System& system, const char* why);

/// Once per loop: Dump when the frames go on but the game has queued no GX command for 600 frames, and
/// once more 3000 later (key stallwatch, on by default in diag builds)
void Watch(Core::System& system, unsigned frame);

} // namespace GuestThreads
