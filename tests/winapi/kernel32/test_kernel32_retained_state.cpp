/// @file test_kernel32_retained_state.cpp
/// @brief kernel32 exports that used to report success without keeping
///        anything: WerRegister/UnregisterRuntimeExceptionModule,
///        GetVolumePathNamesForVolumeNameW, SetConsoleTitleA,
///        SetConsoleScreenBufferSize and SetConsoleWindowInfo. Each case is
///        one rule from the API's Microsoft Learn page, called through the
///        export on both ABIs.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "capsule/vfs/vfs.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/console/console.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"

#include <string>
#include <utility>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kStack = 0x1F000;
constexpr GuestAddr kBuf = 0x20000;
constexpr GuestAddr kStr = 0x28000;
constexpr GuestAddr kCell = 0x2A000;
constexpr u32 kPre = 0x5A5A;

constexpr u32 kGenericRead = 0x80000000u;
constexpr u32 kGenericWrite = 0x40000000u;
constexpr u32 kConsoleTextmodeBuffer = 1;

// werapi.h / winerror.h.
constexpr u64 kSOk = 0;
constexpr u64 kWerENotFound = 0x80070490u;          // HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
constexpr u64 kHrInsufficientBuffer = 0x8007007Au;  // HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)
constexpr u32 kWerMaxRuntimeExceptionModules = 16;  // WER_MAX_REGISTERED_RUNTIME_EXCEPTION_MODULES

struct Harness {
    GuestMemory memory;
    capsule::Vfs vfs;
    HandleTable handles;
    ConsoleManager console{handles, true};
    Kernel32ExtManager k32{memory, vfs};
    DllExports exports;
    cpu::CpuState cpu;
    Marshaler m{memory};
    bool x64;

    explicit Harness(bool is64) : x64(is64) {
        EXPECT_TRUE(memory.map_region(0x10000, 0x20000, MemoryProtection::ReadWrite).is_ok());
        console.set_input_ready_callback([] { return false; });
        console.set_output_callback([](std::string_view) {});
        console.set_window_size_query([] { return std::pair<i16, i16>{80, 25}; });
        k32.set_handle_table(&handles);
        k32.set_console_manager(&console);
        for (auto& e : create_kernel32_ext_thunks(k32).entries) exports.entries.push_back(std::move(e));
        for (auto& e : make_console_exports(console).entries) exports.entries.push_back(std::move(e));
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(kStack);
        m.attach_cpu(cpu);
    }

    u64 call(const char* name, std::initializer_list<u64> args) {
        usize i = 0;
        for (u64 a : args) {
            if (x64) {
                switch (i) {
                    case 0: cpu.gpr.rcx = a; break;
                    case 1: cpu.gpr.rdx = a; break;
                    case 2: cpu.gpr.r8 = a; break;
                    case 3: cpu.gpr.r9 = a; break;
                    default: EXPECT_TRUE(memory.write_u64(kStack + 8 * (i + 1), a).is_ok());
                }
            } else {
                EXPECT_TRUE(memory.write_u32(kStack + 4 + 4 * i, static_cast<u32>(a)).is_ok());
            }
            ++i;
        }
        cpu.gpr.rax = 0xDEADBEEFDEADBEEFull;
        const ExportEntry* found = nullptr;
        for (const auto& e : exports.entries) if (e.name == name) found = &e;
        EXPECT_NE(found, nullptr) << name;
        if (found) found->handler(m);
        return static_cast<u32>(cpu.gpr.rax);
    }
    u64 ptr_ret() const { return x64 ? cpu.gpr.rax : static_cast<u32>(cpu.gpr.rax); }
    void pre() { set_last_error(kPre); }
    u32 le() const { return get_last_error(); }
    void put_w(GuestAddr at, const std::u16string& s) {
        for (usize i = 0; i <= s.size(); ++i) (void)memory.write_u16(at + 2 * i, i < s.size() ? s[i] : 0);
    }
    void put_a(GuestAddr at, const std::string& s) {
        for (usize i = 0; i <= s.size(); ++i) (void)memory.write_u8(at + i, i < s.size() ? static_cast<u8>(s[i]) : 0);
    }
    std::u16string get_w(GuestAddr at) {
        std::u16string s;
        for (u64 i = 0; i < 4096; ++i) { const u16 u = memory.read_u16(at + 2 * i).value_or(0); if (!u) break; s.push_back(u); }
        return s;
    }
    void put_rect(GuestAddr at, i16 l, i16 t, i16 r, i16 b) {
        (void)memory.write_u16(at + 0, static_cast<u16>(l));
        (void)memory.write_u16(at + 2, static_cast<u16>(t));
        (void)memory.write_u16(at + 4, static_cast<u16>(r));
        (void)memory.write_u16(at + 6, static_cast<u16>(b));
    }
    /// CONSOLE_SCREEN_BUFFER_INFO of @p h as its 11 SHORT/WORD fields.
    std::vector<u16> sbi(u64 h) {
        EXPECT_EQ(call("GetConsoleScreenBufferInfo", {h, kBuf}), 1u);
        std::vector<u16> v;
        for (u32 i = 0; i < 11; ++i) v.push_back(memory.read_u16(kBuf + 2 * i).value_or(0xFFFF));
        return v;
    }
    u64 new_buffer(u32 access) {
        call("CreateConsoleScreenBuffer", {access, 3, 0, kConsoleTextmodeBuffer, 0});
        return ptr_ret();
    }
};

