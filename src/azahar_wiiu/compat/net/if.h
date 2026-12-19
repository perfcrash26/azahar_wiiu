// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// wut has no network interface API
#define IFNAMSIZ 16

inline unsigned int if_nametoindex(const char*) {
    return 0;
}
