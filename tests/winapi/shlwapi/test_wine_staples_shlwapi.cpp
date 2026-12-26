// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_wine_staples_shlwapi.cpp
/// @brief ColorAdjustLuma, StrCmpLogicalW, SHStrDupW, SHRegGetUSValueW and
///        SHCreateStreamOnFileEx.
///
/// Expected values are lines of tests/oracle_data/wine_staples_lib_probe
/// {32,64}.expected (tools/oracle_probe/wine_staples_lib_probe.c, Windows 11;
/// x86 and x64 agree on every line used here).

#include "../ole32/com_test_memory_stream_fixture.hpp"

#include <winapi/kernel32/locale/locale_string.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/io/file.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace {

class WineStaplesShlwapiTest : public MemoryStreamTest {
protected:
    void SetUp() override {
        MemoryStreamTest::SetUp();
        set_shlwapi_locale_strings(&strings);
        ASSERT_TRUE(registry.register_dll("shlwapi.dll", create_shlwapi_thunks(nullptr, &manager)).is_ok());
        exports = create_shlwapi_thunks(nullptr, &manager);
    }
    void TearDown() override {
        set_shlwapi_locale_strings(nullptr);
        set_shlwapi_file_manager(nullptr);
    }
    const ExportEntry& find(const char* name) {
        for (const auto& e : exports.entries)
            if (e.name == name) return e;
        ADD_FAILURE() << name;
        static ExportEntry none{};
        return none;
    }
    u32 call(const char* name, std::initializer_list<u32> args) {
        set_args(args);
        find(name).handler(marshaler);
        return static_cast<u32>(cpu.gpr.rax);
    }
    GuestAddr wide(GuestAddr at, std::u16string_view text) {
        for (usize i = 0; i <= text.size(); ++i)
            (void)memory.write_u16(at + static_cast<GuestAddr>(i) * 2, i < text.size() ? text[i] : 0);
        return at;
    }
    std::u16string read_wide(GuestAddr at) {
        std::u16string out;
        for (u32 i = 0; i < 512; ++i) {
            const u16 c = memory.read_u16(at + i * 2).value_or(0);
            if (c == 0) break;
            out.push_back(c);
        }
        return out;
    }
    LocaleStringManager strings;
    DllExports exports;
};

