// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <sys/socket.h>

// No Unix domain sockets on Wii U; nsysnet rejects AF_UNIX at runtime
#ifndef AF_UNIX
#define AF_UNIX 1
#endif

struct sockaddr_un {
    sa_family_t sun_family;
    char sun_path[108];
};
