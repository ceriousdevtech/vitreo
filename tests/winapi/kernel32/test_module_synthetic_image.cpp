/// @file test_module_synthetic_image.cpp
/// @brief Tests for ModuleManager synthetic module images (PE headers, ntdll service veneers, linear-reservation cap)

#include "core/pe/loader/teb_setup.hpp"
#include "core/cpu/interpreter/interpreter.hpp"
#include "module_test_fixture.hpp"
#include "winapi/common/synthetic_version_resource.hpp"
#include "winapi/core/host_code_layout.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/bcrypt/bcrypt.hpp"
#include "winapi/system/ncrypt/ncrypt.hpp"
#include "winapi/system/ntdll/ntdll_system_services.hpp"
#include "winapi/system/win32u/win32u.hpp"
#include "winapi/system/win32u/win32u_system_services.hpp"

#include <optional>

TEST(ModuleManagerSyntheticImageTest, RtlInitUnicodeStringRunsInsideNtdllInBothGuestAbis) {
    constexpr GuestAddr kData = 0x20000;
    constexpr GuestAddr kStack = 0x30000;
    constexpr GuestAddr kSource = kData + 0x100;
    constexpr GuestAddr kBadSource = 0x50000;
    constexpr GuestAddr kReturn = 0x60000;
    for (bool wide : {false, true}) {
        SCOPED_TRACE(wide);
        GuestMemory memory;
        if (wide) memory.set_maximum_user_address(0x00007FFF'FFFEFFFFULL);
        ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kStack, 0x1000, MemoryProtection::ReadWrite).is_ok());
        constexpr char16_t text[] = u"Hello";
        ASSERT_TRUE(memory.write_bytes(kSource, reinterpret_cast<const Byte*>(text), sizeof(text)).is_ok());

        capsule::Vfs vfs;
        ThunkRegistry registry(0x70000000);
        DllExports exports;
        exports.entries.push_back(ExportEntry{"RtlInitUnicodeString", 1, [](Marshaler&) {}, 8});
        ASSERT_TRUE(registry.register_dll("ntdll.dll", std::move(exports)).is_ok());
        ModuleManager modules(registry);
        modules.attach_dynamic_loader(memory, vfs, wide);
        const GuestAddr base = modules.synthetic_module_arena() +
            (NTDLL_BASE - SYNTHETIC_MODULE_BASE_X86);
        modules.register_module("ntdll.dll", base, "C:\\Windows\\System32\\ntdll.dll");
        modules.materialize_synthetic_modules();
        const GuestAddr entry = modules.get_proc_address(base, "RtlInitUnicodeString");
        ASSERT_GE(entry, base);
        ASSERT_LT(entry, base + synthetic_module_image_size("ntdll.dll"));
        ASSERT_TRUE(memory.has_protection(entry, 1, MemoryProtection::Execute));

        for (GuestAddr source : {kSource, GuestAddr{0}, kBadSource}) {
            SCOPED_TRACE(source);
            cpu::CpuState guest;
            constexpr GuestAddr sp = kStack + 0x800;
            if (wide) {
                guest.init_long_mode();
                guest.gpr.rcx = kData;
                guest.gpr.rdx = source;
                ASSERT_TRUE(memory.write_u64(sp, kReturn).is_ok());
            } else {
                guest.init_protected_mode();
                ASSERT_TRUE(memory.write_u32(sp, kReturn).is_ok());
                ASSERT_TRUE(memory.write_u32(sp + 4, kData).is_ok());
                ASSERT_TRUE(memory.write_u32(sp + 8, source).is_ok());
            }
            ASSERT_TRUE(memory.write_u32(kData, 0xaaaaaaaau).is_ok());
            guest.set_sp(sp);
            guest.rip = entry;
            cpu::Interpreter interpreter(guest, memory);
            bool faulted = false;
            for (unsigned step = 0; step < 128 && guest.rip != kReturn; ++step) {
                if (interpreter.step() != cpu::ExecResult::Exception) continue;
                faulted = true;
                EXPECT_EQ(interpreter.context().exception_addr, kBadSource);
                EXPECT_EQ(interpreter.context().exception_error, 0u);
                break;
            }
            EXPECT_EQ(faulted, source == kBadSource);
            if (!faulted) {
                EXPECT_EQ(guest.rip, kReturn);
                EXPECT_EQ(guest.sp(), sp + (wide ? 8 : 12));
            }
            // Values and initialization on a failed source read come from
            // the native RTL init and RTL init fault probes for both ABIs.
            EXPECT_EQ(memory.read_u16(kData).value(), source == kSource ? 10u : 0u);
            EXPECT_EQ(memory.read_u16(kData + 2).value(), source == kSource ? 12u : 0u);
            if (wide) EXPECT_EQ(memory.read_u64(kData + 8).value(), source);
            else EXPECT_EQ(memory.read_u32(kData + 4).value(), source);
        }
    }
}

