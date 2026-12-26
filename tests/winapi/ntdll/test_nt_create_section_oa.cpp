// SPDX-License-Identifier: LGPL-2.1-only

#include "ntdll_ext_test_fixture.hpp"

#include "winapi/system/ntdll/ntdll_internal.hpp"
#include "winapi/system/ntdll/object/object_attributes.hpp"

#include <cstdio>
#include <map>

namespace {

struct SectionOaResult {
    u32 status;
    std::string output;
    u32 inherit;
};

void replay_section_attributes(bool x64) {
    const char* fixture = x64 ? "nt_create_section_oa_probe64.expected"
                              : "nt_create_section_oa_probe32.expected";
    std::ifstream capture(std::string(VITREO_SOURCE_DIR "/tests/oracle_data/") + fixture);
    ASSERT_TRUE(capture.good()) << fixture;
    std::map<std::string, SectionOaResult> expected;
    for (std::string line; std::getline(capture, line);) {
        char label[80], output[16];
        u32 status, inherit;
        if (std::sscanf(line.c_str(), "%79s st=%x out=%15s inherit=%u",
                        label, &status, output, &inherit) == 4) {
            expected.emplace(label, SectionOaResult{status, output, inherit});
        }
    }
    ASSERT_EQ(expected.size(), 74u);

    constexpr GuestAddr base = 0x10000, boundary = 0x14000;
    constexpr GuestAddr addr = base + 0x100, out = base + 0x200;
    constexpr GuestAddr maximum = base + 0x300, name_struct = base + 0x500;
    constexpr GuestAddr text = base + 0x700;
    constexpr u32 size = 4096, access = 0x000F001F, commit = 0x08000000;
    constexpr GuestAddr bad_ptr = 1;
    constexpr Handle sentinel = 0xDEAD, bad_handle = 0x1230;
    const u32 ptr = x64 ? 8u : 4u;
    const u32 length = object_attributes_size(x64);
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(base, boundary - base,
                                  MemoryProtection::ReadWrite).is_ok());
    HandleTable handles;
    FileMappingManager mappings(handles, memory);
    NtdllExtManager manager;
    manager.set_file_mapping_manager(&mappings);
    manager.set_handle_table(&handles);
    handles.set_close_callback([&](Handle h, HandleType type, void*) {
        return type != HandleType::FileMapping || mappings.on_handle_close(h, type);
    });
    cpu::CpuState cpu;
    if (x64) cpu.init_long_mode();
    else cpu.init_protected_mode();
    cpu.set_sp(base + 0x2000);
    Marshaler m(memory);
    m.attach_cpu(cpu);
    ASSERT_TRUE(memory.write_u64(maximum, size).is_ok());

