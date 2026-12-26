// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_crt_stdio_inheritance.cpp
/// @brief The descriptor block _spawn* passes in STARTUPINFO lpReserved2,
///        and the child CRT's adoption of it.
///
/// Expected values: tests/oracle_data/crt_inherit_probe{32,64}.expected
/// (tools/oracle_probe/crt_inherit_probe.c, Windows 11, msvcrt.dll and
/// ucrtbase.dll) and the Windows SDK UCRT source (exec/spawnv.cpp,
/// lowio/ioinit.cpp).

#include "crt_stdio_test_fixture.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "core/pe/loader/teb_setup.hpp"

namespace {

constexpr u64 kO_RDWR = 0x0002, kO_APPEND = 0x0008, kO_CREAT = 0x0100,
              kO_NOINHERIT = 0x0080;
constexpr GuestAddr kPipeFds = kBufAddr + 0x100;

struct Rig : StdHandleRig {
    Rig(bool x64, const std::filesystem::path& dir, bool ucrt) : StdHandleRig(x64, dir) {
        exports = create_crt_stdio_thunks(
            mgr, vfs, mm, data,
            ucrt ? crt_stdio_buffer::Layout::UcrtOpaque32 : crt_stdio_buffer::Layout::LegacyIobuf32,
            &inheritance);
    }
    CrtInheritanceBlock inheritance;
};

struct Entry {
    u8 osfile;
    u64 handle;
};
Entry entry_of(const std::vector<u8>& block, bool x64, u32 fd) {
    u32 count = 0;
    std::memcpy(&count, block.data(), 4);
    Entry e{block[4 + fd], 0};
    const usize width = x64 ? 8 : 4;
    std::memcpy(&e.handle, block.data() + 4 + count + fd * width, width);
    if (!x64) e.handle = static_cast<u64>(static_cast<i64>(static_cast<i32>(static_cast<u32>(e.handle))));
    return e;
}

}  // namespace

