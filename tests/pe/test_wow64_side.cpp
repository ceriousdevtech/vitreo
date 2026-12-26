// SPDX-License-Identifier: LGPL-2.1-only
//
// The 64-bit side of a 32-bit process. Expected relations are the Windows
// recording tools/oracle_probe/wow64_side_probe.expected (the quoted lines).

#include <gtest/gtest.h>

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "core/pe/loader/wow64_side.hpp"

using namespace vitreo;

namespace {

struct Wow64Process {
    GuestMemory memory;
    cpu::CpuState cpu;
    u64 teb32{0};
    u64 peb32{0};
    u64 peb64{0};
    u64 teb64{0};
    static constexpr u64 kImageBase = 0x00400000;
    static constexpr u64 kNtdll64 = 0x7E000000;

    Wow64Process() {
        cpu.init_protected_mode();
        pe::TebConfig config;
        config.stack_base = 0x70000000;
        config.stack_bottom = 0x6FF00000;
        config.image_base = kImageBase;
        config.process_id = 41;
        config.thread_id = 73;
        config.is_64bit = false;
        const auto result = pe::setup_teb(memory, cpu, config);
        EXPECT_TRUE(result.is_ok());
        teb32 = result.value().teb_address;
        peb32 = result.value().peb_address;

        pe::TebModuleInfo image;
        image.base_address = kImageBase;
        image.path = "C:\\app\\guest.exe";
        image.size_of_image = 0x10000;
        image.is_executable = true;
        pe::TebModuleInfo ntdll;
        ntdll.base_address = kNtdll64;
        ntdll.path = "C:\\Windows\\System32\\ntdll.dll";
        ntdll.size_of_image = 0x10000;
        peb64 = pe::create_wow64_peb(memory, peb32, kImageBase, image.path,
                                     {image, ntdll});
        teb64 = pe::create_wow64_teb(memory, teb32, 41, 73);
        pe::apply_wow64_thread_state(cpu, teb64);
    }
};

std::u16string unicode_string64(const GuestMemory& memory, u64 address) {
    const u16 bytes = memory.read_u16(address).value_or(0);
    const u64 buffer = memory.read_u64(address + 8).value_or(0);
    std::u16string out;
    for (u16 i = 0; i < bytes / 2; ++i) {
        out.push_back(static_cast<char16_t>(
            memory.read_u16(buffer + i * 2u).value_or(0)));
    }
    return out;
}

TEST(Wow64SideTest, Peb64CarriesTheProcessValuesBelowFourGigabytes) {
    Wow64Process process;
    ASSERT_NE(process.peb64, 0u);
    // "peb64 query=00000000 where=below-4g"
    EXPECT_LT(process.peb64, 0x100000000ull);
    EXPECT_EQ(pe::wow64_peb_address(), process.peb64);
    // "peb64 BeingDebugged=0 ImageBase==peb32.ImageBase:1"
    EXPECT_EQ(process.memory.read_u8(process.peb64 + 0x02).value(), 0u);
    EXPECT_EQ(process.memory.read_u64(process.peb64 + 0x10).value(),
              process.memory.read_u32(process.peb32 + 0x08).value());
    // "peb64 NtGlobalFlag=0"
    EXPECT_EQ(process.memory.read_u32(process.peb64 + 0xBC).value(), 0u);
    // "peb64 OSMajor/Minor/Build==ours:1 peb32 OSMajor/Minor/Build==ours:1"
    EXPECT_EQ(process.memory.read_u32(process.peb64 + 0x118).value(),
              process.memory.read_u32(process.peb32 + 0xA4).value());
    EXPECT_EQ(process.memory.read_u32(process.peb64 + 0x11C).value(),
              process.memory.read_u32(process.peb32 + 0xA8).value());
    EXPECT_EQ(process.memory.read_u16(process.peb64 + 0x120).value(),
              process.memory.read_u16(process.peb32 + 0xAC).value());
    EXPECT_NE(process.memory.read_u32(process.peb64 + 0x118).value(), 0u);
}

TEST(Wow64SideTest, LoaderList64StartsWithTheImageThenNtdll) {
    Wow64Process process;
    const u64 ldr = process.memory.read_u64(process.peb64 + 0x18).value();
    ASSERT_NE(ldr, 0u);
    // "ldr64 Length=58 Initialized=1"
    EXPECT_EQ(process.memory.read_u32(ldr).value(), 0x58u);
    EXPECT_EQ(process.memory.read_u8(ldr + 4).value(), 1u);
    // "ldr64 #0 <image>", "ldr64 #1 ntdll.dll ... dir=system32"
    const u64 head = ldr + 0x10;
    const u64 first = process.memory.read_u64(head).value();
    ASSERT_NE(first, head);
    EXPECT_EQ(process.memory.read_u64(first + 0x30).value(), Wow64Process::kImageBase);
    const u64 second = process.memory.read_u64(first).value();
    ASSERT_NE(second, head);
    EXPECT_EQ(process.memory.read_u64(second + 0x30).value(), Wow64Process::kNtdll64);
    EXPECT_NE(process.memory.read_u32(second + 0x40).value(), 0u);  // SizeOfImage
    EXPECT_EQ(unicode_string64(process.memory, second + 0x58), u"ntdll.dll");
    EXPECT_EQ(unicode_string64(process.memory, second + 0x48),
              u"C:\\Windows\\System32\\ntdll.dll");
    EXPECT_EQ(process.memory.read_u64(second).value(), head);
    // The 32-bit list is its own: it does not hold the 64-bit ntdll.
    const u64 ldr32 = process.memory.read_u32(process.peb32 + 0x0C).value();
    const u64 head32 = ldr32 + 0x0C;
    for (u64 entry = process.memory.read_u32(head32).value(); entry != head32;
         entry = process.memory.read_u32(entry).value()) {
        EXPECT_NE(process.memory.read_u32(entry + 0x18).value(),
                  static_cast<u32>(Wow64Process::kNtdll64));
    }
}

TEST(Wow64SideTest, Teb64IsLinkedWithTheThreadsTeb32) {
    Wow64Process process;
    ASSERT_NE(process.teb64, 0u);
    const GuestMemory& memory = process.memory;
    // "teb64 query=00000000 where=below-4g Self==teb64:1 Peb==peb64:1"
    EXPECT_LT(process.teb64, 0x100000000ull);
    EXPECT_EQ(memory.read_u64(process.teb64 + 0x30).value(), process.teb64);
    EXPECT_EQ(memory.read_u64(process.teb64 + 0x60).value(), process.peb64);
    // "teb64 first-field-is-teb32:1"
    EXPECT_EQ(memory.read_u64(process.teb64 + 0x00).value(), process.teb32);
    // "teb64 ClientId==teb32 ClientId:1 pid-matches:1"
    EXPECT_EQ(memory.read_u64(process.teb64 + 0x40).value(),
              memory.read_u32(process.teb32 + 0x20).value());
    EXPECT_EQ(memory.read_u64(process.teb64 + 0x48).value(),
              memory.read_u32(process.teb32 + 0x24).value());
    EXPECT_EQ(memory.read_u64(process.teb64 + 0x40).value(), 41u);
    // "teb64 stack=below-4g size-nonzero:1 distinct-from-32-bit-stack:1"
    const u64 base64 = memory.read_u64(process.teb64 + 0x08).value();
    const u64 limit64 = memory.read_u64(process.teb64 + 0x10).value();
    const u64 base32 = memory.read_u32(process.teb32 + 0x04).value();
    const u64 limit32 = memory.read_u32(process.teb32 + 0x08).value();
    EXPECT_GT(base64, limit64);
    EXPECT_LT(base64, 0x100000000ull);
    EXPECT_TRUE(base64 <= limit32 || limit64 >= base32);
    // "teb32 Self==teb32:1 Peb==peb32:1", "teb32 +0xF70==teb64:1"
    EXPECT_EQ(memory.read_u32(process.teb32 + 0x18).value(),
              static_cast<u32>(process.teb32));
    EXPECT_EQ(memory.read_u32(process.teb32 + 0x30).value(),
              static_cast<u32>(process.peb32));
    EXPECT_EQ(memory.read_u32(process.teb32 + 0xF70).value(),
              static_cast<u32>(process.teb64));
    EXPECT_EQ(pe::wow64_teb_of(memory, process.teb32), process.teb64);
}

TEST(Wow64SideTest, ThreadStateAddresses64BitCodeAtItsTeb64) {
    Wow64Process process;
    // 64-bit code reaches its TEB through GS; the WoW64 layer keeps the
    // address in R12 ("ctx64 ... r12==teb64:1"). FS still names the TEB32.
    EXPECT_EQ(process.cpu.seg.gs_desc.base, process.teb64);
    EXPECT_EQ(process.cpu.gpr.r12, process.teb64);
    EXPECT_EQ(process.cpu.seg.fs_desc.base, process.teb32);
}

TEST(Wow64SideTest, ASecondThreadGetsItsOwnTeb64AndReleasesIt) {
    Wow64Process process;
    constexpr u64 kSecondTeb32 = 0x60000000;
    ASSERT_TRUE(process.memory.map_region(kSecondTeb32, 0x2000,
                                          MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(process.memory.write_u32(kSecondTeb32 + 0x18,
                                         static_cast<u32>(kSecondTeb32)).is_ok());
    const u64 second = pe::create_wow64_teb(process.memory, kSecondTeb32, 41, 74);
    ASSERT_NE(second, 0u);
    EXPECT_NE(second, process.teb64);
    EXPECT_EQ(process.memory.read_u64(second + 0x60).value(), process.peb64);
    EXPECT_EQ(process.memory.read_u64(second + 0x48).value(), 74u);
    pe::release_wow64_teb(process.memory, second);
    EXPECT_FALSE(process.memory.read_u64(second + 0x30).is_ok());
    // The first thread's is untouched.
    EXPECT_EQ(process.memory.read_u64(process.teb64 + 0x30).value(), process.teb64);
}

}  // namespace