    const auto check = [&](std::string label, GuestAddr oa = addr,
                           u32 protection = PAGE_READWRITE, u32 flags = commit,
                           GuestAddr max = maximum, Handle file = 0, GuestAddr output = out) {
        SCOPED_TRACE(std::string(fixture) + ": " + label);
        const auto row = expected.find(label);
        ASSERT_NE(row, expected.end());
        ASSERT_TRUE(m.write_ptr(out, sentinel).is_ok());
        const u64 arguments[] = {output, access, oa, max, protection, flags, file};
        for (usize index = 0; index < std::size(arguments); ++index) {
            if (x64 && index < 4) {
                constexpr u8 regs[] = {1, 2, 8, 9};
                cpu.gpr.set64(regs[index], arguments[index]);
            } else {
                ASSERT_TRUE(m.write_ptr(cpu.sp() + (index + 1) * ptr, arguments[index]).is_ok());
            }
        }
        ntdll::impl_NtCreateSection(m, manager);
        const auto& result = row->second;
        EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), result.status);
        if (output == out) {
            const Handle handle = static_cast<Handle>(m.read_ptr(out).value());
            const std::string_view kind =
                handle == sentinel ? "keep" : handle == 0 ? "null" : "handle";
            EXPECT_EQ(kind, result.output);
            if (kind == "handle") {
                EXPECT_EQ(handles.get_type(handle), HandleType::FileMapping);
                EXPECT_EQ((handles.get_flags(handle) & HandleFlags::Inherit) != 0,
                          result.inherit != 0);
                EXPECT_TRUE(handles.close(handle));
            }
        }
        expected.erase(row);
    };
    const auto structure = [&](GuestAddr at = addr, u32 bytes = 0, u32 attributes = 0,
                               Handle root = 0, GuestAddr name = 0,
                               GuestAddr descriptor = 0, GuestAddr qos = 0) {
        ASSERT_TRUE(m.write_u32(at, bytes == 0 ? length : bytes).is_ok());
        ASSERT_TRUE(m.write_ptr(at + ptr, root).is_ok());
        ASSERT_TRUE(m.write_ptr(at + 2 * ptr, name).is_ok());
        ASSERT_TRUE(m.write_u32(at + 3 * ptr, attributes).is_ok());
        ASSERT_TRUE(m.write_ptr(at + 4 * ptr, descriptor).is_ok());
        ASSERT_TRUE(m.write_ptr(at + 5 * ptr, qos).is_ok());
    };
    const auto name = [&](std::u16string_view spelling, u16 bytes, GuestAddr buffer) {
        ASSERT_TRUE(m.write_u16(name_struct, bytes).is_ok());
        ASSERT_TRUE(m.write_u16(name_struct + 2, bytes).is_ok());
        ASSERT_TRUE(m.write_ptr(name_struct + ptr, buffer).is_ok());
        for (usize i = 0; i < spelling.size(); ++i) {
            ASSERT_TRUE(m.write_u16(text + i * sizeof(char16_t), spelling[i]).is_ok());
        }
    };

    check("null_oa", 0);
    structure();
    check("valid_anonymous");
    structure(addr, length, 2);
    check("inherit");
    for (unsigned bit = 0; bit < 32; ++bit) {
        structure(addr, length, 1u << bit);
        check("attr_bit_" + std::to_string(bit));
    }
    structure();
    ASSERT_TRUE(m.write_u32(addr, 0).is_ok());
    check("zero_length");
    check("short_bad_protect", addr, PAGE_NOACCESS);
    check("short_bad_flags", addr, PAGE_READWRITE, 0);
    check("short_no_size", addr, PAGE_READWRITE, commit, 0);
    check("short_bad_size", addr, PAGE_READWRITE, commit, bad_ptr);
    check("short_bad_file", addr, PAGE_READWRITE, commit, maximum, bad_handle);
    check("short_null_out", addr, PAGE_READWRITE, commit, maximum, 0, 0);
    structure(addr, length - 1);
    check("short_length");
    structure(addr, length + 8);
    check("long_length");
    structure(addr + 1);
    check("misaligned", addr + 1);
    check("bad_oa", bad_ptr);
    check("bad_oa_bad_flags", bad_ptr, PAGE_READWRITE, 0);
    check("bad_oa_bad_size", bad_ptr, PAGE_READWRITE, commit, bad_ptr);
    structure();
    check("valid_null_out", addr, PAGE_READWRITE, commit, maximum, 0, 0);
    check("valid_bad_out", addr, PAGE_READWRITE, commit, maximum, 0, bad_ptr);
    check("bad_out_bad_flags", addr, PAGE_READWRITE, 0, maximum, 0, bad_ptr);
    check("bad_out_bad_protect", addr, PAGE_NOACCESS, commit, maximum, 0, bad_ptr);
    check("valid_no_size", addr, PAGE_READWRITE, commit, 0);
    check("valid_bad_size", addr, PAGE_READWRITE, commit, bad_ptr);
    ASSERT_TRUE(memory.write_u64(maximum + 0x20 + 2, size).is_ok());
    ASSERT_TRUE(memory.write_u64(maximum + 0x40 + 4, size).is_ok());
    check("max_two_aligned", addr, PAGE_READWRITE, commit, maximum + 0x20 + 2);
    check("max_four_aligned", addr, PAGE_READWRITE, commit, maximum + 0x40 + 4);
    check("null_oa_bad_image_flags", 0, PAGE_EXECUTE_READWRITE, 0x01400000);
    check("null_oa_bad_nx_image_flags", 0, PAGE_EXECUTE_READWRITE, 0x11400000);

    structure(addr, length, 0, bad_handle);
    check("bad_root_no_name");
    structure(addr, length, 0, 0, bad_ptr);
    check("bad_name_ptr");
    structure(addr, length, 0, 0, name_struct);
    name({}, 0, 0);
    check("empty_name");
    name({}, 2, 0);
    check("nonempty_null_buffer");
    name(u"relative", 3, text);
    check("odd_name");
    name(u"relative", 16, text);
    check("relative_no_root");
    structure(addr, length, 0, bad_handle, name_struct);
    check("relative_bad_root");
    u32 event_object = 0;
    const Handle event = handles.allocate(HandleType::Event, &event_object);
    structure(addr, length, 0, event, name_struct);
    check("relative_event_root");
    const std::u16string_view absolute = u"\\BaseNamedObjects\\vitreo-section-oa";
    name(absolute, static_cast<u16>(absolute.size() * sizeof(char16_t)), text);
    structure(addr, length, 0, 0, name_struct);
    check("absolute_name");

    structure(addr, length, 0, 0, 0, bad_ptr);
    check("bad_sd_ptr");
    structure(addr, length, 0, 0, 0, 0, bad_ptr);
    check("bad_qos_ptr");
    check("unreadable_oa", boundary);
    structure(addr, length, 0, 0, 0, boundary);
    check("unreadable_sd_ptr");
    structure(addr, length, 0, 0, 0, 0, boundary);
    check("unreadable_qos_ptr");

    const GuestAddr header = boundary - 4 * ptr;
    ASSERT_TRUE(m.write_u32(header, length).is_ok());
    ASSERT_TRUE(m.write_ptr(header + ptr, 0).is_ok());
    ASSERT_TRUE(m.write_ptr(header + 2 * ptr, 0).is_ok());
    ASSERT_TRUE(m.write_u32(header + 3 * ptr, 0).is_ok());
    check("header_only", header);
    ASSERT_TRUE(m.write_u32(boundary - 4, length).is_ok());
    check("length_only", boundary - 4);
    EXPECT_TRUE(expected.empty());
}

TEST(NtCreateSectionOaTest, MatchesWindowsX86) {
    replay_section_attributes(false);
}

TEST(NtCreateSectionOaTest, MatchesWindowsX64) {
    replay_section_attributes(true);
}

}  // namespace