u64 coord(i16 x, i16 y) { return static_cast<u16>(x) | (static_cast<u64>(static_cast<u16>(y)) << 16); }

class Kernel32RetainedStateTest : public ::testing::TestWithParam<int> {
protected:
    bool x64() const { return GetParam() == 64; }
};

// --- WerRegister/UnregisterRuntimeExceptionModule ---------------------------

// Learn (WerUnregisterRuntimeExceptionModule): a pair that is not in the
// registered list is WER_E_NOT_FOUND; the registered pair unregisters once.
TEST_P(Kernel32RetainedStateTest, WerUnregisterRuntimeExceptionModuleOfUnknownPairIsNotFound) {
    Harness hn(x64());
    hn.put_w(kStr, u"C:\\app\\crash_handler.dll");
    EXPECT_EQ(hn.call("WerRegisterRuntimeExceptionModule", {kStr, 0x1234}), kSOk);
    EXPECT_EQ(hn.call("WerUnregisterRuntimeExceptionModule", {kStr, 0x5678}), kWerENotFound);
    hn.put_w(kBuf, u"C:\\app\\other.dll");
    EXPECT_EQ(hn.call("WerUnregisterRuntimeExceptionModule", {kBuf, 0x1234}), kWerENotFound);
    EXPECT_EQ(hn.call("WerUnregisterRuntimeExceptionModule", {kStr, 0x1234}), kSOk);
    EXPECT_EQ(hn.call("WerUnregisterRuntimeExceptionModule", {kStr, 0x1234}), kWerENotFound);
}

// Learn (WerRegisterRuntimeExceptionModule): a process can register up to
// WER_MAX_REGISTERED_RUNTIME_EXCEPTION_MODULES handlers; past that it is
// HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER).
TEST_P(Kernel32RetainedStateTest, WerRegisterRuntimeExceptionModuleStopsAtTheDocumentedLimit) {
    Harness hn(x64());
    hn.put_w(kStr, u"C:\\app\\crash_handler.dll");
    for (u32 i = 0; i < kWerMaxRuntimeExceptionModules; ++i) {
        EXPECT_EQ(hn.call("WerRegisterRuntimeExceptionModule", {kStr, 0x1000u + i}), kSOk) << i;
    }
    EXPECT_EQ(hn.call("WerRegisterRuntimeExceptionModule", {kStr, 0x2000u}), kHrInsufficientBuffer);
    for (u32 i = 0; i < kWerMaxRuntimeExceptionModules; ++i) {
        EXPECT_EQ(hn.call("WerUnregisterRuntimeExceptionModule", {kStr, 0x1000u + i}), kSOk) << i;
    }
}

// --- GetVolumePathNamesForVolumeNameW ---------------------------------------

// A name that is not a volume GUID path is ERROR_INVALID_NAME (the plan's
// rule; Learn gives the form "\\?\Volume{GUID}"). Needs an oracle row.
TEST_P(Kernel32RetainedStateTest, GetVolumePathNamesForVolumeNameRejectsAMalformedName) {
    Harness hn(x64());
    for (const std::u16string& bad : {std::u16string(u"C:\\"), std::u16string(u"\\\\?\\Volume{1234}\\"),
                                      std::u16string(u"\\\\?\\Volume{0123456789ab-cdef-0123-4567-89abcdef}\\")}) {
        hn.put_w(kStr, bad);
        hn.pre();
        EXPECT_EQ(hn.call("GetVolumePathNamesForVolumeNameW", {kStr, kBuf, 256, kCell}), 0u);
        EXPECT_EQ(hn.le(), error_codes::ERROR_INVALID_NAME);
    }
}

