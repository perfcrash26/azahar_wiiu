// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Globals the Wii U frontends (azahar_wiiu, azahar_ref) define and citra_core reads, for test
// builds of those configurations (CITRA_WIIU_FRONTEND)
#include "common/wiiu/perf.h"

#ifdef CITRA_WIIU_FRONTEND
bool wiiu_entropy_fixed = false;
#endif
