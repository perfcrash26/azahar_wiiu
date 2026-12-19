// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The kept measurement hooks: meas repeat-draw hashes (measrep) and the CITRA_WIIU_OPHIST report.

#include "azahar_wiiu/battery/battery.h"
#include "azahar_wiiu/diag/measure.h"
#include "video_core/wiiu_meas.h"

#ifdef CITRA_WIIU_OPHIST
void WiiUOphistReport(); // arm_dyncom_interpreter.cpp
#endif

namespace Measure {

void Configure() {
    WiiUMeas::g_repeat = WiiUMeas::g_on && Battery::Flag("measrep", false); // meas: repeat-draw hashes
}

void Report(u32) {
#ifdef CITRA_WIIU_OPHIST
    WiiUOphistReport();
#endif
}

} // namespace Measure
