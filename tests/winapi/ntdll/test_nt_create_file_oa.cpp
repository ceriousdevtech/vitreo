// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_nt_create_file_oa.cpp
/// @brief NtCreateFile / NtOpenFile OBJECT_ATTRIBUTES contract, replayed row by
///        row from tools/oracle_probe/nt_create_file_oa_probe{32,64}.expected.
///
/// Each row builds the same structure the probe built (same name, root and
/// misalignment) in guest memory, calls the service, and compares the status,
/// whether *FileHandle was written (and NULL), and whether the IO_STATUS_BLOCK
/// was written (and its values). The attr_bit_NN rows are replayed against
/// NtOpenFile and NtQueryAttributesFile.

#include "ntdll_ext_test_fixture.hpp"

#include <winapi/system/ntdll/nt_query_attributes_file.hpp>

#include <cstdlib>
#include <unordered_map>
#include <sstream>
#include <string>

namespace {

constexpr GuestAddr kHandle = 0x10000;
constexpr GuestAddr kIosb = 0x10010;
constexpr GuestAddr kOa = 0x10100;
constexpr GuestAddr kUstr = 0x10200;
constexpr GuestAddr kFull = 0x10300;
constexpr GuestAddr kRel = 0x10600;
constexpr GuestAddr kMissing = 0x10700;
constexpr GuestAddr kBasic = 0x10a00;
constexpr GuestAddr kScratch = 0x11000;
constexpr GuestAddr kNoAccess = 0x40000;  // not mapped
constexpr GuestAddr kStackTop = 0x1f000;
constexpr u64 kHandleSentinel = 0x5A5A5A58u;
constexpr u32 kIosbSentinel = 0x11111111u;
constexpr u64 kInfoSentinel = 0x22222222u;
constexpr u32 kAccess = 0x80100000u;  // GENERIC_READ | SYNCHRONIZE
constexpr u32 kShareAll = 7;
constexpr u32 kSyncNonDir = 0x60;

struct Row {
    std::string label;
    std::string service;
    u32 status = 0;
    bool handle_written = false;
    bool handle_null = false;
    bool iosb_written = false;
    u32 iosb_status = 0;
    u64 iosb_info = 0;
};

struct AttrRow {
    u32 bit = 0;
    u32 open_status = 0;
    u32 query_status = 0;
};

u64 field(const std::string& line, const std::string& key) {
    const auto at = line.find(key + "=");
    if (at == std::string::npos) return ~u64{0};
    return std::strtoull(line.c_str() + at + key.size() + 1, nullptr, 0);
}

void load(const std::string& name, std::vector<Row>& rows, std::vector<AttrRow>& attr_rows,
          u32& qaf_misaligned) {
    std::ifstream in(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/" + name);
    ASSERT_TRUE(in.good()) << name;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#' || line.starts_with("bits=")) continue;
        std::istringstream words(line);
        std::string label;
        std::string service;
        words >> label >> service;
        if (label.starts_with("attr_bit_") && line.find("NtQueryAttributesFile") != std::string::npos) {
            attr_rows.push_back({static_cast<u32>(std::stoul(label.substr(9))),
                                 static_cast<u32>(field(line, "NtOpenFile st")),
                                 static_cast<u32>(field(line, "NtQueryAttributesFile st"))});
            continue;
        }
        if (label == "qaf_oa_misaligned_4") {
            qaf_misaligned = static_cast<u32>(field(line, "st"));
            continue;
        }
        rows.push_back({label, service, static_cast<u32>(field(line, "st")),
                        field(line, "handle_written") == 1, field(line, "handle_null") == 1,
                        field(line, "iosb_written") == 1,
                        static_cast<u32>(field(line, "iosb_status")), field(line, "iosb_info")});
    }
}

class NtCreateFileOaTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        char path_template[] = "/tmp/vitreo_ntoa_XXXXXX";
        char* root = ::mkdtemp(path_template);
        ASSERT_NE(root, nullptr);
        root_ = root;
        std::filesystem::create_directories(root_ + "/vitreo_oa_probe");
        std::ofstream(root_ + "/vitreo_oa_probe/oa_probe.dat") << "";
        ASSERT_TRUE(vfs_.mount_drive(
            'C', std::make_unique<capsule::HostFileSystem>(root_)).is_ok());
        mgr_.set_vfs(&vfs_);
        mgr_.set_handle_table(&handles_);
        handles_.set_close_callback([this](Handle handle, HandleType type, void*) {
            return mgr_.on_handle_close(handle, type);
        });
        ASSERT_TRUE(memory_.map_region(0x10000, 0x10000, MemoryProtection::ReadWrite).is_ok());
        is64_ = GetParam();
        if (is64_) cpu_.init_long_mode(); else cpu_.init_protected_mode();
        cpu_.set_sp(kStackTop);
        marshaler_.attach_cpu(cpu_);
        put_text(kFull, u"\\??\\C:\\vitreo_oa_probe\\oa_probe.dat");
        put_text(kRel, u"oa_probe.dat");
        put_text(kMissing, u"\\??\\C:\\vitreo_oa_probe\\oa_probe.dat.missing");
        const auto dir = mgr_.nt_create_file("C:\\vitreo_oa_probe", kAccess, 0, kShareAll,
                                             nt_file::FILE_OPEN, nt_file::FILE_DIRECTORY_FILE);
        ASSERT_EQ(dir.status, 0u);
        dir_ = dir.handle;
        const auto file = mgr_.nt_create_file("C:\\vitreo_oa_probe\\oa_probe.dat", kAccess, 0,
                                              kShareAll, nt_file::FILE_OPEN, 0);
        ASSERT_EQ(file.status, 0u);
        file_ = file.handle;
        event_ = handles_.allocate(HandleType::Event, nullptr);
        ASSERT_EQ(handles_.get_type(0x1234), HandleType::Invalid);
    }

    void TearDown() override { std::filesystem::remove_all(root_); }

    u32 ptr() const { return is64_ ? 8u : 4u; }
    u32 oa_size() const { return is64_ ? 48u : 24u; }

    void put_ptr(GuestAddr at, u64 value) {
        ASSERT_TRUE(marshaler_.write_ptr(at, value).is_ok());
    }

    void put_text(GuestAddr at, std::u16string_view text) {
        for (usize i = 0; i < text.size(); ++i) {
            ASSERT_TRUE(memory_.write_u16(at + i * 2, text[i]).is_ok());
        }
        text_bytes_[at] = static_cast<u16>(text.size() * 2);
    }

    void put_ustr(GuestAddr at, u16 length, u16 maximum, GuestAddr buffer) {
        ASSERT_TRUE(memory_.write_u16(at, length).is_ok());
        ASSERT_TRUE(memory_.write_u16(at + 2, maximum).is_ok());
        put_ptr(at + ptr(), buffer);
    }

    void put_oa(GuestAddr at, u32 length, u64 root, GuestAddr name, u32 attributes) {
        ASSERT_TRUE(memory_.write_u32(at, length).is_ok());
        put_ptr(at + ptr(), root);
        put_ptr(at + 2 * ptr(), name);
        ASSERT_TRUE(memory_.write_u32(at + 3 * ptr(), attributes).is_ok());
        put_ptr(at + 4 * ptr(), 0);
        put_ptr(at + 5 * ptr(), 0);
    }

    /// Lays out the structure the probe passed for @p label; returns its address.
    GuestAddr build(const std::string& label) {
        const u16 full = text_bytes_[kFull];
        const u16 rel = text_bytes_[kRel];
        u32 length = oa_size();
        u64 root = 0;
        u32 attributes = 0x40;  // OBJ_CASE_INSENSITIVE
        GuestAddr name = kUstr;
        GuestAddr oa = kOa;
        u16 name_length = full;
        u16 name_maximum = static_cast<u16>(full + 2);
        GuestAddr buffer = kFull;
        const auto relative = [&](u64 r) {
            root = r;
            name_length = rel;
            name_maximum = static_cast<u16>(rel + 2);
            buffer = kRel;
        };
        if (label == "null_oa") return 0;
        if (label == "oa_unreadable") return kNoAccess;
        if (label == "oa_length_0") length = 0;
        if (label == "oa_length_size_minus_1") length = oa_size() - 1;
        if (label == "oa_length_size_plus_4") length = oa_size() + 4;
        if (label == "oa_length_other_bitness") length = is64_ ? 24 : 48;
        if (label == "attr_bit_0x10000") attributes = 0x10000;
        if (label == "attr_bit_0x1") attributes = 0x1;
        if (label == "attr_bit_0x80000000") attributes = 0x80000000u;
        if (label == "object_name_null") name = 0;
        if (label == "ustr_unreadable") name = kNoAccess;
        if (label == "name_length_0") name_length = 0;
        if (label == "name_length_odd") name_length = static_cast<u16>(full - 1);
        if (label == "name_buffer_null") buffer = 0;
        if (label == "name_buffer_unreadable") buffer = kNoAccess;
        if (label == "name_length_gt_maximum") name_maximum = static_cast<u16>(full - 2);
        if (label == "root_dir_relative") relative(dir_);
        if (label == "root_invalid_handle") relative(0x1234);
        if (label == "root_event_handle") relative(event_);
        if (label == "root_with_absolute_name") root = dir_;
        if (label == "root_with_null_name") { root = dir_; name = 0; }
        if (label == "oa_misaligned_1") oa = kScratch + 1;
        if (label == "oa_misaligned_4") oa = kScratch + 64 + 4;
        if (label == "ustr_misaligned_1") name = kScratch + 256 + 1;
        if (label == "root_with_empty_name") { relative(dir_); name_length = 0; }
        if (label == "root_file_handle") relative(file_);
        if (label == "name_not_found") {
            name_length = text_bytes_[kMissing];
            name_maximum = static_cast<u16>(name_length + 2);
            buffer = kMissing;
        }
        if (label == "name_odd_buffer_null") { name_length = static_cast<u16>(full - 1); buffer = 0; }
        if (label == "name_length_0_buffer_null") { name_length = 0; buffer = 0; }
        if (label == "root_with_empty_name_buffer_null") {
            root = dir_;
            name_length = 0;
            buffer = 0;
        }
        if (name != 0 && name != kNoAccess) put_ustr(name, name_length, name_maximum, buffer);
        put_oa(oa, length, root, name, attributes);
        return oa;
    }

    void args(std::initializer_list<u64> values) {
        usize index = 0;
        for (u64 value : values) {
            if (is64_ && index < 4) {
                constexpr u8 regs[]{1, 2, 8, 9};
                cpu_.gpr.set64(regs[index], value);
            } else if (is64_) {
                EXPECT_TRUE(memory_.write_u64(cpu_.sp() + 8 + index * 8, value).is_ok());
            } else {
                EXPECT_TRUE(memory_.write_u32(cpu_.sp() + 4 + index * 4,
                                              static_cast<u32>(value)).is_ok());
            }
            ++index;
        }
    }

    const ExportEntry& service(const std::string& name) {
        const auto it = std::find_if(exports_.entries.begin(), exports_.entries.end(),
                                     [&](const ExportEntry& e) { return e.name == name; });
        EXPECT_NE(it, exports_.entries.end()) << name;
        return *it;
    }

    u32 call(const std::string& name, GuestAddr oa) {
        put_ptr(kHandle, kHandleSentinel);
        put_ptr(kIosb, 0);
        EXPECT_TRUE(memory_.write_u32(kIosb, kIosbSentinel).is_ok());
        put_ptr(kIosb + ptr(), kInfoSentinel);
        if (name == "NtCreateFile") {
            args({kHandle, kAccess, oa, kIosb, 0, 0, kShareAll, nt_file::FILE_OPEN, kSyncNonDir, 0, 0});
        } else {
            args({kHandle, kAccess, oa, kIosb, kShareAll, kSyncNonDir});
        }
        service(name).handler(marshaler_);
        return static_cast<u32>(cpu_.gpr.rax);
    }

    u64 read_ptr(GuestAddr at) { return marshaler_.read_ptr(at).value(); }

    std::string root_;
    capsule::Vfs vfs_;
    NtdllExtManager mgr_;
    HandleTable handles_;
    GuestMemory memory_;
    cpu::CpuState cpu_;
    Marshaler marshaler_{memory_};
    DllExports exports_ = make_ntdll_ext_exports(mgr_);
    bool is64_ = false;
    Handle dir_ = 0;
    Handle file_ = 0;
    Handle event_ = 0;
    std::unordered_map<GuestAddr, u16> text_bytes_;
};

