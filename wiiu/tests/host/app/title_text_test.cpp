// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// azahar_wiiu/ui/title_text.h: the menu's game titles (6x8 font mapping, SMDH short title,
// titles.txt cache).
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "azahar_wiiu/ui/title_text.h"

using namespace AzaharUi::TitleText;

namespace {
// An SMDH with `title` (UTF-16, written little-endian) as the short title of `language`
std::vector<u8> MakeSmdh(std::size_t language, std::u16string_view title) {
    std::vector<u8> smdh(0x36C0, 0);
    smdh[0] = 'S', smdh[1] = 'M', smdh[2] = 'D', smdh[3] = 'H';
    u8* p = smdh.data() + 8 + language * 0x200;
    for (std::size_t i = 0; i < title.size(); i++) {
        p[2 * i] = static_cast<u8>(title[i] & 0xFF);
        p[2 * i + 1] = static_cast<u8>(title[i] >> 8);
    }
    return smdh;
}
} // namespace

TEST_CASE("titles: font mapping", "[app][titles]") {
    CHECK(FontChar(U'A') == 'A');
    CHECK(FontChar(U'~') == '~');
    CHECK(FontChar(U'\t') == ' ');
    CHECK(FontChar(U'\u00E9') == 'e'); // é
    CHECK(FontChar(U'\u00C9') == 'E'); // É
    CHECK(FontChar(U'\u00F1') == 'n'); // ñ
    CHECK(FontChar(U'\u00DF') == 's'); // ß
    CHECK(FontChar(U'\u00FF') == 'y'); // ÿ
    CHECK(FontChar(U'\u0141') == 'L'); // Ł
    CHECK(FontChar(U'\u0160') == 'S'); // Š
    CHECK(FontChar(U'\u0178') == 'Y'); // Ÿ
    CHECK(FontChar(U'\uFF21') == 'A'); // full-width A
    CHECK(FontChar(U'\u2019') == '\'');
    CHECK(FontChar(U'\u2013') == '-');
    CHECK(FontChar(U'\u2122') == 0); // TM dropped
    CHECK(FontChar(U'\u00AE') == 0); // (R) dropped
    CHECK(FontChar(U'\u3042') == '?'); // hiragana a
    CHECK(FontChar(U'\u0080') == '?');
    CHECK(FontChar(U'\u00A2') == '?');
}

TEST_CASE("titles: UTF-16 to font text", "[app][titles]") {
    CHECK(ToFont(u"Pok\u00E9mon\u2122 X") == "Pokemon X");
    CHECK(ToFont(u"a\U0001F600b") == "a?b"); // surrogate pair: one '?'
    CHECK(ToFont(u"a\xD800" u"b") == "a?b"); // stray high surrogate
    CHECK(ToFont(std::u16string_view(u"ab\0cd", 5)) == "ab"); // stops at NUL
    CHECK(ToFont(u"\u30DE\u30EA\u30AA") == "???");
}

TEST_CASE("titles: SMDH short title", "[app][titles]") {
    auto smdh = MakeSmdh(1, u"  Pok\u00E9mon Omega Ruby ");
    CHECK(FromSmdh(smdh.data(), smdh.size()) == "Pokemon Omega Ruby");
    // no English title: the first language with one
    smdh = MakeSmdh(0, u"\uFF2D\uFF41\uFF52\uFF49\uFF4F");
    CHECK(FromSmdh(smdh.data(), smdh.size()) == "Mario");
    // not an SMDH, too short, empty
    smdh[0] = 'X';
    CHECK(FromSmdh(smdh.data(), smdh.size()).empty());
    smdh = MakeSmdh(1, u"Short");
    CHECK(FromSmdh(smdh.data(), 0x100).empty());
    CHECK(FromSmdh(nullptr, 0).empty());
    smdh = MakeSmdh(1, u"");
    CHECK(FromSmdh(smdh.data(), smdh.size()).empty());
}

TEST_CASE("titles: cache parse, serialize, round trip", "[app][titles]") {
    const Cache cache = Parse("nsmb2.cci\t1048576\tNew SUPER MARIO BROS. 2\r\n"
                              "enc.3ds\t4096\t\n"
                              "bad line without tabs\n"
                              "nosize.cci\t\tTitle\n"
                              "badsize.cci\t12x\tTitle\n"
                              "\t5\tno name\n"
                              "has space.3dsx\t77\tHome brew\n"
                              "nsmb2.cci\t2097152\tlater line wins");
    REQUIRE(cache.size() == 3);
    CHECK(cache.at("nsmb2.cci").size == 2097152);
    CHECK(cache.at("nsmb2.cci").title == "later line wins");
    CHECK(cache.at("enc.3ds").title.empty());
    CHECK(cache.at("has space.3dsx").title == "Home brew");
    const std::string text = Serialize(cache);
    CHECK(text == "enc.3ds\t4096\t\n"
                  "has space.3dsx\t77\tHome brew\n"
                  "nsmb2.cci\t2097152\tlater line wins\n");
    CHECK(Parse(text).size() == 3);
    CHECK(Serialize(Parse(text)) == text);
    // big sizes (> 4 GB) survive
    CHECK(Parse("big.cci\t8589934592\tBig\n").at("big.cci").size == 8589934592ull);
}

TEST_CASE("titles: serialize leaves out names it cannot store, cleans titles", "[app][titles]") {
    Cache cache;
    cache["ok.cci"] = {1, "A\tB"};
    cache["bad\tname.cci"] = {2, "x"};
    cache[""] = {3, "y"};
    CHECK(Serialize(cache) == "ok.cci\t1\tA B\n");
}

TEST_CASE("titles: lookup, stale entry on size change", "[app][titles]") {
    const Cache cache = Parse("a.cci\t100\tGame A\nenc.3ds\t50\t\n");
    const std::string* title = Lookup(cache, "a.cci", 100);
    REQUIRE(title);
    CHECK(*title == "Game A");
    CHECK(Lookup(cache, "a.cci", 101) == nullptr); // size changed: read again
    CHECK(Lookup(cache, "missing.cci", 100) == nullptr);
    title = Lookup(cache, "enc.3ds", 50); // known to have no title
    REQUIRE(title);
    CHECK(title->empty());
}
