// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Parallel vertex shading: helper threads on otherwise idle cores share a draw's vertex shader
// work with the calling thread. The split is static (helper k always gets the k-th contiguous
// range), so results don't depend on timing.

#pragma once

#include <functional>
#include "common/common_types.h"

namespace Pica::VertexWorkers {

/// Starts `helpers` helper threads (0 = off). Wii U: on cores 0 and 2, in that order.
/// Helpers on the two cores other than gpu_core (the core that runs the PICA work)
void Start(u32 helpers, u32 gpu_core = 1);
/// Ends and joins the helpers (before the app exits: no thread may outlive it on the Wii U).
void Stop();
/// Threads sharing the work, the caller included (1 when off).
u32 Count();
/// Calls fn(part, begin, end) for `parts` = Count() contiguous ranges of [0, count): part 0 on the
/// caller, the others on the helpers. Returns once every part is done.
void Run(u32 count, const std::function<void(u32 part, u32 begin, u32 end)>& fn);

} // namespace Pica::VertexWorkers
