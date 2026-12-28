// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// waitskip (Exp7; default on, waitskip=0 turns it off): ends the core slice at the head of a uMovie player busy-wait
// loop when the last iteration changed nothing, so the core's time jumps to the next scheduled event
// (waitskip_rule.h). The thread stays current and ready (no yield, no sleep). Found by code signature at
// load; a guest hook (core/arm/dyncom/guest_hooks.h) on each loop head, so dyncom and the PPC JIT both
// stop there. Key off: Start is never called, nothing installed.

#pragma once

namespace Core {
class System;
}

namespace AzaharWiiU::WaitSkip {

/// After System::Load: scans the static module's text, installs a hook per loop found, logs
/// "WAITSKIP found ..." or "WAITSKIP none". Returns the number of hooks.
int Start(Core::System& system);

} // namespace AzaharWiiU::WaitSkip
