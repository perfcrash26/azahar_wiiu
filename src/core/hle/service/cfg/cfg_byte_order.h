// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Older big-endian (Wii U) builds saved two config blocks in host byte order: the stereo camera floats
// and the user name. Module::RepairBigEndianBlocks finds them with these rules (values as read
// little-endian from the block). Pure, host unit test wiiu/tests/host/core/byte_order_test.cpp.
#pragma once

#include "common/common_types.h"

namespace Service::CFG::ByteOrder {

/// The stereo camera block's first float is 62.0f (0x42780000); saved big-endian it reads swapped
constexpr bool StereoBlockInHostOrder(u32 first_word) {
    return first_word == 0x00007842;
}

/// The user name's first UTF-16 unit has a zero low byte (U+4100 for "A"): saved big-endian
constexpr bool UsernameInHostOrder(u16 first_char) {
    return first_char != 0 && (first_char & 0xFF) == 0;
}

} // namespace Service::CFG::ByteOrder