TEST_P(NtCreateFileOaTest, MatchesEveryOracleRow) {
    std::vector<Row> rows;
    std::vector<AttrRow> attr_rows;
    u32 qaf_misaligned = 0;
    load(is64_ ? "nt_create_file_oa_probe64.expected" : "nt_create_file_oa_probe32.expected",
         rows, attr_rows, qaf_misaligned);
    ASSERT_EQ(rows.size(), 62u);
    ASSERT_EQ(attr_rows.size(), 32u);

    for (const Row& row : rows) {
        SCOPED_TRACE(row.label + " " + row.service);
        const GuestAddr oa = build(row.label);
        const u32 status = call(row.service, oa);
        EXPECT_EQ(status, row.status);
        const u64 handle = read_ptr(kHandle);
        EXPECT_EQ(handle != kHandleSentinel, row.handle_written);
        EXPECT_EQ(handle == 0, row.handle_null);
        const u32 iosb_status = memory_.read_u32(kIosb).value();
        const u64 iosb_info = read_ptr(kIosb + ptr());
        EXPECT_EQ(iosb_status != kIosbSentinel || iosb_info != kInfoSentinel, row.iosb_written);
        if (row.iosb_written) {
            EXPECT_EQ(iosb_status, row.iosb_status);
            EXPECT_EQ(iosb_info, row.iosb_info);
        }
        if ((status & 0x80000000u) == 0 && handle != 0 && handle != kHandleSentinel) {
            EXPECT_TRUE(handles_.close(static_cast<Handle>(handle)));
        }
    }

    // NtQueryAttributesFile runs without a file-system host here, so a
    // structure it accepts fails later with STATUS_OBJECT_PATH_NOT_FOUND.
    constexpr u32 kPathNotFound = 0xC000003Au;
    const auto query = [&](GuestAddr oa) {
        args({oa, kBasic});
        query_attributes_file(marshaler_, NtQueryAttributesFileHost{});
        return static_cast<u32>(cpu_.gpr.rax);
    };
    for (const AttrRow& row : attr_rows) {
        SCOPED_TRACE("attr_bit_" + std::to_string(row.bit));
        const GuestAddr oa = build("valid");
        ASSERT_TRUE(memory_.write_u32(oa + 3 * ptr(), 1u << row.bit).is_ok());
        const u32 open_status = call("NtOpenFile", oa);
        EXPECT_EQ(open_status, row.open_status);
        if (open_status == 0) EXPECT_TRUE(handles_.close(static_cast<Handle>(read_ptr(kHandle))));
        EXPECT_EQ(query(oa), row.query_status == 0 ? kPathNotFound : row.query_status);
    }
    const GuestAddr misaligned = kScratch + 512 + 4;
    build("valid");
    for (u32 i = 0; i < oa_size(); i += 4) {
        ASSERT_TRUE(memory_.write_u32(misaligned + i, memory_.read_u32(kOa + i).value()).is_ok());
    }
    EXPECT_EQ(query(misaligned), qaf_misaligned == 0 ? kPathNotFound : qaf_misaligned);
}

INSTANTIATE_TEST_SUITE_P(Bitness, NtCreateFileOaTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
