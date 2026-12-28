// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_security_object_security.cpp
/// @brief Unit tests for advapi32 kernel-object security and
///        Get/SetSecurityInfo (WIN32-062).

#include "security_stubs_fixture.hpp"

#include "capsule/registry/registry.hpp"
#include "winapi/advapi32/registry/registry.hpp"
#include "winapi/common/elevation.hpp"

TEST_F(SecurityStubsTest, SetSecurityInfoAcceptsRegistryKeyDacl) {
    auto exports = create_advapi32_security_thunks(*m_stubs);
    auto* set_entry = find_export(exports, "SetSecurityInfo");
    auto* get_entry = find_export(exports, "GetSecurityInfo");
    ASSERT_NE(set_entry, nullptr);
    ASSERT_NE(get_entry, nullptr);

    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(0x10000, 0x4000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(0x80000, 0x1000, MemoryProtection::ReadWrite).is_ok());
    // Sid / LocalAlloc scratch used by GetSecurityInfo
    ASSERT_TRUE(memory.map_region(0x5D000000, 0x10000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.set_sp(0x80000 + 0x800);
    Marshaler marshaler{memory};
    marshaler.attach_cpu(cpu);

    // Minimal ACL (revision 2, size 8, 0 ACEs)
    constexpr GuestAddr kAcl = 0x10000;
    ASSERT_TRUE(memory.write_u8(kAcl + 0, 2).is_ok());
    ASSERT_TRUE(memory.write_u8(kAcl + 1, 0).is_ok());
    ASSERT_TRUE(memory.write_u16(kAcl + 2, 8).is_ok());
    ASSERT_TRUE(memory.write_u16(kAcl + 4, 0).is_ok());
    ASSERT_TRUE(memory.write_u16(kAcl + 6, 0).is_ok());

    auto push = [&](u32 index, u32 value) {
        (void)memory.write_u32(static_cast<u32>(cpu.gpr.rsp + 4 + index * 4),
                               value);
    };
    constexpr u32 SE_REGISTRY_KEY = 4;
    constexpr u32 DACL_SECURITY_INFORMATION = 0x4;
    // A real key handle: Windows fails a handle that names no object with
    // ERROR_INVALID_HANDLE (advapi_sdapi_probe ssi_badhandle).
    int key_object = 0;
    const Handle kHandle = m_handles->allocate(HandleType::Registry, &key_object);
    push(0, kHandle);
    push(1, SE_REGISTRY_KEY);
    push(2, DACL_SECURITY_INFORMATION);
    push(3, 0);
    push(4, 0);
    push(5, static_cast<u32>(kAcl));
    push(6, 0);
    set_entry->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 0u); // ERROR_SUCCESS

    constexpr GuestAddr kOut = 0x11000;
    ASSERT_TRUE(memory.write_u32(kOut + 0, 0).is_ok());  // owner*
    ASSERT_TRUE(memory.write_u32(kOut + 4, 0).is_ok());  // group*
    ASSERT_TRUE(memory.write_u32(kOut + 8, 0).is_ok());  // dacl*
    ASSERT_TRUE(memory.write_u32(kOut + 12, 0).is_ok()); // sacl*
    ASSERT_TRUE(memory.write_u32(kOut + 16, 0).is_ok()); // sd*
    push(0, kHandle);
    push(1, SE_REGISTRY_KEY);
    push(2, DACL_SECURITY_INFORMATION);
    push(3, static_cast<u32>(kOut + 0));
    push(4, static_cast<u32>(kOut + 4));
    push(5, static_cast<u32>(kOut + 8));
    push(6, static_cast<u32>(kOut + 12));
    push(7, static_cast<u32>(kOut + 16));
    get_entry->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 0u);
    const u32 dacl_ptr = memory.read_u32(kOut + 8).value_or(0);
    ASSERT_NE(dacl_ptr, 0u);
    EXPECT_EQ(memory.read_u8(dacl_ptr).value_or(0), 2u); // ACL revision
    // An empty DACL stays empty (deny all), as on Windows (probe
    // gsi_after_empty "D:P" after setting an empty protected DACL).
    EXPECT_EQ(memory.read_u16(dacl_ptr + 4).value_or(0xFFFF), 0u); // AceCount
    EXPECT_EQ(memory.read_u16(dacl_ptr + 2).value_or(0), 8u);
}