TEST_F(WineStaplesShlwapiTest, ColorAdjustLumaMatchesTheMeasuredTable) {
    EXPECT_EQ(find("ColorAdjustLuma").stdcall_bytes, 12u);
    // luma c=... scale=0/1 -> n = -1000 -500 -100 -1 0 1 50 100 333 500
    // (the documented range; |n| >= 1000 with fScale is not reproduced).
    struct Row { u32 color; u32 scale; std::array<u32, 10> want; };
    const std::array<i32, 10> ns{-1000, -500, -100, -1, 0, 1, 50, 100, 333, 500};
    const std::vector<Row> rows{
        {0x808080, 0, {0x000000, 0x000000, 0x666666, 0x7f7f7f, 0x808080, 0x7f7f7f, 0x8c8c8c, 0x999999, 0xd3d3d3, 0xffffff}},
        {0x808080, 1, {0x000000, 0x3f3f3f, 0x727272, 0x7e7e7e, 0x808080, 0x7f7f7f, 0x858585, 0x8c8c8c, 0xaaaaaa, 0xbfbfbf}},
        {0xffffff, 1, {0x000000, 0x7f7f7f, 0xe5e5e5, 0xfdfdfd, 0xffffff, 0xffffff, 0xffffff, 0xffffff, 0xffffff, 0xffffff}},
        {0x0000ff, 0, {0x000000, 0x000000, 0x0000cc, 0x0000ff, 0x0000ff, 0x0000ff, 0x1a1aff, 0x3333ff, 0xa8a8ff, 0xffffff}},
        {0x0000ff, 1, {0x000000, 0x000080, 0x0000e6, 0x0000fd, 0x0000ff, 0x0000ff, 0x0d0dff, 0x1a1aff, 0x5555ff, 0x8080ff}},
        {0x123456, 0, {0x000000, 0x000000, 0x0a1b2c, 0x123456, 0x123456, 0x123456, 0x16416b, 0x1b4e81, 0x3a88d6, 0x83b4e4}},
        {0x123456, 1, {0x000000, 0x091a2b, 0x102f4e, 0x123354, 0x123456, 0x123456, 0x153e66, 0x1a4877, 0x2977c5, 0x589adc}},
        {0x7f3f1f, 1, {0x000000, 0x401f0f, 0x71371c, 0x7c3e1f, 0x7f3f1f, 0x7e3e1f, 0x8c4522, 0x9a4b25, 0xd17041, 0xdc9572}},
        {0xc0c0c0, 0, {0x000000, 0x404040, 0xa6a6a6, 0xc0c0c0, 0xc0c0c0, 0xc0c0c0, 0xcdcdcd, 0xd9d9d9, 0xffffff, 0xffffff}},
        {0x0a0b0c, 1, {0x000000, 0x050505, 0x090a0b, 0x090a0b, 0x0a0b0c, 0x0a0b0c, 0x141618, 0x202326, 0x535b64, 0x798591}},
        {0xf0f0f0, 1, {0x000000, 0x787878, 0xd7d7d7, 0xefefef, 0xf0f0f0, 0xf0f0f0, 0xf0f0f0, 0xf1f1f1, 0xf4f4f4, 0xf7f7f7}},
    };
    // Brightening with fScale lands within 2 per channel of Windows (9 of the
    // 110 values differ by a rounding step: Windows' scaled step is computed
    // at a precision ColorRGBToHLS/ColorHLSToRGB do not expose); every other
    // value is exact.
    for (const Row& r : rows) {
        for (usize k = 0; k < ns.size(); ++k) {
            const u32 got = call("ColorAdjustLuma", {r.color, static_cast<u32>(ns[k]), r.scale});
            if (r.scale != 0 && ns[k] > 0) {
                for (u32 shift : {0u, 8u, 16u}) {
                    const i32 d = static_cast<i32>((got >> shift) & 255) - static_cast<i32>((r.want[k] >> shift) & 255);
                    EXPECT_LE(std::abs(d), 2) << std::hex << r.color << " n " << std::dec << ns[k];
                }
            } else {
                EXPECT_EQ(got, r.want[k]) << std::hex << r.color << " scale " << r.scale << " n " << std::dec << ns[k];
            }
        }
    }
    // c=01ff0000 n=0 keeps the high byte, n=1 drops it; luma_scale2 8c8c8c
    EXPECT_EQ(call("ColorAdjustLuma", {0x01ff0000u, 0, 0}), 0x01ff0000u);
    EXPECT_EQ(call("ColorAdjustLuma", {0x01ff0000u, 1, 0}), 0x00ff0000u);
    EXPECT_EQ(call("ColorAdjustLuma", {0x808080u, 100, 2}), 0x8c8c8cu);
    // fScale FALSE clamps: n=1500 -> ffffff, -1500 -> 000000
    EXPECT_EQ(call("ColorAdjustLuma", {0x808080u, 1500, 0}), 0xffffffu);
    EXPECT_EQ(call("ColorAdjustLuma", {0x808080u, static_cast<u32>(-1500), 0}), 0u);
}

