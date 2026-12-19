// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include_next <netdb.h>

// nsysnet doesn't support it; 0 makes it a no-op when translating 3DS flags
#ifndef AI_NUMERICSERV
#define AI_NUMERICSERV 0
#endif
