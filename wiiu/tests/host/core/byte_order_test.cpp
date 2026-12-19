// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Big-endian host fixes: guest structs the game reads as they are must hold little-endian values on
// every host. Each struct: values written through its fields land as little-endian bytes at the
// 3DS offsets (layout), and little-endian bytes read back as the values (round trip). On a
// little-endian host this checks the layout only; the big-endian build of these tests (ppc-be.cmake,
// run under qemu) checks the byte order itself.
#include <cstddef>
#include <cstring>
#include <string>
#include <catch2/catch_test_macros.hpp>
#include <boost/serialization/access.hpp> // directory_backend.h relies on an earlier include
#include "core/file_sys/directory_backend.h"
#include "core/hle/applets/erreula.h"
#include "core/hle/applets/mii_selector.h"
#include "core/hle/service/cfg/cfg.h"
#include "core/hle/service/cfg/cfg_byte_order.h"
#include "core/hle/service/frd/frd.h"
#include "core/hle/service/fs/fs_user.h"
#include "core/hle/service/ptm/ptm.h"

namespace {

// value's n little-endian bytes at p
bool IsLe(const void* p, u64 value, std::size_t n) {
    const auto* b = static_cast<const u8*>(p);
    for (std::size_t i = 0; i < n; i++)
        if (b[i] != static_cast<u8>(value >> (8 * i)))
            return false;
    return true;
}

void PutLe(void* p, u64 value, std::size_t n) {
    auto* b = static_cast<u8*>(p);
    for (std::size_t i = 0; i < n; i++)
        b[i] = static_cast<u8>(value >> (8 * i));
}

template <typename T>
const u8* At(const T& s, std::size_t offset) {
    return reinterpret_cast<const u8*>(&s) + offset;
}

} // namespace

TEST_CASE("byte order: fs directory entries (name UTF-16LE, size)", "[core][byteorder][fs]") {
    FileSys::Entry e{};
    const std::u16string name = u"Pok\u00e9mon";
    for (std::size_t i = 0; i < name.size(); i++)
        e.filename[i] = static_cast<u16>(name[i]);
    e.file_size = 0x0102030405060708ull;
    CHECK(IsLe(At(e, offsetof(FileSys::Entry, filename)), u'P', 2));
    CHECK(IsLe(At(e, offsetof(FileSys::Entry, filename) + 6), 0xE9, 2));
    CHECK(IsLe(At(e, offsetof(FileSys::Entry, file_size)), 0x0102030405060708ull, 8));
    CHECK(e.Name() == name);

    FileSys::Entry r{};
    PutLe(reinterpret_cast<u8*>(&r) + offsetof(FileSys::Entry, filename), u'A', 2);
    PutLe(reinterpret_cast<u8*>(&r) + offsetof(FileSys::Entry, file_size), 77, 8);
    CHECK(r.Name() == u"A");
    CHECK(r.file_size == 77u);
}

TEST_CASE("byte order: ptm gamecoin.dat", "[core][byteorder][ptm]") {
    using Service::PTM::GameCoin;
    static_assert(sizeof(GameCoin) == 0x14);
    GameCoin c{};
    c.magic = 0x4F00;
    c.total_coins = 300;
    c.total_coins_on_date = 10;
    c.step_count = 0x00012345;
    c.last_step_count = 0x00000678;
    c.year = 2026;
    CHECK(IsLe(At(c, 0x0), 0x4F00, 4));
    CHECK(IsLe(At(c, 0x4), 300, 2));
    CHECK(IsLe(At(c, 0x6), 10, 2));
    CHECK(IsLe(At(c, 0x8), 0x00012345, 4));
    CHECK(IsLe(At(c, 0xC), 0x678, 4));
    CHECK(IsLe(At(c, 0x10), 2026, 2));
    GameCoin r{};
    PutLe(&r, 0x4F00, 4);
    PutLe(reinterpret_cast<u8*>(&r) + 4, 299, 2);
    CHECK(r.magic == 0x4F00u);
    CHECK(r.total_coins == 299);
}