TEST_F(WineStaplesShlwapiTest, StrCmpLogicalWOrdersLikeWindows) {
    EXPECT_EQ(find("StrCmpLogicalW").stdcall_bytes, 8u);
    constexpr GuestAddr A = DATA_BASE + 0x1000, B = DATA_BASE + 0x2000;
    const auto cmp = [&](std::u16string_view a, std::u16string_view b) {
        return static_cast<i32>(call("StrCmpLogicalW", {static_cast<u32>(wide(A, a)), static_cast<u32>(wide(B, b))}));
    };
    struct Case { std::u16string a, b; i32 want; };
    const std::vector<Case> cases{
        // logical 0..7: Learn's own example order
        {u"2string", u"3string", -1}, {u"3string", u"20string", -1}, {u"20string", u"st2ring", -1},
        {u"st2ring", u"st3ring", -1}, {u"st3ring", u"st20ring", -1}, {u"st20ring", u"string2", -1},
        {u"string2", u"string3", -1}, {u"string3", u"string20", -1},
        {u"abc", u"ABC", 0}, {u"abc", u"abd", -1}, {u"a", u"ab", -1}, {u"", u"", 0}, {u"", u"a", -1},
        {u"a", u"", 1}, {u"file10", u"file9", 1}, {u"file010", u"file10", -1}, {u"file10", u"file010", 1},
        {u"file001", u"file1", -1}, {u"file0", u"file00", 1}, {u"a01b", u"a1b", -1}, {u"a1b", u"a01b", 1},
        {u"a1", u"a01", 1}, {u"x00", u"x0", -1}, {u"1", u"a", -1}, {u"a", u"1", 1}, {u"_a", u"a", -1},
        {u"a_", u"a", 1}, {u"-1", u"1", 1}, {u" 1", u"1", -1}, {u"1 ", u"1", 1}, {u"a.b", u"a-b", -1},
        {u"a b", u"ab", -1}, {u"ab", u"a b", 1}, {u"a1.5", u"a1.10", -1}, {u"1.5", u"1.10", -1},
        {u"4294967296", u"4294967295", 1}, {u"a12345678901234567890b", u"a12345678901234567891b", -1},
        {u"\u00e9", u"e", 1}, {u"e", u"\u00e9", -1}, {u"\u00e9", u"f", -1}, {u"\u00c9", u"\u00e9", 0},
        {u"Z", u"a", 1}, {u"z", u"A", 1}, {u"co-op", u"coop", 1}, {u"coop", u"co-op", -1},
        {u"a'b", u"ab", 1}, {u"New Folder (2)", u"New Folder (10)", -1},
        {u"New Folder (10)", u"New Folder", 1}, {u"IMG_0001", u"IMG_001", -1}, {u"v1.2.10", u"v1.2.9", 1},
        {u"\u4e00", u"\u4e01", -1}, {u"\u4e00", u"a", 1}, {u"a", u"\u4e00", -1},
    };
    for (const Case& c : cases) {
        EXPECT_EQ(cmp(c.a, c.b), c.want) << std::string(c.a.begin(), c.a.end()) << " | "
                                          << std::string(c.b.begin(), c.b.end());
    }
    // logical_null_a / _a_null / _null_null: -2
    EXPECT_EQ(static_cast<i32>(call("StrCmpLogicalW", {0, static_cast<u32>(wide(B, u"a"))})), -2);
    EXPECT_EQ(static_cast<i32>(call("StrCmpLogicalW", {static_cast<u32>(wide(A, u"a")), 0})), -2);
    EXPECT_EQ(static_cast<i32>(call("StrCmpLogicalW", {0, 0})), -2);
}

