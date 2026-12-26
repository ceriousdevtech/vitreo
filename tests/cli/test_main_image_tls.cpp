// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_main_image_tls.cpp
/// @brief setup_main_image_tls: the primary thread's block for the EXE's
/// IMAGE_TLS_DIRECTORY covers the initialized template AND SizeOfZeroFill,
/// and comes from the same loader path (ModuleManager::setup_dll_tls) as
/// every DLL's, at implicit-TLS index 0.
///
/// Contract (PE format, "The TLS Directory"):
/// https://learn.microsoft.com/en-us/windows/win32/debug/pe-format#the-tls-directory
///  - Raw Data Start VA / Raw Data End VA delimit the initialized template,
///    which "the system copies ... each time a thread is created".
///  - Size of Zero Fill is "the size in bytes of the template, beyond the
///    initialized data"; the zero fill "comes after the initialized nonzero
///    data". A thread's block is therefore (End - Start) + SizeOfZeroFill,
///    the template bytes followed by zeros. The Windows loader allocates
///    only End - Start (tls_empty_block_probe raw16_zerofill8192); Vitreo
///    keeps the documented zero fill, which these tests pin.
///  - Field offsets: IMAGE_TLS_DIRECTORY32 {Start 0, End 4, AddressOfIndex 8,
///    AddressOfCallBacks 12, SizeOfZeroFill 16} and IMAGE_TLS_DIRECTORY64
///    {Start 0, End 8, AddressOfIndex 16, AddressOfCallBacks 24,
///    SizeOfZeroFill 32} (same page; SDK winnt.h IMAGE_TLS_DIRECTORY32/64).
///  - The loader stores the module's TLS index at AddressOfIndex; the TLS
///    array pointer is TEB+0x2C on x86 (same page) and TEB+0x58 on x64
///    (SDK winternl.h TEB layout: ThreadLocalStoragePointer).

#include "app/cli/commands/run_internal.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "core/pe/mapper/section_mapper.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/loader/module.hpp"

#include <gtest/gtest.h>

#include <array>
#include <string>
#include <vector>

namespace vitreo::cli {
namespace {

// The fixture the plan asks for: 16 bytes of initialized template and
// 8,192 bytes of zero fill, so the block is 16 + 8,192 = 8,208 bytes.
constexpr u32 kTemplateBytes = 16;
constexpr u32 kZeroFill = 8192;
constexpr u32 kBlockBytes = kTemplateBytes + kZeroFill;
static_assert(kBlockBytes == 8208);

constexpr u64 kImageBase = 0x00400000;
constexpr u32 kTlsDirRva = 0x2000;
constexpr u64 kTemplateVa = kImageBase + 0x3000;
constexpr u64 kIndexVa = kImageBase + 0x4000;
constexpr u64 kCallbacksVa = kImageBase + 0x4010;
constexpr u64 kTebAddress = 0x00500000;
constexpr u64 kPebAddress = 0x00600000;
constexpr u64 kLateTebAddress = 0x00700000;
constexpr u64 kLateTlsArray = 0x00701000;

std::array<u8, kTemplateBytes> template_pattern() {
    std::array<u8, kTemplateBytes> bytes{};
    for (u32 i = 0; i < kTemplateBytes; ++i) {
        bytes[i] = static_cast<u8>(0xA0 + i);
    }
    return bytes;
}

class MainImageTlsTest : public ::testing::Test {
protected:
    void SetUp() override {
        modules.bind_guest_memory(memory);
        ASSERT_TRUE(memory.map_region(kImageBase, 0x10000,
                                      MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kTebAddress, 0x2000,
                                      MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kPebAddress, 0x2000,
                                      MemoryProtection::ReadWrite).is_ok());

        const auto pattern = template_pattern();
        ASSERT_TRUE(memory.write_bytes(kTemplateVa, pattern.data(),
                                       pattern.size()).is_ok());
        // The loader must overwrite this with the assigned index.
        ASSERT_TRUE(memory.write_u32(kIndexVa, 0xFFFFFFFFu).is_ok());
        // An empty, null-terminated callback array.
        ASSERT_TRUE(memory.write_u64(kCallbacksVa, 0).is_ok());

        image.base_address = kImageBase;
        teb_info.teb_address = kTebAddress;
        teb_info.peb_address = kPebAddress;
    }

