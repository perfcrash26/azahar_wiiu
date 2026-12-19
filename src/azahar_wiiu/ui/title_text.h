// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// Pure parts of the menu's game titles (host-tested, wiiu/tests/host/app/title_text_test.cpp): the
// SMDH short title as text for the 6x8 font, and the titles cache file (titles.txt).

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include "common/common_types.h"

namespace AzaharUi::TitleText {

/// One code point for the 6x8 font (printable ASCII): accented Latin letters lose the accent
/// (é -> e), full-width ASCII narrows, quotes and dashes become ASCII ones, control characters
/// become spaces, (R) (TM) (C) signs are dropped (0), anything else is '?'
char FontChar(char32_t c);
/// UTF-16 (host order) -> font text; surrogate pairs (outside the font anyway) become one '?'
std::string ToFont(std::u16string_view text);

/// The short title of an SMDH (the icon file of a game: little-endian UTF-16): English, else the
/// first language that has one; spaces trimmed. Empty when `data` is not an SMDH.
std::string FromSmdh(const u8* data, std::size_t size);

/// titles.txt: one line per game file, "<file name>\t<size in bytes>\t<title>". An empty title
/// means the file has none (encrypted, unreadable): it is not read again until its size changes.
struct Entry {
    u64 size = 0;
    std::string title;
};
using Cache = std::map<std::string, Entry>;

/// Bad lines are skipped; a repeated name keeps its last line
Cache Parse(std::string_view text);
/// Sorted by name; names that cannot be stored (tab, line break, empty) are left out
std::string Serialize(const Cache& cache);
/// The cached title of `name` if its size is still `size`; null when missing or stale
const std::string* Lookup(const Cache& cache, const std::string& name, u64 size);

} // namespace AzaharUi::TitleText
