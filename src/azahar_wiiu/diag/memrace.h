// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

namespace Core {
class System;
}

namespace FastmemTools {

/// memrace=<frame>: forces the race between an access and the GPU thread (un)marking its page: core 0
/// marks and unmarks one unused linear-heap page while this thread reads, writes and copies it for 5 s.
/// MEMRACE line: accesses, wrong values, accesses that had to be done again (0 = race not hit)
void MemRace(Core::System& system);

} // namespace FastmemTools
