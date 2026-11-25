// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include_next <sys/socket.h>

// nsysnet has no socket timeouts; setsockopt with these fails at runtime (BSD values)
#ifndef SO_RCVTIMEO
#define SO_SNDTIMEO 0x1005
#define SO_RCVTIMEO 0x1006
#endif
