// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_dwrite_create_font_face.cpp
/// @brief IDWriteFactory::CreateFontFace against
///        tests/oracle_data/dwrite_create_font_face.x64.expected
///        (tools/oracle_probe/dwrite_create_font_face_probe.cpp, Windows 11):
///        every face type against a single-face file and a collection,
///        face indices, file counts, simulation flags and a non-font file.
///        The probe's files are Windows' arial.ttf and cambria.ttc; here the
///        host's Arial.ttf and a two-face .ttc stand in, so glyph counts are
///        not compared, every HRESULT and reported type/index/simulation is.

#include "dwrite_manager_harness.hpp"

#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#ifndef VITREO_ORACLE_PROBE_DIR
#define VITREO_ORACLE_PROBE_DIR "tests/oracle_data"
#endif

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::dwrite_test;

namespace {

struct Row {
    std::string tag;
    u32 type, n, index, sims, hr;
    bool ok;
    u32 gettype, getindex, getsims;
};

std::vector<Row> rows() {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/dwrite_create_font_face.x64.expected");
    std::vector<Row> out;
    std::string line;
    const auto num = [](const std::string& l, const char* key) -> u32 {
        const usize at = l.find(std::string(" ") + key + "=");
        return at == std::string::npos ? 0 : static_cast<u32>(std::strtoul(l.c_str() + at + std::strlen(key) + 2, nullptr, 0));
    };
    while (std::getline(in, line)) {
        if (line.rfind("file ", 0) == 0 || line.rfind("probe=", 0) == 0 || line.empty()) continue;
        Row r;
        r.tag = line.substr(0, line.find(' '));
        r.type = num(line, "type");
        r.n = num(line, "n");
        r.index = num(line, "index");
        r.sims = num(line, "sims");
        r.hr = num(line, "hr");
        r.ok = r.hr == 0;
        r.gettype = num(line, "gettype");
        r.getindex = num(line, "getindex");
        r.getsims = num(line, "getsims");
        out.push_back(r);
    }
    return out;
}

std::string first_collection() {
    for (const auto& entry : std::filesystem::directory_iterator("/System/Library/Fonts")) {
        if (entry.path().extension() == ".ttc") {
            std::ifstream f(entry.path(), std::ios::binary);
            char head[12] = {};
            f.read(head, 12);
            const u32 count = (static_cast<u8>(head[8]) << 24) | (static_cast<u8>(head[9]) << 16) |
                              (static_cast<u8>(head[10]) << 8) | static_cast<u8>(head[11]);
            if (std::string(head, 4) == "ttcf" && count == 2) return entry.path().string();
        }
    }
    return {};
}

}  // namespace

TEST(DWriteCreateFontFaceTest, MatchesWindows) {
    const auto expected = rows();
    ASSERT_GE(expected.size(), 30u);
    const std::string collection = first_collection();
    ASSERT_FALSE(collection.empty()) << "no two-face .ttc on this host";
    char temp_template[] = "/tmp/vitreo_dwrite_face_XXXXXX";
    char* temp_dir = ::mkdtemp(temp_template);
    ASSERT_NE(temp_dir, nullptr);
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    } cleanup{temp_dir};
    std::filesystem::copy_file("/System/Library/Fonts/Supplemental/Arial.ttf",
                               std::filesystem::path(temp_dir) / "arial.ttf");
    std::filesystem::copy_file(collection, std::filesystem::path(temp_dir) / "pair.ttc");
    { std::ofstream(std::filesystem::path(temp_dir) / "win.ini") << "[fonts]\r\n"; }

    GuestMemory memory;
    cpu::CpuState cpu;
    ASSERT_TRUE(memory.map_region(0x1000, 0x2000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(0x80000, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu.mode = cpu::CpuMode::Long;
    cpu.gpr.rsp = 0x80800;
    capsule::Vfs vfs;
    ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(temp_dir)).is_ok());
    DWriteManager manager{memory, true, &vfs, nullptr};
    manager.set_method_thunks(DWriteManagerTest::method_thunks());
    constexpr GuestAddr IID = 0x1100, OUT = 0x1200, PATH = 0x1300, FILES = 0x1500;
    ASSERT_TRUE(memory.write_bytes(IID, reinterpret_cast<const Byte*>(&IID_IDWRITE_FACTORY),
                                   sizeof(IID_IDWRITE_FACTORY)).is_ok());
    Marshaler m(memory);
    m.attach_cpu(cpu);
    const auto call = [&](void (DWriteManager::*impl)(Marshaler&), u64 a = 0, u64 b = 0, u64 c = 0, u64 d = 0,
                          u64 e = 0, u64 f = 0, u64 g = 0) {
        cpu.gpr.rcx = a; cpu.gpr.rdx = b; cpu.gpr.r8 = c; cpu.gpr.r9 = d;
        EXPECT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x28, e).is_ok());
        EXPECT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x30, f).is_ok());
        EXPECT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x38, g).is_ok());
        (manager.*impl)(m);
        return static_cast<u32>(cpu.gpr.rax);
    };
    ASSERT_EQ(call(&DWriteManager::impl_DWriteCreateFactory, 0, IID, OUT), 0u);
    const GuestAddr factory = memory.read_u64(OUT).value();
    const auto file_for = [&](const std::u16string& path) {
        EXPECT_TRUE(memory.write_bytes(PATH, reinterpret_cast<const Byte*>(path.c_str()),
                                       (path.size() + 1) * sizeof(char16_t)).is_ok());
        EXPECT_EQ(call(&DWriteManager::impl_CreateFontFileReference, factory, PATH, 0, OUT), 0u);
        return memory.read_u64(OUT).value_or(0);
    };
    std::map<std::string, GuestAddr> files{{"ttf", file_for(u"C:\\arial.ttf")},
                                           {"otf", file_for(u"C:\\arial.ttf")},
                                           {"ttc", file_for(u"C:\\pair.ttc")},
                                           {"ini", file_for(u"C:\\win.ini")}};
    usize compared = 0;
    for (const Row& r : expected) {
        const std::string kind = r.tag.substr(0, r.tag.find('.'));
        if (!files.count(kind)) continue;
        const GuestAddr list = FILES;
        ASSERT_TRUE(memory.write_u64(list, files[kind]).is_ok());
        ASSERT_TRUE(memory.write_u64(list + 8, files[kind]).is_ok());
        ASSERT_TRUE(memory.write_u64(OUT, 0x1).is_ok());
        const u32 hr = call(&DWriteManager::impl_CreateFontFace, factory, r.type, r.n, list, r.index, r.sims, OUT);
        const std::string what = r.tag + " type=" + std::to_string(r.type) + " index=" + std::to_string(r.index) +
                                 " sims=" + std::to_string(r.sims) + " n=" + std::to_string(r.n);
        EXPECT_EQ(hr, r.hr) << what;
        const GuestAddr face = memory.read_u64(OUT).value_or(1);
        if (!r.ok) {
            EXPECT_EQ(face, 0u) << what;
            ++compared;
            continue;
        }
        ASSERT_NE(face, 0u) << what;
        EXPECT_EQ(call(&DWriteManager::impl_FaceGetType, face), r.gettype) << what;
        EXPECT_EQ(call(&DWriteManager::impl_FaceGetIndex, face), r.getindex) << what;
        EXPECT_EQ(call(&DWriteManager::impl_FaceGetSimulations, face), r.getsims) << what;
        ++compared;
    }
    EXPECT_GE(compared, 40u);
}