TEST(ModuleManagerSyntheticImageTest, NtdllPublishesExportsBeyondOneSlot) {
    for (bool is_64bit : {false, true}) {
        SCOPED_TRACE(is_64bit);
        GuestMemory memory;
        if (is_64bit) memory.set_maximum_user_address(0x00007FFF'FFFEFFFFULL);
        capsule::Vfs vfs;
        ThunkRegistry registry(0x70000000);
        ModuleManager modules(registry);
        modules.attach_dynamic_loader(memory, vfs, is_64bit);
        const auto arena = modules.synthetic_module_arena();
        const auto base = arena + (NTDLL_BASE - SYNTHETIC_MODULE_BASE_X86);
        const auto user = arena + (USER32_BASE - SYNTHETIC_MODULE_BASE_X86);
        modules.register_module("ntdll.dll", base, "C:\\Windows\\System32\\ntdll.dll");
        modules.register_module("user32.dll", user, "C:\\Windows\\System32\\user32.dll");

        DllExports exports;
        const std::string prefix = "CapacityProbeGuestExport_" + std::string(40, 'x');
        constexpr u16 export_count = 1024;
        for (u16 i = 0; i < export_count; ++i) {
            exports.entries.push_back(ExportEntry{prefix + std::to_string(i),
                static_cast<u16>(i + 1), [](Marshaler&) {}});
        }
        ASSERT_TRUE(registry.register_dll("ntdll.dll", std::move(exports)).is_ok());
        modules.materialize_synthetic_modules();
        EXPECT_EQ(modules.get_module_handle("user32.dll"), user);
        EXPECT_EQ(memory.read_u16(user).value(), 0x5A4Du);

        const auto optional = base + memory.read_u32(base + 0x3C).value() + 24;
        const auto directory = optional + (is_64bit ? 0x70 : 0x60);
        const auto export_rva = memory.read_u32(directory).value();
        const auto export_size = memory.read_u32(directory + 4).value();
        ASSERT_NE(export_rva, 0u);
        ASSERT_GT(export_size, SYNTHETIC_MODULE_SLOT_SIZE);
        const auto table = base + export_rva;
        // WoW64 also publishes the transition variable alongside the entries.
        EXPECT_EQ(memory.read_u32(table + 24).value(), export_count + (is_64bit ? 0u : 1u));
        const auto address_table = base + memory.read_u32(table + 28).value();
        const auto last_rva = memory.read_u32(address_table + 4 * (export_count - 1)).value();
        ASSERT_GE(last_rva, export_rva + export_size);
        EXPECT_EQ(modules.get_proc_address(base, prefix + std::to_string(export_count - 1)),
                  base + last_rva);
        EXPECT_TRUE(memory.has_protection(base + last_rva, 1, MemoryProtection::Execute));
    }
}

TEST(ModuleManagerSyntheticImageTest, KernelBaseCanGrowAfterStartupRegistration) {
    for (bool is_64bit : {false, true}) {
        SCOPED_TRACE(is_64bit);
        GuestMemory memory;
        if (is_64bit) memory.set_maximum_user_address(0x00007FFF'FFFEFFFFULL);
        capsule::Vfs vfs;
        ThunkRegistry registry(0x70000000);
        ModuleManager modules(registry);
        modules.attach_dynamic_loader(memory, vfs, is_64bit);
        const auto arena = modules.synthetic_module_arena();
        const auto kernelbase = arena + (KERNELBASE_BASE - SYNTHETIC_MODULE_BASE_X86);
        const auto user32 = arena + (USER32_BASE - SYNTHETIC_MODULE_BASE_X86);
        modules.register_module("kernelbase.dll", kernelbase, "C:\\Windows\\System32\\kernelbase.dll");
        modules.register_module("user32.dll", user32, "C:\\Windows\\System32\\user32.dll");

        DllExports exports;
        const std::string prefix = "CapacityProbeGuestExport_" + std::string(40, 'x');
        constexpr u16 export_count = 1024;
        for (u16 i = 0; i < export_count; ++i) {
            exports.entries.push_back(ExportEntry{prefix + std::to_string(i),
                static_cast<u16>(i + 1), [](Marshaler&) {}});
        }
        ASSERT_TRUE(registry.register_dll("kernelbase.dll", std::move(exports)).is_ok());
        modules.materialize_synthetic_modules();

        ASSERT_EQ(modules.get_module_handle("kernelbase.dll"), kernelbase);
        ASSERT_TRUE(memory.is_mapped(kernelbase, 2 * SYNTHETIC_MODULE_SLOT_SIZE));
        const GuestAddr entry = modules.get_proc_address(kernelbase,
            prefix + std::to_string(export_count - 1));
        ASSERT_NE(entry, 0u);
        EXPECT_TRUE(memory.has_protection(entry, 1, MemoryProtection::Execute));
        EXPECT_EQ(memory.read_u16(user32).value(), 0x5A4Du);
    }
}

TEST(ModuleManagerSyntheticImageTest, NCryptPublishesBCryptForwarders) {
    for (bool is_64bit : {false, true}) {
        SCOPED_TRACE(is_64bit);
        GuestMemory memory;
        if (is_64bit) memory.set_maximum_user_address(0x00007FFF'FFFEFFFFULL);
        capsule::Vfs vfs;
        ThunkRegistry registry(0x70000000);
        BcryptManager bcrypt;
        ASSERT_TRUE(registry.register_dll("bcrypt.dll", create_bcrypt_thunks(bcrypt)).is_ok());
        ASSERT_TRUE(registry.register_dll("ncrypt.dll", create_ncrypt_thunks()).is_ok());

        ModuleManager modules(registry);
        modules.attach_dynamic_loader(memory, vfs, is_64bit);
        const GuestAddr ncrypt = modules.ensure_static_import_module("ncrypt.dll");
        ASSERT_NE(ncrypt, 0u);

        // System32 and SysWOW64 ncrypt.dll on Windows build 26200 both
        // export BCryptOpenAlgorithmProvider at ordinal 42.
        constexpr u16 kOpenProviderOrdinal = 42;
        constexpr std::string_view kName = "BCryptOpenAlgorithmProvider";
        constexpr std::string_view kForwarder = "BCRYPT.BCryptOpenAlgorithmProvider";
        const GuestAddr resolved = modules.get_proc_address(ncrypt, kName);
        ASSERT_NE(resolved, 0u);
        const GuestAddr target = modules.get_module_handle("bcrypt.dll");
        ASSERT_NE(target, 0u);
        EXPECT_EQ(resolved, modules.get_proc_address(target, kName));
        EXPECT_EQ(resolved, modules.get_proc_address_by_ordinal(ncrypt, kOpenProviderOrdinal));

        const u32 nt_offset = memory.read_u32(ncrypt + 0x3C).value();
        const GuestAddr directory = ncrypt + nt_offset + 24 + (is_64bit ? 0x70 : 0x60);
        const u32 export_rva = memory.read_u32(directory).value();
        const u32 export_size = memory.read_u32(directory + 4).value();
        const GuestAddr export_table = ncrypt + export_rva;
        const u32 first_ordinal = memory.read_u32(export_table + 16).value();
        const u32 functions_rva = memory.read_u32(export_table + 28).value();
        const u32 forwarder_rva = memory.read_u32(
            ncrypt + functions_rva + 4 * (kOpenProviderOrdinal - first_ordinal)).value();
        ASSERT_GE(forwarder_rva, export_rva);
        ASSERT_LT(forwarder_rva + kForwarder.size(), export_rva + export_size);
        for (usize i = 0; i < kForwarder.size(); ++i) {
            EXPECT_EQ(memory.read_u8(ncrypt + forwarder_rva + i).value(), kForwarder[i]);
        }
        EXPECT_EQ(memory.read_u8(ncrypt + forwarder_rva + kForwarder.size()).value(), 0u);

        EXPECT_NE(modules.get_proc_address(ncrypt, "NCryptOpenStorageProvider"), 0u);
        modules.materialize_synthetic_modules();
        EXPECT_EQ(modules.get_proc_address(ncrypt, kName),
                  modules.get_proc_address(target, kName));
        EXPECT_NE(modules.get_proc_address(ncrypt, kName), 0u);
        EXPECT_EQ(modules.get_proc_address(ncrypt, "NotAnNCryptExport"), 0u);
        EXPECT_EQ(get_last_error(), error_codes::ERROR_PROC_NOT_FOUND);
    }
}

TEST(ModuleManagerSyntheticImageTest, LoadDoesNotPublishAnOccupiedBase) {
    for (bool is_64bit : {false, true}) {
        SCOPED_TRACE(is_64bit);
        GuestMemory memory;
        if (is_64bit) memory.set_maximum_user_address(0x00007FFF'FFFEFFFFULL);
        capsule::Vfs vfs;
        ThunkRegistry registry(0x70000000);
        DllExports exports;
        exports.entries.push_back(ExportEntry{"TestExport", 1, [](Marshaler&) {}});
        ASSERT_TRUE(registry.register_dll("ntdll.dll", std::move(exports)).is_ok());
        ModuleManager modules(registry);
        modules.attach_dynamic_loader(memory, vfs, is_64bit);

        const GuestAddr preferred = modules.synthetic_module_arena() +
                                    (NTDLL_BASE - SYNTHETIC_MODULE_BASE_X86);
        ASSERT_TRUE(memory.map_region(preferred, SYNTHETIC_MODULE_SLOT_SIZE,
                                      MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.write_u32(preferred, 0x12345678).is_ok());
        const GuestAddr base = modules.ensure_static_import_module("ntdll.dll");
        ASSERT_NE(base, 0u);
        EXPECT_NE(base, preferred);
        EXPECT_EQ(memory.read_u32(preferred).value(), 0x12345678u);
        ASSERT_EQ(memory.read_u16(base).value(), 0x5A4Du);
        const u32 pe_offset = memory.read_u32(base + 0x3C).value();
        EXPECT_EQ(memory.read_u32(base + pe_offset).value(), 0x00004550u);
        EXPECT_EQ(modules.get_module_handle("ntdll.dll"), base);
    }
}

TEST(ModuleManagerSyntheticImageTest, X86HandleBacksValidPeHeaderOutsideStack) {
    GuestMemory memory;
    capsule::Vfs vfs;
    ThunkRegistry registry(0x70000000);
    ModuleManager modules(registry);
    modules.attach_dynamic_loader(memory, vfs, false);

    modules.register_module(
        "ntdll.dll", NTDLL_BASE, "C:\\Windows\\System32\\ntdll.dll");

    EXPECT_LT(NTDLL_BASE + SYNTHETIC_MODULE_SLOT_SIZE, 0x7F000000u);
    ASSERT_EQ(memory.read_u16(NTDLL_BASE).value(), 0x5A4Du);
    const u32 nt_offset = memory.read_u32(NTDLL_BASE + 0x3C).value();
    ASSERT_EQ(memory.read_u32(NTDLL_BASE + nt_offset).value(), 0x00004550u);
    EXPECT_EQ(memory.read_u16(NTDLL_BASE + nt_offset + 4).value(), 0x014Cu);
    EXPECT_EQ(memory.read_u16(NTDLL_BASE + nt_offset + 20).value(), 0x00E0u);
    EXPECT_EQ(
        memory.read_u32(NTDLL_BASE + nt_offset + 24 + 0x5C).value(), 16u);
}

TEST(ModuleManagerSyntheticImageTest, X86NtdllNtExportUsesTheWow64ServiceStub) {
    GuestMemory memory;
    capsule::Vfs vfs;
    ThunkRegistry registry(0x70000000);
    ModuleManager modules(registry);
    modules.attach_dynamic_loader(memory, vfs, false);
    modules.register_module(
        "ntdll.dll", NTDLL_BASE, "C:\\Windows\\System32\\ntdll.dll");

    DllExports ntdll_exports;
    ntdll_exports.entries.push_back(
        ExportEntry{"NtQueryInformationProcess", 2, [](Marshaler&) {}, 20});
    ASSERT_TRUE(
        registry.register_dll("ntdll.dll", std::move(ntdll_exports)).is_ok());
    modules.materialize_synthetic_modules();

    ASSERT_EQ(modules.get_module_handle("ntdll.dll"), NTDLL_BASE);
    ASSERT_EQ(memory.read_u16(NTDLL_BASE).value(), 0x5A4Du);
    const u32 nt_offset = memory.read_u32(NTDLL_BASE + 0x3C).value();
    ASSERT_EQ(memory.read_u32(NTDLL_BASE + nt_offset).value(), 0x00004550u);

    const GuestAddr optional = NTDLL_BASE + nt_offset + 24;
    const u32 export_rva = memory.read_u32(optional + 0x60).value();
    const u32 export_size = memory.read_u32(optional + 0x64).value();
    ASSERT_NE(export_rva, 0u);
    ASSERT_NE(export_size, 0u);

    const GuestAddr directory = NTDLL_BASE + export_rva;
    const u32 ordinal_base = memory.read_u32(directory + 16).value();
    const u32 function_count = memory.read_u32(directory + 20).value();
    const u32 name_count = memory.read_u32(directory + 24).value();
    const u32 functions_rva = memory.read_u32(directory + 28).value();
    const u32 names_rva = memory.read_u32(directory + 32).value();
    const u32 ordinals_rva = memory.read_u32(directory + 36).value();
    // The service and the Wow64Transition variable.
    ASSERT_EQ(name_count, 2u);

    GuestAddr resolved_stub = 0;
    for (u32 i = 0; i < name_count; ++i) {
        const u32 name_rva =
            memory.read_u32(NTDLL_BASE + names_rva + i * 4).value();
        std::string name;
        for (u32 j = 0; j < 128; ++j) {
            const u8 byte =
                memory.read_u8(NTDLL_BASE + name_rva + j).value();
            if (byte == 0) break;
            name.push_back(static_cast<char>(byte));
        }
        if (name != "NtQueryInformationProcess") continue;

        const u16 ordinal_index =
            memory.read_u16(NTDLL_BASE + ordinals_rva + i * 2).value();
        ASSERT_LT(ordinal_index, function_count);
        const u32 stub_rva = memory.read_u32(
            NTDLL_BASE + functions_rva + ordinal_index * 4).value();
        EXPECT_EQ(ordinal_base + ordinal_index, 2u);
        EXPECT_GE(stub_rva, export_rva + export_size);
        resolved_stub = NTDLL_BASE + stub_rva;
        break;
    }

    ASSERT_NE(resolved_stub, 0u);
    // Direct PE parsers and GetProcAddress observe the same exported address.
    // The number is the service's rank (its only service: 0), not its
    // ordinal. The stub is WoW64's, 16 bytes
    // (tools/oracle_probe/nt_debug_services_probe32.entry.expected,
    // "entry stub bytes=b8nnnnnnnnbaggggggggffd2c2040090"):
    //   mov eax, n ; mov edx, gate ; call edx ; ret 20 ; nop
    EXPECT_EQ(memory.read_u8(resolved_stub + 0).value(), 0xB8u);
    EXPECT_EQ(memory.read_u32(resolved_stub + 1).value(), 0u);
    EXPECT_EQ(memory.read_u8(resolved_stub + 5).value(), 0xBAu);
    const GuestAddr gate = memory.read_u32(resolved_stub + 6).value();
    EXPECT_EQ(memory.read_u16(resolved_stub + 10).value(), 0xD2FFu);
    EXPECT_EQ(memory.read_u8(resolved_stub + 12).value(), 0xC2u);
    EXPECT_EQ(memory.read_u16(resolved_stub + 13).value(), 20u);
    EXPECT_EQ(memory.read_u8(resolved_stub + 15).value(), 0x90u);
    // The gate is inside ntdll and jumps through Wow64Transition, which
    // holds the address TEB+0xC0 holds ("entry gate", "entry teb_c0").
    EXPECT_GT(gate, NTDLL_BASE);
    EXPECT_LT(gate, NTDLL_BASE + 0x10000u);
    EXPECT_EQ(memory.read_u16(gate).value(), 0x25FFu);
    const GuestAddr transition = memory.read_u32(gate + 2).value();
    EXPECT_EQ(memory.read_u32(transition).value(),
              static_cast<u32>(pe::WOW64_GATE_ADDRESS));
    EXPECT_EQ(registry.lookup_data_export("ntdll.dll", "Wow64Transition"),
              transition);
    EXPECT_EQ(registry.native_service_thunk(0),
              registry.get_thunk_address("ntdll.dll",
                                         "NtQueryInformationProcess").value());
    EXPECT_EQ(registry.native_service_thunk(1), 0u);
    EXPECT_EQ(modules.get_proc_address(
                  NTDLL_BASE, "NtQueryInformationProcess"),
              resolved_stub);
}

TEST(ModuleManagerSyntheticImageTest, X64HandleBacksValidPeHeaderInHighArena) {
    GuestMemory memory;
    capsule::Vfs vfs;
    ThunkRegistry registry(0x00007FFB'00000000ULL);
    ModuleManager modules(registry);
    modules.attach_dynamic_loader(memory, vfs, true);
    const GuestAddr NTDLL_BASE_X64 =
        modules.synthetic_module_arena() + 0x10000;
    modules.register_module(
        "ntdll.dll", NTDLL_BASE_X64, "C:\\Windows\\System32\\ntdll.dll");

    // RuntimeContext registers well-known module identities before it
    // populates ThunkRegistry. The first image is therefore header-only.
    const u32 initial_nt_offset =
        memory.read_u32(NTDLL_BASE_X64 + 0x3C).value();
    EXPECT_EQ(
        memory.read_u32(
            NTDLL_BASE_X64 + initial_nt_offset + 24 + 0x70).value(),
        0u);

    DllExports ntdll_exports;
    ntdll_exports.entries.push_back(
        ExportEntry{"NtQueryInformationProcess", 2, [](Marshaler&) {}});
    ntdll_exports.entries.push_back(
        ExportEntry{"ZwQueryInformationProcess", 101, [](Marshaler&) {}});
    ntdll_exports.entries.push_back(
        ExportEntry{"NtQuerySection", 100, [](Marshaler&) {}});
    ntdll_exports.entries.push_back(
        ExportEntry{"DbgUserBreakPoint", 102, [](Marshaler&) {}});
    ASSERT_TRUE(
        registry.register_dll("ntdll.dll", std::move(ntdll_exports)).is_ok());
    modules.materialize_synthetic_modules();

    ASSERT_EQ(modules.get_module_handle("ntdll.dll"), NTDLL_BASE_X64);
    ASSERT_EQ(memory.read_u16(NTDLL_BASE_X64).value(), 0x5A4Du);
    const u32 nt_offset = memory.read_u32(NTDLL_BASE_X64 + 0x3C).value();
    ASSERT_EQ(
        memory.read_u32(NTDLL_BASE_X64 + nt_offset).value(), 0x00004550u);
    EXPECT_EQ(
        memory.read_u16(NTDLL_BASE_X64 + nt_offset + 4).value(), 0x8664u);
    // .edata, .text and .rsrc.
    EXPECT_EQ(
        memory.read_u16(NTDLL_BASE_X64 + nt_offset + 6).value(), 3u);
    EXPECT_EQ(
        memory.read_u16(NTDLL_BASE_X64 + nt_offset + 20).value(), 0x00F0u);
    EXPECT_EQ(
        memory.read_u32(NTDLL_BASE_X64 + nt_offset + 24 + 0x6C).value(),
        16u);
    EXPECT_EQ(
        memory.read_u64(NTDLL_BASE_X64 + nt_offset + 24 + 0x18).value(),
        NTDLL_BASE_X64);

    // Guest code is allowed to parse a loaded module's export directory
    // directly instead of calling GetProcAddress. The synthetic image must
    // therefore expose the same named thunk exports as the registry.
    const GuestAddr optional = NTDLL_BASE_X64 + nt_offset + 24;
    const GuestAddr sections = optional + 0xF0;
    const u32 data_raw_size = memory.read_u32(sections + 0x10).value();
    const u32 code_rva = memory.read_u32(sections + 40 + 0x0C).value();
    const u32 code_raw_size =
        memory.read_u32(sections + 40 + 0x10).value();
    const u32 resource_raw_size =
        memory.read_u32(sections + 80 + 0x10).value();
    EXPECT_EQ(memory.read_u32(optional + 0x04).value(), code_raw_size);
    EXPECT_EQ(memory.read_u32(optional + 0x08).value(),
              data_raw_size + resource_raw_size);
    EXPECT_EQ(memory.read_u32(optional + 0x14).value(), code_rva);

    const u32 stored_checksum = memory.read_u32(optional + 0x40).value();
    ASSERT_NE(stored_checksum, 0u);
    u64 computed_checksum = 0;
    const auto image_size = synthetic_module_image_size("ntdll.dll");
    for (u32 offset = 0; offset < image_size; offset += 2) {
        u16 word = 0;
        if (offset != nt_offset + 24 + 0x40 &&
            offset != nt_offset + 24 + 0x42) {
            word = memory.read_u16(NTDLL_BASE_X64 + offset).value();
        }
        computed_checksum += word;
        computed_checksum =
            (computed_checksum & 0xFFFFu) + (computed_checksum >> 16);
    }
    computed_checksum =
        (computed_checksum & 0xFFFFu) + (computed_checksum >> 16);
    computed_checksum += image_size;
    EXPECT_EQ(stored_checksum, static_cast<u32>(computed_checksum));

    const u32 export_rva = memory.read_u32(optional + 0x70).value();
    const u32 export_size = memory.read_u32(optional + 0x74).value();
    ASSERT_NE(export_rva, 0u);
    ASSERT_NE(export_size, 0u);
    EXPECT_FALSE(memory.has_protection(
        NTDLL_BASE_X64 + export_rva, export_size,
        MemoryProtection::Execute));

    const GuestAddr directory = NTDLL_BASE_X64 + export_rva;
    const u32 ordinal_base = memory.read_u32(directory + 16).value();
    const u32 function_count = memory.read_u32(directory + 20).value();
    const u32 name_count = memory.read_u32(directory + 24).value();
    const u32 functions_rva = memory.read_u32(directory + 28).value();
    const u32 names_rva = memory.read_u32(directory + 32).value();
    const u32 ordinals_rva = memory.read_u32(directory + 36).value();
    ASSERT_EQ(name_count, 4u);

    GuestAddr resolved_stub = 0;
    GuestAddr breakpoint_stub = 0;
    for (u32 i = 0; i < name_count; ++i) {
        const u32 name_rva =
            memory.read_u32(NTDLL_BASE_X64 + names_rva + i * 4).value();
        std::string name;
        for (u32 j = 0; j < 128; ++j) {
            const u8 byte =
                memory.read_u8(NTDLL_BASE_X64 + name_rva + j).value();
            if (byte == 0) break;
            name.push_back(static_cast<char>(byte));
        }
        const u16 ordinal_index =
            memory.read_u16(NTDLL_BASE_X64 + ordinals_rva + i * 2).value();
        ASSERT_LT(ordinal_index, function_count);
        const u32 stub_rva = memory.read_u32(
            NTDLL_BASE_X64 + functions_rva + ordinal_index * 4).value();
        if (name == "DbgUserBreakPoint") {
            breakpoint_stub = NTDLL_BASE_X64 + stub_rva;
            continue;
        }
        if (name != "NtQueryInformationProcess") continue;
        EXPECT_EQ(ordinal_base + ordinal_index, 2u);
        EXPECT_GE(stub_rva, export_rva + export_size);
        resolved_stub = NTDLL_BASE_X64 + stub_rva;
        break;
    }

    ASSERT_NE(resolved_stub, 0u);
    EXPECT_TRUE(memory.has_protection(
        resolved_stub, 1, MemoryProtection::Execute));
    // A direct ntdll export parser observes the canonical x64 native-service
    // prologue used by sandbox interception validators. GetProcAddress must
    // identify this same exported entry point.
    EXPECT_EQ(memory.read_u8(resolved_stub + 0).value(), 0x4Cu);
    EXPECT_EQ(memory.read_u8(resolved_stub + 1).value(), 0x8Bu);
    EXPECT_EQ(memory.read_u8(resolved_stub + 2).value(), 0xD1u);
    EXPECT_EQ(memory.read_u8(resolved_stub + 3).value(), 0xB8u);
    // Native Windows x64 ntdll publishes NtQueryInformationProcess at 0x19.
    EXPECT_EQ(memory.read_u32(resolved_stub + 4).value(), 0x19u);
    EXPECT_EQ(memory.read_u8(resolved_stub + 8).value(), 0xF6u);
    EXPECT_EQ(memory.read_u8(resolved_stub + 9).value(), 0x04u);
    EXPECT_EQ(memory.read_u8(resolved_stub + 10).value(), 0x25u);
    EXPECT_EQ(memory.read_u32(resolved_stub + 11).value(), 0x7FFE0308u);
    EXPECT_EQ(memory.read_u8(resolved_stub + 15).value(), 0x01u);
    EXPECT_EQ(memory.read_u8(resolved_stub + 16).value(), 0x75u);
    EXPECT_EQ(memory.read_u8(resolved_stub + 17).value(), 0x03u);
    EXPECT_EQ(memory.read_u16(resolved_stub + 18).value(), 0x050Fu);
    EXPECT_EQ(memory.read_u8(resolved_stub + 20).value(), 0xC3u);
    EXPECT_EQ(memory.read_u16(resolved_stub + 21).value(), 0x2ECDu);
    EXPECT_EQ(memory.read_u8(resolved_stub + 23).value(), 0xC3u);
    // nop dword ptr [rax+rax+0] to the 32-byte stride.
    EXPECT_EQ(memory.read_u64(resolved_stub + 24).value(),
              0x00000000841F0FULL);
    // The `syscall` enters the service EAX names (an indirect syscall reaches
    // it with another number), so only native64's `int 2Eh` is an alias.
    EXPECT_FALSE(registry.is_dispatch_address(resolved_stub + 18));
    EXPECT_TRUE(registry.is_dispatch_address(resolved_stub + 21));
    EXPECT_EQ(registry.native_service_thunk(0x19),
              registry.get_thunk_address("ntdll.dll",
                                         "NtQueryInformationProcess").value());
    EXPECT_EQ(modules.get_proc_address(
                  NTDLL_BASE_X64, "NtQueryInformationProcess"),
              resolved_stub);
    EXPECT_EQ(modules.get_proc_address(
                  NTDLL_BASE_X64, "ZwQueryInformationProcess"),
              resolved_stub);

    ASSERT_NE(breakpoint_stub, 0u);
    EXPECT_EQ(memory.read_u8(breakpoint_stub).value(), 0xCCu);
    EXPECT_EQ(memory.read_u8(breakpoint_stub + 1).value(), 0xC3u);
    EXPECT_EQ(modules.get_proc_address(
                  NTDLL_BASE_X64, "DbgUserBreakPoint"),
              breakpoint_stub);
}

TEST(ModuleManagerSyntheticImageTest,
     X64LinearCapKeepsSyntheticAndDynamicModulesInsideReservation) {
    constexpr usize reservation = usize{32} * 1024 * 1024 * 1024;
    GuestMemory memory;
    ASSERT_TRUE(memory.enable_linear_reservation(reservation));
    memory.set_maximum_user_address(reservation - 1);

    char root_template[] = "/tmp/vitreo_dll_linear64_XXXXXX";
    const char* root = ::mkdtemp(root_template);
    ASSERT_NE(root, nullptr);
    const std::filesystem::path root_path(root);
    auto dll_bytes = build_notification_test_dll(/*is_64bit=*/true);
    auto* dos = reinterpret_cast<pe::DosHeader*>(dll_bytes.data());
    auto* optional = reinterpret_cast<pe::OptionalHeader64*>(
        dll_bytes.data() + dos->e_lfanew + sizeof(u32) +
        sizeof(pe::CoffHeader));
    // No preferred base forces ModuleManager's dynamic-placement policy.
    optional->ImageBase = 0;
    {
        std::ofstream output(root_path / "capped.dll", std::ios::binary);
        output.write(reinterpret_cast<const char*>(dll_bytes.data()),
                     static_cast<std::streamsize>(dll_bytes.size()));
    }

    capsule::Vfs vfs;
    ASSERT_TRUE(vfs.mount_drive(
        'C', std::make_unique<capsule::HostFileSystem>(root)).is_ok());
    ThunkRegistry registry(reservation - 0x00000005'00000000ULL);
    ModuleManager modules(registry);
    modules.attach_dynamic_loader(memory, vfs, true);

    const GuestAddr synthetic = modules.synthetic_module_arena();
    EXPECT_LT(synthetic, reservation);
    modules.register_module(
        "ntdll.dll", synthetic + 0x10000,
        "C:\\Windows\\System32\\ntdll.dll");
    EXPECT_EQ(modules.get_module_handle("ntdll.dll"), synthetic + 0x10000);
    EXPECT_TRUE(memory.read_u16(synthetic + 0x10000).is_ok());

    const GuestAddr dynamic = modules.load_library("C:\\capped.dll");
    ASSERT_NE(dynamic, 0u);
    EXPECT_LT(dynamic, reservation);
    EXPECT_TRUE(memory.read_u16(dynamic).is_ok());
}

namespace {

std::vector<u8> read_vfs_file(capsule::Vfs& vfs, std::string_view path) {
    auto opened = vfs.open(path, capsule::AccessMode::Read,
                           capsule::ShareMode::Read,
                           capsule::CreationDisposition::OpenExisting);
    if (opened.is_err()) return {};
    auto info = vfs.stat_handle(opened.value());
    std::vector<u8> bytes(info.is_ok() ? info.value().size : 0);
    auto got = vfs.read(opened.value(), std::span<u8>(bytes));
    (void)vfs.close(opened.value());
    if (got.is_err()) return {};
    bytes.resize(got.value());
    return bytes;
}

u16 le16(const std::vector<u8>& b, usize at) {
    return static_cast<u16>(b.at(at) | (b.at(at + 1) << 8));
}

u32 le32(const std::vector<u8>& b, usize at) {
    return static_cast<u32>(le16(b, at)) |
           (static_cast<u32>(le16(b, at + 2)) << 16);
}

usize data_directory(const std::vector<u8>& file, u32 index) {
    const u32 nt = le32(file, 0x3C);
    const bool x64 = le16(file, nt + 24) == 0x020B;
    return nt + 24 + (x64 ? 0x70u : 0x60u) + index * 8u;
}

// Every section's raw data is at its RVA and inside the file: the image is
// also a valid file layout, so a parser of the file finds what the loader
// mapped.
bool sections_are_file_backed(const std::vector<u8>& file) {
    const u32 nt = le32(file, 0x3C);
    const u16 count = le16(file, nt + 6);
    const usize table = nt + 24 + le16(file, nt + 20);
    for (u16 i = 0; i < count; ++i) {
        const usize header = table + i * 40u;
        const u32 rva = le32(file, header + 12);
        const u32 raw_size = le32(file, header + 16);
        const u32 raw = le32(file, header + 20);
        if (raw != rva || raw + raw_size > file.size()) return false;
    }
    return count != 0;
}

// The RT_VERSION resource's bytes: type 16, its first name, first language.
std::vector<u8> version_resource_of(const std::vector<u8>& file) {
    const u32 rsrc = le32(file, data_directory(file, 2));
    if (rsrc == 0) return {};
    u32 node = 0;
    for (int level = 0; level < 3; ++level) {
        const usize at = rsrc + node;
        const u32 entries = static_cast<u32>(le16(file, at + 12)) +
                            le16(file, at + 14);
        const u32 named = le16(file, at + 12);
        std::optional<u32> next;
        for (u32 i = 0; i < entries && !next; ++i) {
            const u32 id = le32(file, at + 16 + i * 8);
            if (level == 0 && (i < named || id != 16)) continue;
            next = le32(file, at + 16 + i * 8 + 4);
        }
        if (!next) return {};
        const bool subdirectory = (*next & 0x80000000u) != 0;
        if (subdirectory != (level < 2)) return {};
        node = *next & 0x7FFFFFFFu;
    }
    const u32 data_rva = le32(file, rsrc + node);
    const u32 size = le32(file, rsrc + node + 4);
    if (data_rva + size > file.size()) return {};
    return std::vector<u8>(file.begin() + data_rva,
                           file.begin() + data_rva + size);
}

u32 export_rva(const std::vector<u8>& file, std::string_view wanted) {
    const u32 dir = le32(file, data_directory(file, 0));
    if (dir == 0) return 0;
    const u32 names = le32(file, dir + 24);
    for (u32 i = 0; i < names; ++i) {
        const u32 name_rva = le32(file, le32(file, dir + 32) + i * 4);
        std::string name;
        for (u32 j = name_rva; file.at(j) != 0; ++j) {
            name.push_back(static_cast<char>(file[j]));
        }
        if (name != wanted) continue;
        const u16 index = le16(file, le32(file, dir + 36) + i * 2);
        return le32(file, le32(file, dir + 28) + index * 4u);
    }
    return 0;
}

struct BuiltInDllFiles {
    std::filesystem::path root;
    GuestMemory memory;
    capsule::Vfs vfs;
    ThunkRegistry registry;
    ModuleManager modules;

    explicit BuiltInDllFiles(bool is_64bit)
        : registry(is_64bit ? 0x00007FFB'00000000ULL : 0x70000000),
          modules(registry) {
        char root_template[] = "/tmp/vitreo_builtin_dll_files_XXXXXX";
        root = ::mkdtemp(root_template);
        std::filesystem::create_directories(root / "Windows" / "System32");
        std::filesystem::create_directories(root / "Windows" / "SysWOW64");
        (void)vfs.mount_drive(
            'C', std::make_unique<capsule::HostFileSystem>(root.string()));
        modules.attach_dynamic_loader(memory, vfs, is_64bit);
        // As runtime_context: a 32-bit process sees System32 through WOW64
        // file-system redirection.
        vfs.set_wow64_view(!is_64bit);
        // As RuntimeContext wires it.
        vfs.set_generated_file_lookup(
            [this](std::string_view path, std::string& leaf) {
                return modules.builtin_dll_file(path, &leaf);
            },
            [this](std::string_view directory) {
                return modules.builtin_dll_files_in(directory);
            });
        DllExports dsound;
        dsound.entries.push_back(
            ExportEntry{"DirectSoundCreate", 1, [](Marshaler&) {}, 12});
        (void)registry.register_dll("dsound.dll", std::move(dsound));
        DllExports ntdll;
        ntdll.entries.push_back(ExportEntry{
            "NtQueryInformationProcess", 2, [](Marshaler&) {}, 20});
        (void)registry.register_dll("ntdll.dll", std::move(ntdll));
    }
    ~BuiltInDllFiles() {
        vfs.set_generated_file_source(nullptr, nullptr);
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
};

}  // namespace

// GetModuleFileNameW names C:\Windows\System32 for a built-in DLL, and on
// Windows that path is the module's file: a PE of the loaded machine and
// SizeOfImage, with its version resource (builtin_dll_file_probe). Before
// the module loads, the file already exists; once it loads, the file's
// bytes are the image in memory.
TEST(ModuleManagerSyntheticImageTest,
     BuiltInDllFileIsTheModuleImageWithItsVersionResource) {
    for (const bool is_64bit : {true, false}) {
        SCOPED_TRACE(is_64bit ? "x64" : "x86");
        BuiltInDllFiles env(is_64bit);
        const auto expected_version =
            make_synthetic_system_version_resource("dsound.dll");
        ASSERT_FALSE(expected_version.empty());

        const auto before =
            read_vfs_file(env.vfs, "C:\\Windows\\System32\\dsound.dll");
        ASSERT_EQ(before.size(), SYNTHETIC_MODULE_SLOT_SIZE);
        EXPECT_EQ(le16(before, 0), 0x5A4Du);
        const u32 nt = le32(before, 0x3C);
        EXPECT_EQ(le32(before, nt), 0x00004550u);
        EXPECT_EQ(le16(before, nt + 4), is_64bit ? 0x8664u : 0x014Cu);
        EXPECT_EQ(le32(before, nt + 24 + 0x38), SYNTHETIC_MODULE_SLOT_SIZE);
        EXPECT_TRUE(sections_are_file_backed(before));
        EXPECT_EQ(version_resource_of(before), expected_version);
        EXPECT_NE(export_rva(before, "DirectSoundCreate"), 0u);

        // SysWOW64 holds the x86 file in either process.
        const auto wow =
            read_vfs_file(env.vfs, "c:/windows/SYSWOW64/DSound.dll");
        ASSERT_EQ(wow.size(), SYNTHETIC_MODULE_SLOT_SIZE);
        EXPECT_EQ(le16(wow, le32(wow, 0x3C) + 4), 0x014Cu);
        EXPECT_EQ(version_resource_of(wow), expected_version);

        auto listed = env.vfs.list_dir("C:\\Windows\\System32");
        ASSERT_TRUE(listed.is_ok());
        const auto entry = std::find_if(
            listed.value().begin(), listed.value().end(),
            [](const capsule::DirectoryEntry& e) {
                return e.name == "dsound.dll";
            });
        ASSERT_NE(entry, listed.value().end());
        EXPECT_EQ(entry->info.size, SYNTHETIC_MODULE_SLOT_SIZE);
        EXPECT_EQ(entry->info.attributes, capsule::FileAttributes::Archive);

        EXPECT_EQ(
            read_vfs_file(env.vfs, "C:\\Windows\\System32\\absent.dll").size(),
            0u);
        EXPECT_EQ(read_vfs_file(env.vfs,
                                "C:\\Windows\\System32\\sub\\dsound.dll")
                      .size(),
                  0u);

        // Loading it loads the built-in module, by name or by that path.
        const GuestAddr base = env.modules.load_library("dsound.dll");
        ASSERT_NE(base, 0u);
        EXPECT_EQ(env.modules.load_library("C:\\Windows\\System32\\dsound.dll"),
                  base);
        const auto after =
            read_vfs_file(env.vfs, "C:\\Windows\\System32\\dsound.dll");
        ASSERT_EQ(after.size(), SYNTHETIC_MODULE_SLOT_SIZE);
        std::vector<u8> mapped(SYNTHETIC_MODULE_SLOT_SIZE);
        ASSERT_TRUE(env.memory.read_bytes(base, mapped.data(), mapped.size())
                        .is_ok());
        EXPECT_EQ(after, mapped);
    }
}

// The ntdll service veneers dispatch through aliases registered at the
// image's base. Building a FILE's bytes -- for a module not loaded, or the
// other bitness's -- must not plant those aliases where nothing is mapped.
TEST(ModuleManagerSyntheticImageTest, BuiltInDllFileBuildsRegisterNoDispatchAliases) {
    for (const bool is_64bit : {true, false}) {
        SCOPED_TRACE(is_64bit ? "x64" : "x86");
        BuiltInDllFiles env(is_64bit);
        for (const char* path : {"C:\\Windows\\System32\\ntdll.dll",
                                 "C:\\Windows\\SysWOW64\\ntdll.dll"}) {
            SCOPED_TRACE(path);
            const auto file = read_vfs_file(env.vfs, path);
            ASSERT_EQ(file.size(), SYNTHETIC_NTDLL_IMAGE_SIZE);
            const u32 nt = le32(file, 0x3C);
            const bool x64 = le16(file, nt + 24) == 0x020B;
            const GuestAddr image_base =
                x64 ? (static_cast<GuestAddr>(le32(file, nt + 24 + 0x1C)) << 32 |
                       le32(file, nt + 24 + 0x18))
                    : le32(file, nt + 24 + 0x1C);
            const u32 stub = export_rva(file, "NtQueryInformationProcess");
            ASSERT_NE(stub, 0u);
            for (const u32 offset : {7u, 18u, 21u}) {
                EXPECT_EQ(env.registry.alias_dispatch_gateway(
                              image_base + stub + offset),
                          0u)
                    << "offset " << offset;
            }
        }
    }
}

TEST_P(DllNotificationDispatchTest,
       NameOnlyNativeServiceIdsResolveToTheirHandlers) {
    const bool is_64bit = GetParam();
    GuestMemory memory;
    capsule::Vfs vfs;
    ThunkRegistry registry(
        is_64bit ? 0x00007FFB00000000ull : 0x70000000ull);
    ModuleManager modules(registry);
    modules.attach_dynamic_loader(memory, vfs, is_64bit);
    DllExports exports;
    exports.entries.push_back(
        ExportEntry{"NtQueryObject", 0, [](Marshaler&) {}, 20});
    exports.entries.push_back(
        ExportEntry{"NtClose", 0, [](Marshaler&) {}, 4});
    exports.entries.push_back(
        ExportEntry{"NtQueryInformationProcess", 2, [](Marshaler&) {}, 20});
    ASSERT_TRUE(registry.register_dll("ntdll.dll", std::move(exports)).is_ok());
    const GuestAddr base = modules.load_library("ntdll.dll");
    ASSERT_NE(base, 0u);

    for (int pass = 0; pass < 2; ++pass) {
        modules.materialize_synthetic_modules();
        for (const char* name :
             {"NtQueryObject", "NtClose", "NtQueryInformationProcess"}) {
            const GuestAddr entry = modules.get_proc_address(base, name);
            ASSERT_NE(entry, 0u);
            const u32 service = memory.read_u32(
                entry + (is_64bit ? 4 : 1)).value();
            ASSERT_LE(service, 0xFFFFu);
            const GuestAddr dispatch = registry.native_service_thunk(service);
            ASSERT_NE(dispatch, 0u) << name << " service=" << service;
            EXPECT_EQ(dispatch,
                      registry.get_thunk_address("ntdll.dll", name).value());
            EXPECT_TRUE(registry.resolve_handler(dispatch).is_ok());
        }
    }
}

// ntdll_service_layout_probe: every service is exported as NtXxx and ZwXxx at
// one stub; the stubs are contiguous at 32 bytes (x64) / 16 bytes (WoW64) in
// ascending number order; the number is the stub's rank; and the Nt* exports
// with no Zw* twin are not services. A guest that sorts the Zw* exports by
// address therefore derives the number the stub dispatches.
TEST(ModuleManagerSyntheticImageTest, NtdllServicesPreserveNativeIdsAndWow64StubOrder) {
    for (const bool is_64bit : {true, false}) {
        SCOPED_TRACE(is_64bit ? "x64" : "x86");
        GuestMemory memory;
        capsule::Vfs vfs;
        ThunkRegistry registry(
            is_64bit ? 0x00007FFB00000000ull : 0x70000000ull);
        ModuleManager modules(registry);
        modules.attach_dynamic_loader(memory, vfs, is_64bit);
        DllExports exports;
        for (const char* name :
             {"NtQueryObject", "NtClose", "ZwOpenKey", "NtCreateFile", "NtGetTickCount",
              "NtdllDefWindowProc_A", "RtlGetVersion"}) {
            exports.entries.push_back(
                ExportEntry{name, 0, [](Marshaler&) {}, 8});
        }
        add_ntdll_service_twins(exports);
        ASSERT_TRUE(
            registry.register_dll("ntdll.dll", std::move(exports)).is_ok());
        const GuestAddr base = modules.load_library("ntdll.dll");
        ASSERT_NE(base, 0u);
        modules.materialize_synthetic_modules();

        const u32 stride = is_64bit ? 32u : 16u;
        const u32 number_at = is_64bit ? 4u : 1u;
        const GuestAddr first = modules.get_proc_address(base, "ZwClose");
        const GuestAddr first_stub = is_64bit ? first - 0x0f * stride : first;
        ASSERT_NE(first, 0u);
        const char* services[] = {"Close", "CreateFile", "OpenKey", "QueryObject"};
        const u32 native_ids[] = {0x0f, 0x55, 0x12, 0x10};
        for (u32 n = 0; n < std::size(services); ++n) {
            const u32 service = is_64bit ? native_ids[n] : n;
            const std::string nt = std::string("Nt") + services[n];
            const std::string zw = std::string("Zw") + services[n];
            SCOPED_TRACE(nt);
            const GuestAddr stub = modules.get_proc_address(base, zw.c_str());
            EXPECT_EQ(modules.get_proc_address(base, nt.c_str()), stub);
            EXPECT_EQ(stub, first_stub + service * stride);
            EXPECT_EQ(memory.read_u32(stub + number_at).value(), service);
            EXPECT_EQ(registry.native_service_thunk(service),
                      registry.get_thunk_address("ntdll.dll", nt).value());
        }
        // Past the table, a number names no service.
        EXPECT_EQ(registry.native_service_thunk(is_64bit ? 0x54u : 4u), 0u);

        for (const char* name :
             {"NtGetTickCount", "NtdllDefWindowProc_A", "RtlGetVersion"}) {
            SCOPED_TRACE(name);
            const GuestAddr entry = modules.get_proc_address(base, name);
            ASSERT_NE(entry, 0u);
            EXPECT_TRUE(entry < first_stub || entry >= first_stub + (is_64bit ? 0x56u : 4u) * stride);
        }
        EXPECT_EQ(modules.get_proc_address(base, "ZwGetTickCount"), 0u);
    }
}

// win32u.dll's services (tools/oracle_probe/win32u_service_layout_probe
// .expected): every stub export has its own stub, the stubs are contiguous
// at ntdll's stride, the numbers are 0x1000 + rank in address order (table
// index 1), and the other exports are outside the stub range. A number
// enters its service through the win32k table, and ntdll's table is intact.
TEST(ModuleManagerSyntheticImageTest, Win32uServicesAreNumberedFromTheWin32kTable) {
    for (const bool is_64bit : {true, false}) {
        SCOPED_TRACE(is_64bit ? "x64" : "x86");
        GuestMemory memory;
        capsule::Vfs vfs;
        ThunkRegistry registry(
            is_64bit ? 0x00007FFB00000000ull : 0x70000000ull);
        ModuleManager modules(registry);
        modules.attach_dynamic_loader(memory, vfs, is_64bit);
        DllExports ntdll;
        ntdll.entries.push_back(ExportEntry{"NtClose", 0, [](Marshaler&) {}, 4});
        ASSERT_TRUE(registry.register_dll("ntdll.dll", std::move(ntdll)).is_ok());
        ASSERT_TRUE(registry
                        .register_dll("win32u.dll", create_win32u_thunks(is_64bit))
                        .is_ok());
        ASSERT_NE(modules.load_library("ntdll.dll"), 0u);
        const GuestAddr base = modules.load_library("win32u.dll");
        ASSERT_NE(base, 0u);
        modules.materialize_synthetic_modules();

        std::vector<std::string_view> services;
        for (const Win32uExport& entry : win32u_exports()) {
            if (entry.kind(is_64bit) == Win32uExportKind::Stub) {
                services.push_back(entry.name);
            }
        }
        // The probe's stub counts.
        ASSERT_EQ(services.size(), is_64bit ? 1498u : 1496u);

        const u32 stride = is_64bit ? 32u : 16u;
        const u32 number_at = is_64bit ? 4u : 1u;
        const GuestAddr first =
            modules.get_proc_address(base, std::string(services[0]).c_str());
        ASSERT_NE(first, 0u);
        for (u32 n = 0; n < services.size(); ++n) {
            const std::string name(services[n]);
            SCOPED_TRACE(name);
            const GuestAddr stub = modules.get_proc_address(base, name.c_str());
            ASSERT_EQ(stub, first + n * stride);
            ASSERT_EQ(memory.read_u32(stub + number_at).value(), 0x1000u + n);
            ASSERT_EQ(registry.native_service_thunk(0x1000u + n),
                      registry.get_thunk_address("win32u.dll", name).value());
            if (is_64bit) {
                // mov r10, rcx; mov eax, n; test byte [7FFE0308], 1; jne +3;
                // syscall; ret; int 2Eh; ret; 8-byte nop.
                static constexpr u8 kTail[] = {
                    0xF6, 0x04, 0x25, 0x08, 0x03, 0xFE, 0x7F, 0x01,
                    0x75, 0x03, 0x0F, 0x05, 0xC3, 0xCD, 0x2E, 0xC3,
                    0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
                ASSERT_EQ(memory.read_u32(stub).value() & 0xFFFFFFu, 0xD18B4Cu);
                ASSERT_EQ(memory.read_u8(stub + 3).value(), 0xB8u);
                for (u32 i = 0; i < sizeof kTail; ++i) {
                    ASSERT_EQ(memory.read_u8(stub + 8 + i).value(), kTail[i]);
                }
            }
        }
        const u32 count = static_cast<u32>(services.size());
        // Past either table (syscall_return_registers_probe: 0x1FFF, 0x3FFF
        // and 0xFFFFFFFF are all index 0xFFF of the win32k table).
        EXPECT_EQ(registry.native_service_thunk(0x1000u + count), 0u);
        EXPECT_EQ(registry.native_service_thunk(0x1FFFu), 0u);
        EXPECT_EQ(registry.native_service_thunk(0x3FFFu), 0u);
        EXPECT_EQ(registry.native_service_thunk(0xFFFFFFFFu), 0u);
        const GuestAddr nt_close =
            registry.get_thunk_address("ntdll.dll", "NtClose").value();
        const u32 close_service = is_64bit ? 0x0fu : 0u;
        EXPECT_EQ(registry.native_service_thunk(close_service), nt_close);
        EXPECT_EQ(registry.native_service_thunk(1), 0u);
        // Only bit 12 selects the table; the bits above it are ignored.
        EXPECT_EQ(registry.native_service_thunk(0x2000u + close_service), nt_close);
        EXPECT_EQ(registry.native_service_thunk(0x4000u + close_service), nt_close);
        EXPECT_EQ(registry.native_service_thunk(0x10000u + close_service), nt_close);
        EXPECT_EQ(registry.native_service_thunk(0x3000u),
                  registry.native_service_thunk(0x1000u));

        // An ordinary function export is published outside the stub range
        // where its argument bytes are known, and a data export is not.
        const GuestAddr code = modules.get_proc_address(
            base, is_64bit ? "NtUserCallNoParam" : "_ABI_Get_ForegroundWindow@4");
        ASSERT_NE(code, 0u);
        EXPECT_TRUE(code < first || code >= first + count * stride);
        EXPECT_EQ(modules.get_proc_address(base, "Wow64Transition"), 0u);
        EXPECT_EQ(modules.get_proc_address(base, "gDispatchTableValues"), 0u);
    }
}

// Calling an unimplemented win32u export fails in its family's failure
// value: NTSTATUS families report STATUS_NOT_IMPLEMENTED, USER and GDI 0.
TEST(Win32uExportsTest, UnimplementedExportsFailInTheirFamilysValue) {
    EXPECT_EQ(win32u_unimplemented_result("NtUserGetForegroundWindow"), 0u);
    EXPECT_EQ(win32u_unimplemented_result("NtGdiCreateSolidBrush"), 0u);
    EXPECT_EQ(win32u_unimplemented_result("NtGdiDdDDICreateDevice"), 0xC0000002u);
    EXPECT_EQ(win32u_unimplemented_result("NtDCompositionBeginFrame"), 0xC0000002u);
    // The generated list is sorted by name (is_win32u_system_service).
    const auto exports = win32u_exports();
    for (usize i = 1; i < exports.size(); ++i) {
        ASSERT_LT(exports[i - 1].name, exports[i].name);
    }
    EXPECT_TRUE(is_win32u_system_service("NtUserGetThreadState", true));
    EXPECT_FALSE(is_win32u_system_service("NtUserCallNoParam", true));
    EXPECT_FALSE(is_win32u_system_service("NtClose", true));
}

// The twin is the export ThunkRegistry keeps for the name (the last entry of
// a repeated one), under the other name, name-only.
TEST(NtdllSystemServicesTest, TwinsCopyTheKeptEntryOfEachService) {
    int called = 0;
    DllExports exports;
    exports.entries.push_back(
        ExportEntry{"NtOpenKey", 5, [&](Marshaler&) { called = 1; }, 12});
    exports.entries.push_back(
        ExportEntry{"NtOpenKey", 6, [&](Marshaler&) { called = 2; }, 12});
    exports.entries.push_back(
        ExportEntry{"ZwClose", 7, [&](Marshaler&) { called = 3; }, 4});
    exports.entries.push_back(ExportEntry{"NtQueryObject", 8, {}, 20});
    exports.entries.push_back(ExportEntry{"ZwQueryObject", 9, {}, 20});
    exports.entries.push_back(ExportEntry{"NtGetTickCount", 10, {}, 0});
    exports.entries.push_back(ExportEntry{"NtCurrentTeb", 11, {}, 0});
    exports.entries.push_back(ExportEntry{"NtdllDialogWndProc_W", 12, {}, 16});
    ExportEntry hidden{"NtHiddenService", 13, {}, 0};
    hidden.internal = true;
    exports.entries.push_back(std::move(hidden));

    add_ntdll_service_twins(exports);

    ASSERT_EQ(exports.entries.size(), 11u);
    const ExportEntry& zw_open_key = exports.entries[9];
    const ExportEntry& nt_close = exports.entries[10];
    EXPECT_EQ(zw_open_key.name, "ZwOpenKey");
    EXPECT_EQ(zw_open_key.ordinal, 0u);
    EXPECT_EQ(zw_open_key.stdcall_bytes, 12u);
    EXPECT_EQ(nt_close.name, "NtClose");
    EXPECT_EQ(nt_close.ordinal, 0u);
    EXPECT_EQ(nt_close.stdcall_bytes, 4u);
    GuestMemory memory;
    Marshaler m(memory);
    zw_open_key.handler(m);
    EXPECT_EQ(called, 2);
    nt_close.handler(m);
    EXPECT_EQ(called, 3);

    EXPECT_TRUE(is_ntdll_system_service("ZwAnything"));
    EXPECT_TRUE(is_ntdll_system_service("NtClose"));
    EXPECT_FALSE(is_ntdll_system_service("NtGetTickCount"));
    EXPECT_FALSE(is_ntdll_system_service("NtCurrentTeb"));
    EXPECT_FALSE(is_ntdll_system_service("NtdllDefWindowProc_A"));
    EXPECT_FALSE(is_ntdll_system_service("RtlGetVersion"));
    EXPECT_FALSE(is_ntdll_system_service("Nt"));
}

// Windows 11 (tools/oracle_probe/module_image_probe): kernel32's forwarding
// exports jump into kernelbase, and no executable MEM_PRIVATE memory exists.
// x64 kernelbase sits directly below the thunk slab and its image claims the
// host-code block above it, so every veneer target has a module owner.
TEST(ModuleManagerSyntheticImageTest, X64KernelBaseOwnsTheHostCodeBlockAboveIt) {
    constexpr GuestAddr kThunks = 0x70000000;
    constexpr GuestAddr kKernelBase = kThunks - kX64KernelbaseImageSize;
    GuestMemory memory;
    memory.set_maximum_user_address(0x00007FFF'FFFEFFFFULL);
    capsule::Vfs vfs;
    ThunkRegistry registry(kThunks);
    DllExports kb;
    kb.entries.push_back(ExportEntry{"KbProbe", 1, [](Marshaler&) {}});
    ASSERT_TRUE(registry.register_dll("kernelbase.dll", std::move(kb)).is_ok());
    DllExports k32;
    k32.entries.push_back(ExportEntry{"K32Probe", 1, [](Marshaler&) {}});
    ASSERT_TRUE(registry.register_dll("kernel32.dll", std::move(k32)).is_ok());

    ModuleManager modules(registry);
    modules.attach_dynamic_loader(memory, vfs, /*is_64bit=*/true);
    modules.register_module("kernelbase.dll", kKernelBase,
                            "C:\\Windows\\System32\\kernelbase.dll");
    modules.register_module("kernel32.dll", modules.synthetic_module_arena(),
                            "C:\\Windows\\System32\\kernel32.dll");
    modules.materialize_synthetic_modules();
    // map_thunk_region's mapping, which kernelbase's image must not take.
    ASSERT_TRUE(memory.map_region(kThunks, ThunkRegistry::kRegionReservedSize,
                                  MemoryProtection::ReadExecute).is_ok());

    // Headers: SizeOfImage covers the block; the last section is `fothk`,
    // executable, at the slab.
    const u32 nt = memory.read_u32(kKernelBase + 0x3C).value();
    const GuestAddr optional = kKernelBase + nt + 24;
    EXPECT_EQ(memory.read_u32(optional + 0x38).value(),
              kX64KernelbaseImageSize + kX64HostCodeSpan);
    const u16 sections = memory.read_u16(kKernelBase + nt + 6).value();
    const u16 optional_size = memory.read_u16(kKernelBase + nt + 20).value();
    const GuestAddr last = optional + optional_size + 40u * (sections - 1u);
    char name[9] = {};
    for (int i = 0; i < 8; ++i) name[i] = static_cast<char>(memory.read_u8(last + i).value());
    EXPECT_STREQ(name, "fothk");
    EXPECT_EQ(memory.read_u32(last + 0x0C).value(), kX64KernelbaseImageSize);
    EXPECT_EQ(memory.read_u32(last + 0x08).value(), kX64HostCodeSpan);
    EXPECT_NE(memory.read_u32(last + 0x24).value() & 0x20000000u, 0u);  // execute

    // kernel32!K32Probe is a jump veneer in kernel32 whose target is a thunk
    // in the slab, and that target's owner is kernelbase.
    for (const char* dll : {"kernel32.dll", "kernelbase.dll"}) {
        SCOPED_TRACE(dll);
        const GuestAddr base = modules.get_module_handle(dll);
        const GuestAddr entry = modules.get_proc_address(
            base, std::string_view(dll) == "kernel32.dll" ? "K32Probe" : "KbProbe");
        ASSERT_NE(entry, 0u);
        const auto owner = modules.module_for_address(entry);
        ASSERT_NE(owner.info, nullptr);
        EXPECT_EQ(owner.info->base_address, base);
        ASSERT_EQ(memory.read_u8(entry).value(), 0x48u);
        ASSERT_EQ(memory.read_u8(entry + 1).value(), 0xFFu);
        ASSERT_EQ(memory.read_u8(entry + 2).value(), 0x25u);
        const i32 rel = static_cast<i32>(memory.read_u32(entry + 3).value());
        const GuestAddr target = memory.read_u64(entry + 7 + rel).value();
        EXPECT_GE(target, kThunks);
        EXPECT_LT(target, kThunks + ThunkRegistry::kRegionReservedSize);
        const auto target_owner = modules.module_for_address(target);
        ASSERT_NE(target_owner.info, nullptr);
        EXPECT_EQ(target_owner.info->base_address, kKernelBase);
    }
    // The accelerator arena and the CFG stub page are kernelbase's too; the
    // first byte past the block is no module's.
    for (GuestAddr a : {kThunks + kX64AccelOffset, kThunks + kX64GuardCfStubOffset,
                        kThunks + kX64HostCodeSpan - 1}) {
        const auto at = modules.module_for_address(a);
        ASSERT_NE(at.info, nullptr) << std::hex << a;
        EXPECT_EQ(at.info->base_address, kKernelBase);
    }
    const auto past = modules.module_for_address(kThunks + kX64HostCodeSpan);
    EXPECT_TRUE(past.info == nullptr || past.info->base_address != kKernelBase);

    // The directory listing reports the file's real size.
    bool listed = false;
    for (const auto& [file, size] : modules.builtin_dll_files_in("C:\\Windows\\System32")) {
        if (file == "kernelbase.dll") {
            listed = true;
            EXPECT_EQ(size, kX64KernelbaseImageSize + kX64HostCodeSpan);
        }
    }
    EXPECT_TRUE(listed);
}

// A host DLL loaded after startup resolves its exports through its own image
// (module_image_probe on Windows 11: iphlpapi!GetAdaptersInfo, bcrypt,
// crypt32, wintrust, version and winhttp exports are in their DLL's image).
TEST(ModuleManagerSyntheticImageTest, LateLoadedHostDllExportsAreInItsImage) {
    for (bool is_64bit : {false, true}) {
        SCOPED_TRACE(is_64bit);
        GuestMemory memory;
        if (is_64bit) memory.set_maximum_user_address(0x00007FFF'FFFEFFFFULL);
        capsule::Vfs vfs;
        ThunkRegistry registry(0x70000000);
        DllExports exports;
        exports.entries.push_back(ExportEntry{"GetAdaptersInfo", 1, [](Marshaler&) {}});
        ASSERT_TRUE(registry.register_dll("iphlpapi.dll", std::move(exports)).is_ok());
        ModuleManager modules(registry);
        modules.attach_dynamic_loader(memory, vfs, is_64bit);

        const GuestAddr base = modules.ensure_static_import_module("iphlpapi.dll");
        ASSERT_NE(base, 0u);
        const GuestAddr entry = modules.get_proc_address(base, "GetAdaptersInfo");
        ASSERT_NE(entry, 0u);
        const auto owner = modules.module_for_address(entry);
        ASSERT_NE(owner.info, nullptr);
        EXPECT_EQ(owner.info->base_address, base);
        EXPECT_FALSE(registry.is_in_thunk_region(entry));
        // The export's first bytes are the image's veneer: a forwarding jump
        // on x64, the hot-patch prologue on x86.
        EXPECT_EQ(memory.read_u8(entry).value(), is_64bit ? 0x48u : 0x8Bu);
        EXPECT_EQ(memory.read_u8(entry + 1).value(), 0xFFu);
    }
}
