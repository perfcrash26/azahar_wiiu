// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <charconv>
#include "azahar_wiiu/ui/title_text.h"

namespace AzaharUi::TitleText {

namespace {
// U+00C0-U+00FF and U+0100-U+017F without their accents
constexpr std::string_view LATIN1 = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPsaaaaaaaceeeeiiiidnooooo/ouuuuypy";
constexpr std::string_view LATIN_EXT_A = "AaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGgGgGgHhHhIiIiIiIiIiIiJjKkkLlLlLlL"
                                         "lLlNnNnNnnNnOoOoOoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";

// SMDH: "SMDH", version, reserved, then 16 titles of 0x200 bytes (short 0x80, long 0x100, publisher 0x80)
constexpr std::size_t TITLES_AT = 8, TITLE_BYTES = 0x200, SHORT_CHARS = 0x40, LANGUAGES = 16;
constexpr std::size_t ENGLISH = 1;

char PunctuationChar(char32_t c) {
    switch (c) {
    case 0xA0: // no-break space
    case 0x3000: // ideographic space
        return ' ';
    case 0xA1:
        return '!';
    case 0xA9: // (C)
    case 0xAE: // (R)
    case 0x2122: // TM
        return 0;
    case 0xAB:
    case 0xBB:
    case 0x201C:
    case 0x201D:
    case 0x201E:
    case 0x201F:
        return '"';
    case 0xB4:
    case 0x2018:
    case 0x2019:
    case 0x201A:
    case 0x201B:
        return '\'';
    case 0xB7:
    case 0x2022:
    case 0x2026:
    case 0x30FB:
        return '.';
    default:
        return (c >= 0x2010 && c <= 0x2015) ? '-' : '?';
    }
}

std::string Trim(std::string s) {
    const std::size_t first = s.find_first_not_of(' ');
    if (first == std::string::npos)
        return {};
    return s.substr(first, s.find_last_not_of(' ') - first + 1);
}
} // namespace

char FontChar(char32_t c) {
    if (c < 0x20)
        return ' ';
    if (c < 0x7F)
        return static_cast<char>(c);
    if (c >= 0xC0 && c < 0x100)
        return LATIN1[c - 0xC0];
    if (c >= 0x100 && c < 0x180)
        return LATIN_EXT_A[c - 0x100];
    if (c >= 0xFF01 && c <= 0xFF5E) // full-width ASCII
        return static_cast<char>(c - 0xFEE0);
    return PunctuationChar(c);
}

std::string ToFont(std::u16string_view text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); i++) {
        const char16_t c = text[i];
        if (c == 0)
            break;
        if (c >= 0xD800 && c < 0xE000) { // a surrogate pair (or a stray half): one character
            if (c < 0xDC00 && i + 1 < text.size() && text[i + 1] >= 0xDC00 && text[i + 1] < 0xE000)
                i++;
            out += '?';
            continue;
        }
        if (const char f = FontChar(c))
            out += f;
    }
    return out;
}

std::string FromSmdh(const u8* data, std::size_t size) {
    if (!data || size < TITLES_AT + LANGUAGES * TITLE_BYTES || std::string_view(reinterpret_cast<const char*>(data), 4) != "SMDH")
        return {};
    const auto short_title = [&](std::size_t language) {
        std::u16string text;
        const u8* p = data + TITLES_AT + language * TITLE_BYTES;
        for (std::size_t i = 0; i < SHORT_CHARS; i++)
            text += static_cast<char16_t>(p[2 * i] | (p[2 * i + 1] << 8));
        return Trim(ToFont(text));
    };
    if (std::string title = short_title(ENGLISH); !title.empty())
        return title;
    for (std::size_t language = 0; language < LANGUAGES; language++) {
        if (std::string title = short_title(language); !title.empty())
            return title;
    }
    return {};
}

Cache Parse(std::string_view text) {
    Cache cache;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        const std::size_t tab1 = line.find('\t');
        const std::size_t tab2 = tab1 == std::string_view::npos ? tab1 : line.find('\t', tab1 + 1);
        if (tab1 == 0 || tab2 == std::string_view::npos)
            continue;
        const std::string_view size_text = line.substr(tab1 + 1, tab2 - tab1 - 1);
        u64 size = 0;
        const auto [ptr, ec] = std::from_chars(size_text.data(), size_text.data() + size_text.size(), size);
        if (ec != std::errc{} || ptr != size_text.data() + size_text.size() || size_text.empty())
            continue;
        cache[std::string(line.substr(0, tab1))] = Entry{size, std::string(line.substr(tab2 + 1))};
    }
    return cache;
}

std::string Serialize(const Cache& cache) {
    std::string out;
    for (const auto& [name, entry] : cache) {
        if (name.empty() || name.find_first_of("\t\r\n") != std::string::npos)
            continue;
        std::string title = entry.title;
        for (char& c : title) {
            if (c == '\t' || c == '\r' || c == '\n')
                c = ' ';
        }
        out += name + '\t' + std::to_string(entry.size) + '\t' + title + '\n';
    }
    return out;
}

const std::string* Lookup(const Cache& cache, const std::string& name, u64 size) {
    const auto it = cache.find(name);
    return it != cache.end() && it->second.size == size ? &it->second.title : nullptr;
}

} // namespace AzaharUi::TitleText