// Probe "parent table" / "child ... entries" rows: a (O_APPEND|O_TEXT) a1,
// b (O_NOINHERIT) left out, the binary pipe p 09/09, the O_NOINHERIT pipe q
// left out, a closed gap, _dup2(p1, 40) 09. msvcrt counts to the highest
// open descriptor (41), ucrtbase passes its whole 64-slot table.
TEST_F(CrtStdioTest, SpawnBlockFollowsTheRecording) {
    const std::filesystem::path path = tmp_path("inherit_a");
    const std::filesystem::path dir = path.parent_path();
    for (bool x64 : {false, true}) {
        for (bool ucrt : {false, true}) {
            SCOPED_TRACE(std::string(x64 ? "x64 " : "x86 ") + (ucrt ? "ucrtbase" : "msvcrt"));
            Rig rig(x64, dir, ucrt);
            ASSERT_TRUE(rig.m.write_ansi_string(kPathAddr, "C:\\" + path.filename().string()).is_ok());
            const u64 a = rig.call("_open", {kPathAddr, kO_CREAT | kO_RDWR | kO_APPEND | kO_TEXT, 0600});
            ASSERT_TRUE(rig.m.write_ansi_string(kPathAddr + 0x200,
                                                "C:\\" + path.filename().string() + "b").is_ok());
            const u64 b = rig.call("_open", {kPathAddr + 0x200, kO_CREAT | kO_RDWR | kO_BINARY | kO_NOINHERIT, 0600});
            ASSERT_EQ(rig.call("_pipe", {kPipeFds, 512, kO_BINARY}), 0u);
            const u32 p0 = rig.memory.read_u32(kPipeFds).value_or(0);
            const u32 p1 = rig.memory.read_u32(kPipeFds + 4).value_or(0);
            const u64 g = rig.call("_open", {kPathAddr, kO_RDWR, 0});
            ASSERT_EQ(rig.call("_pipe", {kPipeFds, 512, kO_TEXT | kO_NOINHERIT}), 0u);
            const u32 q0 = rig.memory.read_u32(kPipeFds).value_or(0);
            EXPECT_EQ(static_cast<u32>(rig.call("_close", {g})), 0u);
            EXPECT_EQ(static_cast<u32>(rig.call("_dup2", {p1, 40})), 0u);
            EXPECT_EQ(a, 3u);
            EXPECT_EQ(b, 4u);
            EXPECT_EQ(p0, 5u);
            EXPECT_EQ(p1, 6u);
            EXPECT_EQ(q0, 8u);

            // The HANDLE behind an _open descriptor is inheritable unless
            // _O_NOINHERIT ("inherit-flag a=1 b=0").
            const Handle ha = static_cast<Handle>(rig.call("_get_osfhandle", {a}));
            const Handle hb = static_cast<Handle>(rig.call("_get_osfhandle", {b}));
            EXPECT_NE(rig.handles.get_flags(ha) & HandleFlags::Inherit, 0u);
            EXPECT_EQ(rig.handles.get_flags(hb) & HandleFlags::Inherit, 0u);

            ASSERT_TRUE(rig.inheritance);
            const auto block = rig.inheritance(x64, true);
            ASSERT_TRUE(block.has_value());
            const u32 count = ucrt ? 64 : 41;
            u32 stored = 0;
            std::memcpy(&stored, block->data(), 4);
            EXPECT_EQ(stored, count);
            EXPECT_EQ(block->size(), 4u + count * (1u + (x64 ? 8u : 4u)));
            const u64 none = ~u64{0};
            const auto expect = [&](u32 fd, u8 osfile, u64 handle) {
                const Entry e = entry_of(*block, x64, fd);
                EXPECT_EQ(e.osfile, osfile) << "fd " << fd;
                EXPECT_EQ(e.handle, handle) << "fd " << fd;
            };
            expect(3, 0xa1, ha);
            expect(4, 0x00, none);
            expect(5, 0x09, rig.call("_get_osfhandle", {5}) & (x64 ? ~u64{0} : 0xffffffffu));
            expect(6, 0x09, rig.call("_get_osfhandle", {6}) & (x64 ? ~u64{0} : 0xffffffffu));
            expect(7, 0x00, none);
            expect(8, 0x00, none);
            expect(9, 0x00, none);
            expect(40, 0x09, rig.call("_get_osfhandle", {40}) & (x64 ? ~u64{0} : 0xffffffffu));
            // Standard descriptors are passed with their flags...
            EXPECT_NE(entry_of(*block, x64, 1).osfile, 0u);
            // ...except for _P_DETACH, which passes 0 / -1 for 0-2.
            const auto detached = rig.inheritance(x64, false);
            ASSERT_TRUE(detached.has_value());
            for (u32 fd = 0; fd < 3; ++fd) {
                const Entry e = entry_of(*detached, x64, fd);
                EXPECT_EQ(e.osfile, 0u);
                EXPECT_EQ(e.handle, none);
            }
            EXPECT_EQ(entry_of(*detached, x64, 3).osfile, 0xa1);
            for (u64 fd : {a, b, u64{5}, u64{6}, u64{8}, u64{9}, u64{40}})
                (void)rig.call("_close", {fd});
        }
    }
    std::filesystem::remove(path);
    std::filesystem::remove(path.string() + "b");
}

