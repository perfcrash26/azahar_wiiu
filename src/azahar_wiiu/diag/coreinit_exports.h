// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// Once per card: coreinit's run-time function addresses to sd:/wiiu/azahar/coreinit-exports.txt
// (names from coreinit-names.txt in the WUHB content), so profiler PCs in OS code can be named
void DumpCoreinitExports();