    void write_tls_directory32(u32 template_bytes = kTemplateBytes,
                               u32 zero_fill = kZeroFill) {
        const u64 dir = kImageBase + kTlsDirRva;
        pe.is_64bit = false;
        pe.data_directories[pe::DIR_TLS].VirtualAddress = kTlsDirRva;
        pe.data_directories[pe::DIR_TLS].Size = 24;  // IMAGE_TLS_DIRECTORY32
        ASSERT_TRUE(memory.write_u32(dir + 0, static_cast<u32>(kTemplateVa)).is_ok());
        ASSERT_TRUE(memory.write_u32(dir + 4,
            static_cast<u32>(kTemplateVa + template_bytes)).is_ok());
        ASSERT_TRUE(memory.write_u32(dir + 8, static_cast<u32>(kIndexVa)).is_ok());
        ASSERT_TRUE(memory.write_u32(dir + 12, static_cast<u32>(kCallbacksVa)).is_ok());
        ASSERT_TRUE(memory.write_u32(dir + 16, zero_fill).is_ok());
        ASSERT_TRUE(memory.write_u32(dir + 20, 0).is_ok());  // Characteristics
    }

    void write_tls_directory64(u32 template_bytes = kTemplateBytes,
                               u32 zero_fill = kZeroFill) {
        const u64 dir = kImageBase + kTlsDirRva;
        pe.is_64bit = true;
        pe.data_directories[pe::DIR_TLS].VirtualAddress = kTlsDirRva;
        pe.data_directories[pe::DIR_TLS].Size = 40;  // IMAGE_TLS_DIRECTORY64
        ASSERT_TRUE(memory.write_u64(dir + 0, kTemplateVa).is_ok());
        ASSERT_TRUE(memory.write_u64(dir + 8, kTemplateVa + template_bytes).is_ok());
        ASSERT_TRUE(memory.write_u64(dir + 16, kIndexVa).is_ok());
        ASSERT_TRUE(memory.write_u64(dir + 24, kCallbacksVa).is_ok());
        ASSERT_TRUE(memory.write_u32(dir + 32, zero_fill).is_ok());
        ASSERT_TRUE(memory.write_u32(dir + 36, 0).is_ok());  // Characteristics
    }

    [[nodiscard]] std::optional<RunResult> run_setup() {
        return setup_main_image_tls(config, memory, modules, pe, image,
                                    teb_info, exe_path, tls_callbacks);
    }

    [[nodiscard]] u64 tls_array_of(u64 teb) {
        return pe.is_64bit
            ? memory.read_u64(teb + 0x58).value_or(0)
            : memory.read_u32(teb + 0x2C).value_or(0);
    }

    [[nodiscard]] u64 slot_block(u64 teb, u32 index) {
        const u64 array = tls_array_of(teb);
        EXPECT_NE(array, 0u);
        return pe.is_64bit
            ? memory.read_u64(array + index * 8u).value_or(0)
            : memory.read_u32(array + index * 4u).value_or(0);
    }

    /// The whole block must be readable: the template bytes copied, the
    /// SizeOfZeroFill bytes after them zero.
    void expect_block(u64 block) {
        ASSERT_NE(block, 0u);
        std::vector<u8> bytes(kBlockBytes, 0xCC);
        ASSERT_TRUE(memory.read_bytes(block, bytes.data(), bytes.size()).is_ok())
            << "the block does not cover (End - Start) + SizeOfZeroFill = "
            << kBlockBytes << " bytes";
        const auto pattern = template_pattern();
        for (u32 i = 0; i < kTemplateBytes; ++i) {
            EXPECT_EQ(bytes[i], pattern[i]) << "template byte " << i;
        }
        for (u32 i = kTemplateBytes; i < kBlockBytes; ++i) {
            if (bytes[i] != 0) {
                ADD_FAILURE() << "zero-fill byte " << i << " is "
                              << static_cast<unsigned>(bytes[i]);
                break;
            }
        }
    }

    /// A thread created after the EXE's TLS was set up: registering its TEB
    /// gives it its own index-0 block.
    [[nodiscard]] u64 register_late_thread() {
        EXPECT_TRUE(memory.map_region(kLateTebAddress, 0x2000,
                                      MemoryProtection::ReadWrite).is_ok());
        const bool published = pe.is_64bit
            ? memory.write_u64(kLateTebAddress + 0x58, kLateTlsArray).is_ok()
            : memory.write_u32(kLateTebAddress + 0x2C,
                               static_cast<u32>(kLateTlsArray)).is_ok();
        EXPECT_TRUE(published);
        modules.register_thread_teb(kLateTebAddress, pe.is_64bit ? 64u : 32u);
        return slot_block(kLateTebAddress, 0);
    }