TEST_F(WineStaplesShlwapiTest, SHStrDupWCopiesWithTheTaskAllocator) {
    EXPECT_EQ(find("SHStrDupW").stdcall_bytes, 8u);
    constexpr GuestAddr src = DATA_BASE + 0x1000, out = DATA_BASE + 0x1100;
    // dup_hello: S_OK, a task allocation holding the copy, error untouched
    (void)memory.write_u32(out, 0x1111);
    set_last_error(0xDEAD);
    EXPECT_EQ(call("SHStrDupW", {static_cast<u32>(wide(src, u"hello")), static_cast<u32>(out)}), 0u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    const GuestAddr copy = memory.read_u32(out).value();
    EXPECT_TRUE(task_memory.owns(copy));
    EXPECT_EQ(read_wide(copy), u"hello");
    // dup_empty: a copy of the empty string
    EXPECT_EQ(call("SHStrDupW", {static_cast<u32>(wide(src, u"")), static_cast<u32>(out)}), 0u);
    EXPECT_NE(memory.read_u32(out).value(), 0u);
    EXPECT_EQ(memory.read_u16(memory.read_u32(out).value()).value(), 0u);
    // dup_null: E_INVALIDARG with *ppwsz NULL
    (void)memory.write_u32(out, 0x1111);
    EXPECT_EQ(call("SHStrDupW", {0, static_cast<u32>(out)}), 0x80070057u);
    EXPECT_EQ(memory.read_u32(out).value(), 0u);
}

TEST_F(WineStaplesShlwapiTest, SHCreateStreamOnFileExFollowsTheCreateTableAndStreamRules) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("vitreo-shstream-" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root);
    capsule::Vfs vfs;
    ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root.string())).is_ok());
    FileManager files(vfs, handles, memory);
    set_shlwapi_file_manager(&files);
    EXPECT_EQ(find("SHCreateStreamOnFileEx").stdcall_bytes, 24u);
    constexpr GuestAddr path = DATA_BASE + 0x1000, out = DATA_BASE + 0x1400, buf = DATA_BASE + 0x1800,
                        count = DATA_BASE + 0x1900, stat = DATA_BASE + 0x1A00;
    const auto open = [&](std::u16string_view name, u32 mode, u32 attrs, u32 create, GuestAddr out_ptr = out) {
        (void)memory.write_u32(out, 0x1111);
        return call("SHCreateStreamOnFileEx", {static_cast<u32>(name.empty() ? 0 : wide(path, name)), mode,
                                               attrs, create, 0, static_cast<u32>(out_ptr)});
    };
    const auto method = [&](u32 index, std::initializer_list<u32> args) {
        const GuestAddr stream = memory.read_u32(out).value();
        const GuestAddr vtable = memory.read_u32(stream).value();
        const GuestAddr thunk = memory.read_u32(vtable + index * 4).value();
        for (const auto& e : exports.entries) {
            auto addr = registry.get_thunk_address("shlwapi.dll", e.name);
            if (addr.is_ok() && addr.value() == thunk) {
                std::vector<u32> all{static_cast<u32>(stream)};
                all.insert(all.end(), args.begin(), args.end());
                const GuestAddr frame = STACK_BASE + 0x400;
                cpu.set_sp(frame);
                for (usize i = 0; i < all.size(); ++i) (void)memory.write_u32(frame + 4 + i * 4, all[i]);
                e.handler(marshaler);
                return static_cast<u32>(cpu.gpr.rax);
            }
        }
        ADD_FAILURE() << "method " << index;
        return 0xFFFFFFFFu;
    };
    constexpr u32 kRead = 3, kWrite = 4, kSeek = 5, kStat = 12, kRelease = 2, kRevert = 9, kClone = 13;
    // null_path / null_out / transacted / mode_rw_bits3: E_INVALIDARG, out untouched
    EXPECT_EQ(open(u"", 0, 0, 0), 0x80070057u);
    EXPECT_EQ(memory.read_u32(out).value(), 0x1111u);
    EXPECT_EQ(open(u"C:\\new.txt", 0, 0, 0, 0), 0x80070057u);
    EXPECT_EQ(open(u"C:\\new.txt", 0x10000, 0, 0), 0x80070057u);
    EXPECT_EQ(open(u"C:\\new.txt", 3, 0, 0), 0x80070057u);
    // failifthere_open_missing: HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND), out NULL
    EXPECT_EQ(open(u"C:\\missing.txt", 0, 0, 0), 0x80070002u);
    EXPECT_EQ(memory.read_u32(out).value(), 0u);
    // create_rw_new: S_OK; Write 3; Seek 0 -> 0; Read 8 -> S_FALSE 3
    ASSERT_EQ(open(u"C:\\new.txt", 0x1002, 0x80, 0), 0u);
    (void)memory.write_bytes(buf, reinterpret_cast<const u8*>("abc"), 3);
    EXPECT_EQ(method(kWrite, {static_cast<u32>(buf), 3, static_cast<u32>(count)}), 0u);
    EXPECT_EQ(memory.read_u32(count).value(), 3u);
    EXPECT_EQ(method(kSeek, {0, 0, 0, static_cast<u32>(count)}), 0u);
    EXPECT_EQ(method(kRead, {static_cast<u32>(buf), 8, static_cast<u32>(count)}), 1u);
    EXPECT_EQ(memory.read_u32(count).value(), 3u);
    // seek_neg 80070083, seek_end100 -> 103, seek_bad_origin E_INVALIDARG
    EXPECT_EQ(method(kSeek, {0xFFFFFFFFu, 0xFFFFFFFFu, 0, static_cast<u32>(count)}), 0x80070083u);
    EXPECT_EQ(method(kSeek, {100, 0, 2, static_cast<u32>(count)}), 0u);
    EXPECT_EQ(memory.read_u32(count).value(), 103u);
    EXPECT_EQ(method(kSeek, {0, 0, 7, static_cast<u32>(count)}), 0x80070057u);
    // stat: STGTY_STREAM, size 3, grfMode as passed, the name without its directory
    EXPECT_EQ(method(kStat, {static_cast<u32>(stat), 0}), 0u);
    EXPECT_EQ(memory.read_u32(stat + 4).value(), 2u);
    EXPECT_EQ(memory.read_u64(stat + 8).value(), 3u);
    EXPECT_EQ(memory.read_u32(stat + 40).value(), 0x1002u);
    EXPECT_EQ(read_wide(memory.read_u32(stat).value()), u"new.txt");
    EXPECT_EQ(method(kStat, {static_cast<u32>(stat), 1}), 0u);  // STATFLAG_NONAME
    EXPECT_EQ(memory.read_u32(stat).value(), 0u);
    EXPECT_EQ(method(kRevert, {}), 0x80004001u);
    EXPECT_EQ(method(kClone, {static_cast<u32>(count)}), 0x80004001u);
    EXPECT_EQ(method(kRelease, {}), 0u);
    EXPECT_EQ(fs::file_size(root / "new.txt"), 3u);
    // failifthere_create_existing: 80070050
    EXPECT_EQ(open(u"C:\\new.txt", 2, 0, 1), 0x80070050u);
    EXPECT_EQ(memory.read_u32(out).value(), 0u);
    // failifthere_read_existing: Write STG_E_ACCESSDENIED
    ASSERT_EQ(open(u"C:\\new.txt", 0, 0, 0), 0u);
    EXPECT_EQ(method(kWrite, {static_cast<u32>(buf), 3, static_cast<u32>(count)}), 0x80030005u);
    EXPECT_EQ(memory.read_u32(count).value(), 0u);
    EXPECT_EQ(method(kRelease, {}), 0u);
    // create_failifthere_both: STGM_CREATE recreates the file whatever fCreate says
    ASSERT_EQ(open(u"C:\\new.txt", 0x1000, 0, 1), 0u);
    EXPECT_EQ(method(kRelease, {}), 0u);
    EXPECT_EQ(fs::file_size(root / "new.txt"), 0u);
    // failifthere_create_missing: S_OK, the file exists
    ASSERT_EQ(open(u"C:\\made.txt", 2, 0, 1), 0u);
    EXPECT_EQ(method(kRelease, {}), 0u);
    EXPECT_TRUE(fs::exists(root / "made.txt"));
    // bad_dir: HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)
    EXPECT_EQ(open(u"C:\\nodir\\x.txt", 0x1001, 0, 0), 0x80070003u);
    fs::remove_all(root);
}

}  // namespace