TEST_CASE("byte order: cfg user name block", "[core][byteorder][cfg]") {
    using Service::CFG::UsernameBlock;
    UsernameBlock b{};
    b.username[0] = u'A';
    b.username[1] = 0x00E9;
    b.ng_word = 0x11223344;
    CHECK(IsLe(At(b, 0x0), u'A', 2));
    CHECK(IsLe(At(b, 0x2), 0xE9, 2));
    CHECK(IsLe(At(b, offsetof(UsernameBlock, ng_word)), 0x11223344, 4));
}

TEST_CASE("byte order: cfg repair finds blocks older builds saved big-endian", "[core][byteorder][cfg]") {
    using namespace Service::CFG::ByteOrder;
    // 62.0f stored big-endian: 42 78 00 00, read little-endian
    CHECK(StereoBlockInHostOrder(0x00007842));
    CHECK_FALSE(StereoBlockInHostOrder(0x42780000));
    CHECK(UsernameInHostOrder(0x4100));  // "A" stored big-endian
    CHECK_FALSE(UsernameInHostOrder(0x0041));
    CHECK_FALSE(UsernameInHostOrder(0));
    CHECK_FALSE(UsernameInHostOrder(0x3042)); // a kana: low byte set
}

TEST_CASE("byte order: frd game, screen name, comment", "[core][byteorder][frd]") {
    using namespace Service::FRD;
    Game g{};
    g.title_id = 0x0004000000055D00ull;
    g.version = 0x0410;
    CHECK(IsLe(At(g, 0), 0x0004000000055D00ull, 8));
    CHECK(IsLe(At(g, 8), 0x0410, 2));
    ScreenName n{};
    n.name[0] = u'S';
    n.name[9] = 0x30A2;
    CHECK(IsLe(At(n, 0), u'S', 2));
    CHECK(IsLe(At(n, 18), 0x30A2, 2));
    Comment c{};
    c.name[15] = 0x0102;
    CHECK(IsLe(At(c, 30), 0x0102, 2));
}

TEST_CASE("byte order: fs program info", "[core][byteorder][fs]") {
    using Service::FS::ProgramInfo;
    ProgramInfo p{};
    p.program_id = 0x000400000F700000ull;
    p.media_type = Service::FS::MediaType::SDMC;
    CHECK(IsLe(At(p, 0), 0x000400000F700000ull, 8));
    CHECK(IsLe(At(p, 8), static_cast<u64>(Service::FS::MediaType::SDMC), 4));
}

TEST_CASE("byte order: applet parameters (error / EULA, Mii selector)", "[core][byteorder][applets]") {
    using Param = HLE::Applets::ErrEula::ErrEulaParam;
    Param e{};
    e.error_code = -0x1234;
    e.language = 1;
    e.message[0] = u'E';
    e.result = 0x87654321;
    CHECK(IsLe(At(e, offsetof(Param, error_code)), static_cast<u32>(-0x1234), 4));
    CHECK(IsLe(At(e, offsetof(Param, language)), 1, 2));
    CHECK(IsLe(At(e, offsetof(Param, message)), u'E', 2));
    CHECK(IsLe(At(e, offsetof(Param, result)), 0x87654321, 4));

    using HLE::Applets::MiiConfig;
    MiiConfig m{};
    m.title[0] = u'M';
    m.initially_selected_mii_index = 3;
    m.magic_value = 0x13DE28CF;
    CHECK(IsLe(At(m, offsetof(MiiConfig, title)), u'M', 2));
    CHECK(IsLe(At(m, offsetof(MiiConfig, initially_selected_mii_index)), 3, 4));
    CHECK(IsLe(At(m, offsetof(MiiConfig, magic_value)), 0x13DE28CF, 4));
}