// A well-formed name that is no drive's volume GUID path names no volume:
// the call fails instead of reporting an empty list. Needs an oracle row for
// the error value.
TEST_P(Kernel32RetainedStateTest, GetVolumePathNamesForVolumeNameFailsForAVolumeWithoutDrives) {
    Harness hn(x64());
    hn.put_w(kStr, u"\\\\?\\Volume{01234567-89ab-cdef-0123-456789ABCDEF}\\");
    hn.pre();
    EXPECT_EQ(hn.call("GetVolumePathNamesForVolumeNameW", {kStr, kBuf, 256, kCell}), 0u);
    EXPECT_EQ(hn.le(), error_codes::ERROR_FILE_NOT_FOUND);
}

// --- SetConsoleTitleA -------------------------------------------------------

// Learn (SetConsoleTitle): the A form takes 8-bit characters in the console
// code page; GetConsoleTitleW reads back their UTF-16. In code page 437 byte
// 0x82 is U+00E9, in 1252 byte 0x80 is U+20AC (the code page tables).
TEST_P(Kernel32RetainedStateTest, SetConsoleTitleAConvertsWithTheConsoleCodePage) {
    Harness hn(x64());
    hn.console.set_input_code_page(437);
    hn.put_a(kStr, "Caf\x82");
    EXPECT_EQ(hn.call("SetConsoleTitleA", {kStr}), 1u);
    EXPECT_EQ(hn.call("GetConsoleTitleW", {kBuf, 64}), 4u);
    EXPECT_EQ(hn.get_w(kBuf), u"Caf\u00e9");
    hn.console.set_input_code_page(1252);
    hn.put_a(kStr, "\x80 1");
    EXPECT_EQ(hn.call("SetConsoleTitleA", {kStr}), 1u);
    EXPECT_EQ(hn.call("GetConsoleTitleW", {kBuf, 64}), 3u);
    EXPECT_EQ(hn.get_w(kBuf), u"\u20ac 1");
}

// --- SetConsoleScreenBufferSize ---------------------------------------------

// Learn: the new size is kept; GetConsoleScreenBufferInfo reports it.
TEST_P(Kernel32RetainedStateTest, SetConsoleScreenBufferSizeIsReadBack) {
    Harness hn(x64());
    const u64 out = hn.console.console_output_handle(false);
    EXPECT_EQ(hn.call("SetConsoleScreenBufferSize", {out, coord(80, 300)}), 1u);
    auto v = hn.sbi(out);
    EXPECT_EQ(v[0], 80u);
    EXPECT_EQ(v[1], 300u);
    const u64 nb = hn.new_buffer(kGenericRead | kGenericWrite);
    EXPECT_EQ(hn.call("SetConsoleScreenBufferSize", {nb, coord(120, 40)}), 1u);
    v = hn.sbi(nb);
    EXPECT_EQ(v[0], 120u);
    EXPECT_EQ(v[1], 40u);
}

// Learn: the width and height cannot be less than the window's
// (ERROR_INVALID_PARAMETER); the buffer is unchanged.
TEST_P(Kernel32RetainedStateTest, SetConsoleScreenBufferSizeRefusesASizeSmallerThanTheWindow) {
    Harness hn(x64());
    const u64 nb = hn.new_buffer(kGenericRead | kGenericWrite);  // 80x25, window 0,0-79,24
    hn.pre();
    EXPECT_EQ(hn.call("SetConsoleScreenBufferSize", {nb, coord(79, 300)}), 0u);
    EXPECT_EQ(hn.le(), error_codes::ERROR_INVALID_PARAMETER);
    hn.pre();
    EXPECT_EQ(hn.call("SetConsoleScreenBufferSize", {nb, coord(80, 24)}), 0u);
    EXPECT_EQ(hn.le(), error_codes::ERROR_INVALID_PARAMETER);
    const auto v = hn.sbi(nb);
    EXPECT_EQ(v[0], 80u);
    EXPECT_EQ(v[1], 25u);
}

// Learn: the handle must have GENERIC_READ.
TEST_P(Kernel32RetainedStateTest, SetConsoleScreenBufferSizeNeedsGenericRead) {
    Harness hn(x64());
    const u64 nb = hn.new_buffer(kGenericWrite);
    hn.pre();
    EXPECT_EQ(hn.call("SetConsoleScreenBufferSize", {nb, coord(80, 300)}), 0u);
    EXPECT_EQ(hn.le(), error_codes::ERROR_ACCESS_DENIED);
}

// --- SetConsoleWindowInfo ---------------------------------------------------