TEST_F(SecurityStubsTest, SetSecurityInfoAcceptsWindowObjectMandatoryLabel) {
    // A browser engine's sandbox sets the integrity level of its alternate desktop with
    // SetSecurityInfo(SE_WINDOW_OBJECT, LABEL_SECURITY_INFORMATION).
    auto exports = create_advapi32_security_thunks(*m_stubs);
    auto* set_entry = find_export(exports, "SetSecurityInfo");
    ASSERT_NE(set_entry, nullptr);

    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(0x10000, 0x4000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(0x80000, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.set_sp(0x80000 + 0x800);
    Marshaler marshaler{memory};
    marshaler.attach_cpu(cpu);

    // Minimal SACL with one SYSTEM_MANDATORY_LABEL_ACE for Low (S-1-16-4096).
    // ACE: type=0x11 size=20 mask=1 SID=S-1-16-0x1000
    constexpr GuestAddr kSacl = 0x10000;
    constexpr u16 kAceSize = 20;
    constexpr u16 kAclSize = 8 + kAceSize;
    ASSERT_TRUE(memory.write_u8(kSacl + 0, 2).is_ok()); // ACL_REVISION
    ASSERT_TRUE(memory.write_u8(kSacl + 1, 0).is_ok());
    ASSERT_TRUE(memory.write_u16(kSacl + 2, kAclSize).is_ok());
    ASSERT_TRUE(memory.write_u16(kSacl + 4, 1).is_ok()); // AceCount
    ASSERT_TRUE(memory.write_u16(kSacl + 6, 0).is_ok());
    const GuestAddr ace = kSacl + 8;
    ASSERT_TRUE(memory.write_u8(ace + 0, 0x11).is_ok()); // SYSTEM_MANDATORY_LABEL_ACE
    ASSERT_TRUE(memory.write_u8(ace + 1, 0).is_ok());
    ASSERT_TRUE(memory.write_u16(ace + 2, kAceSize).is_ok());
    ASSERT_TRUE(memory.write_u32(ace + 4, 0x1).is_ok()); // NO_WRITE_UP
    ASSERT_TRUE(memory.write_u8(ace + 8, 1).is_ok());    // SID revision
    ASSERT_TRUE(memory.write_u8(ace + 9, 1).is_ok());    // SubAuthCount
    ASSERT_TRUE(memory.write_u8(ace + 15, 16).is_ok());  // Mandatory Label authority
    ASSERT_TRUE(memory.write_u32(ace + 16, 0x1000).is_ok()); // Low RID

    auto push = [&](u32 index, u32 value) {
        (void)memory.write_u32(static_cast<u32>(cpu.gpr.rsp + 4 + index * 4),
                               value);
    };
    constexpr u32 SE_WINDOW_OBJECT = 7;
    constexpr u32 LABEL_SECURITY_INFORMATION = 0x10;
    constexpr Handle kDesktop = 0xABCD1100; // Vitreo alternate desktop handle style
    push(0, kDesktop);
    push(1, SE_WINDOW_OBJECT);
    push(2, LABEL_SECURITY_INFORMATION);
    push(3, 0);
    push(4, 0);
    push(5, 0);
    push(6, static_cast<u32>(kSacl));
    set_entry->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 0u); // ERROR_SUCCESS
}

TEST_F(SecurityStubsTest, AddMandatoryAceAppendsLabelAce) {
    auto exports = create_advapi32_security_thunks(*m_stubs);
    auto* init_entry = find_export(exports, "InitializeAcl");
    auto* add_entry = find_export(exports, "AddMandatoryAce");
    ASSERT_NE(init_entry, nullptr);
    ASSERT_NE(add_entry, nullptr);

    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(0x10000, 0x4000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(0x80000, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.set_sp(0x80000 + 0x800);
    Marshaler marshaler{memory};
    marshaler.attach_cpu(cpu);

    auto push = [&](u32 index, u32 value) {
        (void)memory.write_u32(static_cast<u32>(cpu.gpr.rsp + 4 + index * 4),
                               value);
    };

    // Room for ACL header + one 20-byte mandatory label ACE.
    constexpr GuestAddr kAcl = 0x10000;
    constexpr u32 kAclCapacity = 8 + 20;
    push(0, static_cast<u32>(kAcl));
    push(1, kAclCapacity);
    push(2, 2); // ACL_REVISION
    init_entry->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 1u);

    // SID S-1-16-4096 (Low)
    constexpr GuestAddr kSid = 0x10100;
    ASSERT_TRUE(memory.write_u8(kSid + 0, 1).is_ok());
    ASSERT_TRUE(memory.write_u8(kSid + 1, 1).is_ok());
    for (u32 i = 2; i < 8; ++i) {
        ASSERT_TRUE(memory.write_u8(kSid + i, 0).is_ok());
    }
    ASSERT_TRUE(memory.write_u8(kSid + 7, 16).is_ok());
    ASSERT_TRUE(memory.write_u32(kSid + 8, 0x1000).is_ok());

    push(0, static_cast<u32>(kAcl));
    push(1, 2); // ACL_REVISION
    push(2, 0); // AceFlags
    push(3, 1); // SYSTEM_MANDATORY_LABEL_NO_WRITE_UP
    push(4, static_cast<u32>(kSid));
    add_entry->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 1u);
    EXPECT_EQ(memory.read_u16(kAcl + 4).value_or(0), 1u); // AceCount
    EXPECT_EQ(memory.read_u8(kAcl + 8).value_or(0), 0x11u); // ACE type
    EXPECT_EQ(memory.read_u32(kAcl + 12).value_or(0), 1u); // policy mask
}

TEST_F(SecurityStubsTest, GetNamedSecurityInfoWSupportsRegistryKeys) {
    auto exports = create_advapi32_security_thunks(*m_stubs);
    auto* get_entry = find_export(exports, "GetNamedSecurityInfoW");
    auto* set_entry = find_export(exports, "SetNamedSecurityInfoW");
    ASSERT_NE(get_entry, nullptr);
    ASSERT_NE(set_entry, nullptr);

    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(0x10000, 0x4000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(0x80000, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(0x5D000000, 0x10000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.set_sp(0x80000 + 0x800);
    Marshaler marshaler{memory};
    marshaler.attach_cpu(cpu);

    constexpr GuestAddr kName = 0x10000;
    const char* path = "MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Battle.net";
    // The key exists, and an installer (elevated) secures it.
    capsule::Registry registry;
    RegistryThunks reg{registry, *m_handles};
    GuestElevationState elevated{true};
    SecurityStubs admin{*m_handles, nullptr, &elevated};
    DllExports key_security;
    add_registry_key_security_exports(key_security, admin, reg);
    ASSERT_TRUE(registry.open_key(capsule::HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Battle.net", true).is_ok());
    exports = create_advapi32_security_thunks(admin);
    get_entry = find_export(exports, "GetNamedSecurityInfoW");
    set_entry = find_export(exports, "SetNamedSecurityInfoW");
    for (usize i = 0; path[i] != 0; ++i) {
        ASSERT_TRUE(memory.write_u16(kName + i * 2, static_cast<u8>(path[i])).is_ok());
    }
    ASSERT_TRUE(memory.write_u16(kName + std::strlen(path) * 2, 0).is_ok());

    constexpr GuestAddr kAcl = 0x10800;
    ASSERT_TRUE(memory.write_u8(kAcl + 0, 2).is_ok());
    ASSERT_TRUE(memory.write_u8(kAcl + 1, 0).is_ok());
    ASSERT_TRUE(memory.write_u16(kAcl + 2, 8).is_ok());
    ASSERT_TRUE(memory.write_u16(kAcl + 4, 0).is_ok());
    ASSERT_TRUE(memory.write_u16(kAcl + 6, 0).is_ok());

    auto push = [&](u32 index, u32 value) {
        (void)memory.write_u32(static_cast<u32>(cpu.gpr.rsp + 4 + index * 4),
                               value);
    };
    constexpr u32 SE_REGISTRY_KEY = 4;
    constexpr u32 DACL_SECURITY_INFORMATION = 0x4;
    constexpr u32 OWNER_SECURITY_INFORMATION = 0x1;

    push(0, static_cast<u32>(kName));
    push(1, SE_REGISTRY_KEY);
    push(2, DACL_SECURITY_INFORMATION);
    push(3, 0);
    push(4, 0);
    push(5, static_cast<u32>(kAcl));
    push(6, 0);
    set_entry->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 0u);

    constexpr GuestAddr kOut = 0x11000;
    ASSERT_TRUE(memory.write_u32(kOut + 0, 0).is_ok());
    ASSERT_TRUE(memory.write_u32(kOut + 8, 0).is_ok());
    ASSERT_TRUE(memory.write_u32(kOut + 16, 0).is_ok());
    push(0, static_cast<u32>(kName));
    push(1, SE_REGISTRY_KEY);
    push(2, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION);
    push(3, static_cast<u32>(kOut + 0));
    push(4, 0);
    push(5, static_cast<u32>(kOut + 8));
    push(6, 0);
    push(7, static_cast<u32>(kOut + 16));
    get_entry->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 0u);
    const u32 sd = memory.read_u32(kOut + 16).value_or(0);
    ASSERT_NE(sd, 0u);
    EXPECT_NE(memory.read_u32(kOut + 0).value_or(0), 0u); // owner
}

TEST_F(SecurityStubsTest, NamedSecurityInfoAcceptsWow64_64RegistryKey) {
    // Learn SE_OBJECT_TYPE: SE_REGISTRY_WOW64_64KEY is a registry object.
    auto exports = create_advapi32_security_thunks(*m_stubs);
    auto* set_entry = find_export(exports, "SetNamedSecurityInfoW");
    auto* get_entry = find_export(exports, "GetNamedSecurityInfoW");
    ASSERT_NE(set_entry, nullptr);
    ASSERT_NE(get_entry, nullptr);

    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(0x10000, 0x4000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(0x80000, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(0x5D000000, 0x10000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.set_sp(0x80000 + 0x800);
    Marshaler marshaler{memory};
    marshaler.attach_cpu(cpu);

    constexpr GuestAddr kName = 0x10000;
    const char* path = "MACHINE\\SOFTWARE\\Valve\\Steam";
    // The key exists, and an installer (elevated) secures it.
    capsule::Registry registry;
    RegistryThunks reg{registry, *m_handles};
    GuestElevationState elevated{true};
    SecurityStubs admin{*m_handles, nullptr, &elevated};
    DllExports key_security;
    add_registry_key_security_exports(key_security, admin, reg);
    ASSERT_TRUE(registry.open_key(capsule::HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", true).is_ok());
    exports = create_advapi32_security_thunks(admin);
    get_entry = find_export(exports, "GetNamedSecurityInfoW");
    set_entry = find_export(exports, "SetNamedSecurityInfoW");
    for (usize i = 0; path[i] != 0; ++i) {
        ASSERT_TRUE(memory.write_u16(kName + i * 2, static_cast<u8>(path[i])).is_ok());
    }
    ASSERT_TRUE(memory.write_u16(kName + std::strlen(path) * 2, 0).is_ok());

    constexpr GuestAddr kAcl = 0x10800;
    ASSERT_TRUE(memory.write_u8(kAcl + 0, 2).is_ok());
    ASSERT_TRUE(memory.write_u8(kAcl + 1, 0).is_ok());
    ASSERT_TRUE(memory.write_u16(kAcl + 2, 8).is_ok());
    ASSERT_TRUE(memory.write_u16(kAcl + 4, 0).is_ok());
    ASSERT_TRUE(memory.write_u16(kAcl + 6, 0).is_ok());

    auto push = [&](u32 index, u32 value) {
        (void)memory.write_u32(static_cast<u32>(cpu.gpr.rsp + 4 + index * 4),
                               value);
    };
    constexpr u32 SE_REGISTRY_WOW64_64KEY = 13;
    constexpr u32 DACL_SECURITY_INFORMATION = 0x4;

    push(0, static_cast<u32>(kName));
    push(1, SE_REGISTRY_WOW64_64KEY);
    push(2, DACL_SECURITY_INFORMATION);
    push(3, 0);
    push(4, 0);
    push(5, static_cast<u32>(kAcl));
    push(6, 0);
    set_entry->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 0u);

    constexpr GuestAddr kOut = 0x11000;
    ASSERT_TRUE(memory.write_u32(kOut + 16, 0).is_ok());
    push(0, static_cast<u32>(kName));
    push(1, SE_REGISTRY_WOW64_64KEY);
    push(2, DACL_SECURITY_INFORMATION);
    push(3, 0);
    push(4, 0);
    push(5, 0);
    push(6, 0);
    push(7, static_cast<u32>(kOut + 16));
    get_entry->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 0u);
    EXPECT_NE(memory.read_u32(kOut + 16).value_or(0), 0u);
}

// GetSecurityInfo needs READ_CONTROL on the handle for the owner, group and
// DACL (Learn GetSecurityInfo: "the handle must have READ_CONTROL access").
// A file handle opened GENERIC_READ has it: the object manager maps
// GENERIC_READ through the file GENERIC_MAPPING to FILE_GENERIC_READ
// (winnt.h: STANDARD_RIGHTS_READ | FILE_READ_DATA | FILE_READ_ATTRIBUTES |
// FILE_READ_EA | SYNCHRONIZE, 0x120089), and STANDARD_RIGHTS_READ is
// READ_CONTROL. A handle opened FILE_READ_DATA alone does not.
TEST_F(SecurityStubsTest, GetSecurityInfoMapsAFileHandlesGenericRead) {
    auto exports = create_advapi32_security_thunks(*m_stubs);
    auto* get_entry = find_export(exports, "GetSecurityInfo");
    ASSERT_NE(get_entry, nullptr);

    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(0x10000, 0x4000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(0x80000, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(0x5D000000, 0x10000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.set_sp(0x80000 + 0x800);
    Marshaler marshaler{memory};
    marshaler.attach_cpu(cpu);
    auto push = [&](u32 index, u32 value) {
        (void)memory.write_u32(static_cast<u32>(cpu.gpr.rsp + 4 + index * 4), value);
    };
    constexpr u32 SE_FILE_OBJECT = 1;
    constexpr u32 OWNER_DACL = 0x1 | 0x4;
    constexpr u32 GENERIC_READ = 0x80000000u, FILE_READ_DATA = 0x1u;
    constexpr u32 FILE_READ_ATTRIBUTES = 0x80u;   // CreateFile adds it
    constexpr GuestAddr kOut = 0x11000;
    const auto query = [&](Handle handle) {
        for (u32 i = 0; i < 4; ++i) (void)memory.write_u32(kOut + 4 * i, 0);
        push(0, handle);
        push(1, SE_FILE_OBJECT);
        push(2, OWNER_DACL);
        push(3, static_cast<u32>(kOut + 0));
        push(4, 0);
        push(5, static_cast<u32>(kOut + 4));
        push(6, 0);
        push(7, static_cast<u32>(kOut + 8));
        get_entry->handler(marshaler);
        return static_cast<u32>(cpu.gpr.rax);
    };
    const Handle generic = m_handles->allocate(HandleType::File, nullptr, 0,
                                               GENERIC_READ | FILE_READ_ATTRIBUTES);
    EXPECT_EQ(query(generic), 0u) << "GENERIC_READ carries READ_CONTROL";
    EXPECT_NE(memory.read_u32(kOut + 8).value_or(0), 0u) << "no descriptor returned";
    const Handle data_only = m_handles->allocate(HandleType::File, nullptr, 0,
                                                 FILE_READ_DATA | FILE_READ_ATTRIBUTES);
    EXPECT_EQ(query(data_only), 5u) << "ERROR_ACCESS_DENIED without READ_CONTROL";
}