// Probe "raw handbuilt": fd0 an inherited file without FTEXT (taken, text
// forced), fd1 -2 (skipped: GetStdHandle), fd3 FOPEN over a HANDLE that did
// not arrive (skipped), fd4 FPIPE over the same (taken as it is), fd5 every
// flag bit (taken), fd6 FTEXT without FOPEN (skipped).
TEST_F(CrtStdioTest, ChildAdoptsTheInheritedBlockLikeTheCrtStartup) {
    const std::filesystem::path path = tmp_path("inherit_child");
    { std::ofstream(path, std::ios::binary) << "data"; }
    for (bool x64 : {false, true}) {
        for (bool ucrt : {false, true}) {
            SCOPED_TRACE(std::string(x64 ? "x64 " : "x86 ") + (ucrt ? "ucrtbase" : "msvcrt"));
            CrtDllFlavorScope scope(ucrt ? CrtDllFlavor::Ucrt : CrtDllFlavor::Msvcrt);
            Rig rig(x64, path.parent_path(), ucrt);
            // A closed descriptor goes to the invalid-parameter handler.
            rig.mm.exchange_invalid_parameter_handler(0x12800);
            rig.mm.set_guest_caller([](GuestAddr, const u64*, usize) -> u64 { return 0; });
            const std::string name = "C:\\" + path.filename().string();
            const Handle f0 = rig.files.create_file(name, GENERIC_READ | GENERIC_WRITE,
                                                    FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, 0);
            const Handle f5 = rig.files.create_file(name, GENERIC_READ | GENERIC_WRITE,
                                                    FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, 0);
            const Handle f6 = rig.files.create_file(name, GENERIC_READ | GENERIC_WRITE,
                                                    FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, 0);
            ASSERT_NE(f0, INVALID_HANDLE);
            const Handle absent = 0x7ff0;
            constexpr u32 N = 8;
            const usize width = x64 ? 8 : 4;
            std::vector<u8> block(4 + N * (1 + width), 0);
            std::memcpy(block.data(), &N, 4);
            const auto put = [&](u32 fd, u8 osfile, i64 handle) {
                block[4 + fd] = osfile;
                std::memcpy(block.data() + 4 + N + fd * width, &handle, width);
            };
            for (u32 fd = 0; fd < N; ++fd) put(fd, 0, -1);
            put(0, 0x01, f0);
            put(1, 0x41, -2);
            put(3, 0x01, absent);
            put(4, 0x09, absent);
            put(5, 0xff, f5);
            put(6, 0x80, f6);
            guest_startup_info().reserved2 = block;
            const u64 mask = x64 ? ~u64{0} : 0xffffffffu;
            EXPECT_EQ(rig.call("_get_osfhandle", {0}) & mask, static_cast<u64>(f0));
            EXPECT_EQ(rig.call("_get_osfhandle", {3}) & mask, mask);
            EXPECT_EQ(rig.call("_get_osfhandle", {4}) & mask, static_cast<u64>(absent));
            EXPECT_EQ(rig.call("_get_osfhandle", {5}) & mask, static_cast<u64>(f5));
            EXPECT_EQ(rig.call("_get_osfhandle", {6}) & mask, mask);
            // fd0 is text although its byte had no FTEXT; fd5 is text.
            EXPECT_EQ(static_cast<u32>(rig.call("_setmode", {0, kO_BINARY})), kO_TEXT);
            EXPECT_EQ(static_cast<u32>(rig.call("_setmode", {5, kO_BINARY})), kO_TEXT);
            EXPECT_EQ(static_cast<u32>(rig.call("_setmode", {4, kO_BINARY})), kO_BINARY);
            // The adopted file reads through its HANDLE.
            EXPECT_EQ(static_cast<u32>(rig.call("_read", {5, kBufAddr, 4})), 4u);
            EXPECT_EQ(rig.text(kBufAddr, 4), "data");
            // A block this process's CRT passes on again carries fd5 with its
            // bits as adopted (FNOINHERIT included: left out).
            const auto again = rig.inheritance(x64, true);
            ASSERT_TRUE(again.has_value());
            EXPECT_EQ(entry_of(*again, x64, 5).osfile, 0u);
            EXPECT_EQ(entry_of(*again, x64, 4).osfile, 0x09);
            guest_startup_info().reserved2.clear();
            (void)rig.call("_close", {5});
            (void)rig.call("_close", {4});
            (void)rig.files.close_file(f0);
            (void)rig.files.close_file(f6);
        }
    }
    std::filesystem::remove(path);
}

// GetStartupInfoW: cbReserved2 / lpReserved2 are RuntimeData's Length and
// Buffer, 0 / NULL without a block (probe "child cb=.. same=1", "raw none").
TEST_F(CrtStdioTest, GetStartupInfoReportsTheRuntimeDataBlock) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        GuestMemory memory;
        const GuestAddr peb = pe::PRIMARY_PEB_ADDRESS;
        ASSERT_TRUE(memory.map_region(peb, 0x3000, MemoryProtection::ReadWrite).is_ok());
        const GuestAddr params = peb + 0x1000;
        if (x64) (void)memory.write_u64(peb + 0x20, params);
        else (void)memory.write_u32(peb + 0x10, static_cast<u32>(params));
        const GuestAddr si = peb + 0x2000;
        write_guest_startup_info(memory, si, x64);
        EXPECT_EQ(memory.read_u16(si + (x64 ? 66 : 50)).value_or(1), 0u);
        EXPECT_EQ(x64 ? memory.read_u64(si + 72).value_or(1) : memory.read_u32(si + 52).value_or(1), 0u);
        const GuestAddr runtime = params + (x64 ? 0xE0 : 0x88);
        const GuestAddr buffer = params + 0x800;
        (void)memory.write_u16(runtime, 580);
        (void)memory.write_u16(runtime + 2, 580);
        if (x64) (void)memory.write_u64(runtime + 8, buffer);
        else (void)memory.write_u32(runtime + 4, static_cast<u32>(buffer));
        write_guest_startup_info(memory, si, x64);
        EXPECT_EQ(memory.read_u16(si + (x64 ? 66 : 50)).value_or(0), 580u);
        EXPECT_EQ(x64 ? memory.read_u64(si + 72).value_or(0) : memory.read_u32(si + 52).value_or(0), buffer);
    }
}