    GuestMemory memory;
    winapi::ThunkRegistry registry{0x70000000};
    winapi::ModuleManager modules{registry};
    RunConfig config;
    pe::ParsedPe pe{};
    pe::MappedImage image{};
    pe::TebInfo teb_info{};
    std::string exe_path{"C:\\main.exe"};
    u64 tls_callbacks = 0;
};

TEST_F(MainImageTlsTest, X86BlockCoversTemplateAndZeroFill) {
    write_tls_directory32();

    const auto failure = run_setup();
    ASSERT_FALSE(failure.has_value()) << failure->error_message;

    // The EXE is the first image with TLS, so its index is 0.
    const auto index = memory.read_u32(kIndexVa);
    ASSERT_TRUE(index.is_ok());
    ASSERT_EQ(index.value(), 0u);
    expect_block(slot_block(kTebAddress, 0));
    EXPECT_EQ(tls_callbacks, kCallbacksVa);

    const u64 late_block = register_late_thread();
    EXPECT_NE(late_block, slot_block(kTebAddress, 0));
    expect_block(late_block);
}

TEST_F(MainImageTlsTest, X64BlockCoversTemplateAndZeroFill) {
    write_tls_directory64();

    const auto failure = run_setup();
    ASSERT_FALSE(failure.has_value()) << failure->error_message;

    const auto index = memory.read_u32(kIndexVa);
    ASSERT_TRUE(index.is_ok());
    ASSERT_EQ(index.value(), 0u);
    expect_block(slot_block(kTebAddress, 0));
    EXPECT_EQ(tls_callbacks, kCallbacksVa);

    const u64 late_block = register_late_thread();
    EXPECT_NE(late_block, slot_block(kTebAddress, 0));
    expect_block(late_block);
}

// The main image's slot is the loader's, so worker-thread setup replays it
// from the same record as every DLL's.
TEST_F(MainImageTlsTest, MainImageSlotIsRecordedWithTheLoader) {
    write_tls_directory32();
    const auto failure = run_setup();
    ASSERT_FALSE(failure.has_value()) << failure->error_message;

    const auto slots = modules.dll_tls_slots();
    ASSERT_EQ(slots.size(), 1u);
    EXPECT_EQ(slots[0].slot_index, 0u);
    EXPECT_EQ(slots[0].template_start, kTemplateVa);
    EXPECT_EQ(slots[0].template_size, kTemplateBytes);
    EXPECT_EQ(slots[0].zero_fill, kZeroFill);
    EXPECT_EQ(slots[0].bitness, 32u);
}

// tls_empty_block_probe empty (x86 and x64): Start == End with no zero fill
// still takes index 0 (index: value=0x0), and the slot is a non-NULL pointer
// (slot_null=0x0) to a zero-byte block, whose address is valid memory.
class MainImageEmptyTlsTest : public MainImageTlsTest {
protected:
    void expect_empty_block() {
        const auto failure = run_setup();
        ASSERT_FALSE(failure.has_value()) << failure->error_message;

        ASSERT_EQ(memory.read_u32(kIndexVa).value_or(0xFFFFFFFFu), 0u);
        const u64 block = slot_block(kTebAddress, 0);
        ASSERT_NE(block, 0u);
        u8 byte = 0;
        EXPECT_TRUE(memory.read_bytes(block, &byte, 1).is_ok());
    }
};

TEST_F(MainImageEmptyTlsTest, X86EmptyBlockIsNonNull) {
    write_tls_directory32(/*template_bytes=*/0, /*zero_fill=*/0);
    expect_empty_block();
}

TEST_F(MainImageEmptyTlsTest, X64EmptyBlockIsNonNull) {
    write_tls_directory64(/*template_bytes=*/0, /*zero_fill=*/0);
    expect_empty_block();
}

// An EXE without a TLS directory still gets a primary-thread TLS array, and
// takes no implicit-TLS index: the first DLL with TLS gets index 0.
TEST_F(MainImageTlsTest, NoDirectoryPublishesArrayAndTakesNoIndex) {
    pe.is_64bit = true;
    const auto failure = run_setup();
    ASSERT_FALSE(failure.has_value()) << failure->error_message;

    EXPECT_NE(tls_array_of(kTebAddress), 0u);
    EXPECT_TRUE(modules.dll_tls_slots().empty());
    EXPECT_EQ(tls_callbacks, 0u);
}

TEST_F(MainImageTlsTest, MainImageMustTakeIndexZero) {
    write_tls_directory64();
    ASSERT_FALSE(run_setup().has_value());

    // A second image set up through the same path would get index 1.
    const auto failure = run_setup();
    ASSERT_TRUE(failure.has_value());
    EXPECT_EQ(failure->error_message, "Main-image TLS index is not 0");
}

TEST_F(MainImageTlsTest, BackwardsTemplateIsRejected) {
    write_tls_directory32();
    ASSERT_TRUE(memory.write_u32(kImageBase + kTlsDirRva + 4,
                                 static_cast<u32>(kTemplateVa - 1)).is_ok());
    const auto failure = run_setup();
    ASSERT_TRUE(failure.has_value());
    EXPECT_EQ(failure->error_message, "Invalid main-image TLS directory");
    EXPECT_TRUE(modules.dll_tls_slots().empty());
}

}  // namespace
}  // namespace vitreo::cli