// Learn: bAbsolute TRUE gives the new corners; GetConsoleScreenBufferInfo
// reports them as srWindow.
TEST_P(Kernel32RetainedStateTest, SetConsoleWindowInfoAbsoluteIsReadBack) {
    Harness hn(x64());
    const u64 out = hn.console.console_output_handle(false);
    ASSERT_EQ(hn.call("SetConsoleScreenBufferSize", {out, coord(80, 300)}), 1u);
    hn.put_rect(kCell, 0, 10, 79, 34);
    EXPECT_EQ(hn.call("SetConsoleWindowInfo", {out, 1, kCell}), 1u);
    const auto v = hn.sbi(out);
    EXPECT_EQ(v[5], 0u);
    EXPECT_EQ(v[6], 10u);
    EXPECT_EQ(v[7], 79u);
    EXPECT_EQ(v[8], 34u);
}

// Learn: bAbsolute FALSE offsets the current window's corners.
TEST_P(Kernel32RetainedStateTest, SetConsoleWindowInfoRelativeOffsetsTheCurrentWindow) {
    Harness hn(x64());
    const u64 out = hn.console.console_output_handle(false);
    ASSERT_EQ(hn.call("SetConsoleScreenBufferSize", {out, coord(80, 300)}), 1u);
    hn.put_rect(kCell, 0, 10, 79, 34);
    ASSERT_EQ(hn.call("SetConsoleWindowInfo", {out, 1, kCell}), 1u);
    hn.put_rect(kCell, 0, 5, 0, 5);
    EXPECT_EQ(hn.call("SetConsoleWindowInfo", {out, 0, kCell}), 1u);
    auto v = hn.sbi(out);
    EXPECT_EQ(v[6], 15u);
    EXPECT_EQ(v[8], 39u);
    hn.put_rect(kCell, 0, -15, 0, -15);
    EXPECT_EQ(hn.call("SetConsoleWindowInfo", {out, 0, kCell}), 1u);
    v = hn.sbi(out);
    EXPECT_EQ(v[6], 0u);
    EXPECT_EQ(v[8], 24u);
}

// Learn: a window extending beyond the buffer (Top/Left below zero,
// Bottom/Right past the last row/column), or with Right <= Left or
// Bottom <= Top, fails with ERROR_INVALID_PARAMETER and leaves the window.
TEST_P(Kernel32RetainedStateTest, SetConsoleWindowInfoRefusesAWindowOutsideTheBuffer) {
    Harness hn(x64());
    const u64 nb = hn.new_buffer(kGenericRead | kGenericWrite);
    ASSERT_EQ(hn.call("SetConsoleScreenBufferSize", {nb, coord(80, 300)}), 1u);
    struct Case { bool absolute; i16 l, t, r, b; };
    for (const Case& c : {Case{true, 0, 290, 79, 314}, Case{true, 1, 0, 80, 24}, Case{true, -1, 0, 78, 24},
                          Case{false, 0, -1, 0, -1}, Case{true, 10, 0, 10, 24}, Case{true, 0, 7, 79, 7}}) {
        hn.put_rect(kCell, c.l, c.t, c.r, c.b);
        hn.pre();
        EXPECT_EQ(hn.call("SetConsoleWindowInfo", {nb, c.absolute ? 1u : 0u, kCell}), 0u)
            << c.l << "," << c.t << "," << c.r << "," << c.b;
        EXPECT_EQ(hn.le(), error_codes::ERROR_INVALID_PARAMETER);
    }
    const auto v = hn.sbi(nb);
    EXPECT_EQ(v[5], 0u);
    EXPECT_EQ(v[6], 0u);
    EXPECT_EQ(v[7], 79u);
    EXPECT_EQ(v[8], 24u);
}

// Learn: the handle must have GENERIC_READ.
TEST_P(Kernel32RetainedStateTest, SetConsoleWindowInfoNeedsGenericRead) {
    Harness hn(x64());
    const u64 nb = hn.new_buffer(kGenericWrite);
    hn.put_rect(kCell, 0, 0, 79, 24);
    hn.pre();
    EXPECT_EQ(hn.call("SetConsoleWindowInfo", {nb, 1, kCell}), 0u);
    EXPECT_EQ(hn.le(), error_codes::ERROR_ACCESS_DENIED);
}

INSTANTIATE_TEST_SUITE_P(BothAbis, Kernel32RetainedStateTest, ::testing::Values(32, 64),
                         [](const auto& info) { return "x" + std::to_string(info.param); });

} // namespace
