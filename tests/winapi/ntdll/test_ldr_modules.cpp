// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_ldr_modules.cpp
/// @brief ntdll loader module natives against the Windows 11 measurements in
///        tests/oracle_data/ldr_modules_probe{,.x86}.expected (probe source
///        ldr_modules_probe.c / ldr_modules_dll.c beside them) and the x86
///        stdcall sizes of the SDK ntdll.lib (ldr_modules_stdcall.x86.expected).
///
/// Every expected status and output relation is read from the oracle line
/// with the same label. The probe's helper DLLs are stood in for by the
/// test PE images of module_test_fixture.hpp (no exports, optional TLS) and
/// by a thunk-backed DLL for the export lookups.

#include "../kernel32/module_test_fixture.hpp"

#include <winapi/system/ntdll/ntdll_ext.hpp>
#include <winapi/core/marshaler.hpp>
#include <capsule/vfs/vfs.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/pe/loader/teb_setup.hpp>

#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>

namespace {

constexpr u32 kSuccess = 0;
constexpr u32 kAccessViolation = 0xC0000005u;

std::filesystem::path oracle_dir() {
    return std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
           "oracle_data";
}

/// The oracle lines keyed by their label (the text before " status=" or the
/// first field after the label for lines without a status).
class Oracle {
public:
    explicit Oracle(bool x64) {
        std::ifstream in(oracle_dir() /
                         (x64 ? "ldr_modules_probe.expected" : "ldr_modules_probe.x86.expected"));
        // The recordings keep the probe's CRLF line ends.
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines_.push_back(line);
        }
    }
    [[nodiscard]] bool loaded() const { return !lines_.empty(); }
    /// The first line starting with @p prefix followed by a space.
    [[nodiscard]] std::string line(std::string_view prefix) const {
        for (const auto& l : lines_) {
            if (l.size() > prefix.size() && l.compare(0, prefix.size(), prefix) == 0 &&
                l[prefix.size()] == ' ') {
                return l;
            }
        }
        ADD_FAILURE() << "oracle has no line '" << prefix << "'";
        return {};
    }
    /// field=value from the first line labelled @p prefix that has it (a
    /// label can span lines: "fault 33 fullname=..." then "fault 33 status=").
    [[nodiscard]] std::string field(std::string_view prefix, std::string_view name) const {
        const std::string key = " " + std::string(name) + "=";
        for (const auto& l : lines_) {
            if (l.size() > prefix.size() && l.compare(0, prefix.size(), prefix) == 0 &&
                l[prefix.size()] == ' ' && l.find(key) != std::string::npos) {
                return field_of(l, name);
            }
        }
        ADD_FAILURE() << "oracle has no '" << prefix << "' line with " << name;
        return "0";
    }
    [[nodiscard]] u32 status(std::string_view prefix) const {
        return static_cast<u32>(std::stoul(field(prefix, "status"), nullptr, 16));
    }
    /// The value after @p token (e.g. "chars_after=") on any line.
    [[nodiscard]] std::string value_after(std::string_view token) const {
        for (const auto& l : lines_) {
            const usize at = l.find(token);
            if (at == std::string::npos) continue;
            const usize start = at + token.size();
            const usize end = l.find(' ', start);
            return l.substr(start, end == std::string::npos ? std::string::npos : end - start);
        }
        ADD_FAILURE() << "oracle has no '" << token << "'";
        return {};
    }
    static std::string field_of(const std::string& l, std::string_view name) {
        const std::string key = " " + std::string(name) + "=";
        const usize at = l.find(key);
        if (at == std::string::npos) {
            ADD_FAILURE() << "no field " << name << " in '" << l << "'";
            return {};
        }
        const usize start = at + key.size();
        const usize end = name == "path" ? l.find(" sp=", start) : l.find(' ', start);
        return l.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }
private:
    std::vector<std::string> lines_;
};

class LdrModulesTest : public ::testing::TestWithParam<bool> {
public:
    static constexpr GuestAddr kExeBase = 0x00400000;
    static constexpr GuestAddr kScratch = 0x01000000;
    static constexpr GuestAddr kStack = 0x01100000;
    static constexpr GuestAddr kSentinel = 0x1234;

protected:

    void SetUp() override {
        x64 = GetParam();
        oracle.emplace(x64);
        ASSERT_TRUE(oracle->loaded());
        char root_template[] = "/tmp/vitreo_ldr_modules_XXXXXX";
        const char* root_c = ::mkdtemp(root_template);
        ASSERT_NE(root_c, nullptr);
        root = root_c;
        std::filesystem::create_directories(root / "App" / "sub");
        std::filesystem::create_directories(root / "App" / "sub2");
        std::filesystem::create_directories(root / "Windows" / "System32");
        const auto dll = build_notification_test_dll(x64);
        for (const char* name : {"ldrmod.dll", "ldrmod2.dll", "ldrmod3.dll", "ldrmod_res.dll",
                                 "ldrmod_dr.dll", "sub/ldrsub.dll", "sub/ldrsub2.dll",
                                 "sub2/ldrsub3.dll"}) {
            write_test_file(root / "App" / name, dll);
        }
        write_test_file(root / "App" / "ldrmod_tls.dll", build_static_tls_test_dll(x64));
        const std::string text = "not a portable executable\n";
        write_test_file(root / "App" / "bad.dll", std::vector<u8>(text.begin(), text.end()));
        const std::string mz = "MZgarbage-not-a-pe-header-at-all-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx";
        write_test_file(root / "App" / "badmz.dll", std::vector<u8>(mz.begin(), mz.end()));
        // The other architecture's image (fault 61 wrong_arch).
        write_test_file(root / "App" / "otherarch.dll", build_notification_test_dll(!x64));

        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root.string())).is_ok());
        registry = std::make_unique<ThunkRegistry>(x64 ? 0x00007FFB00000000ull : 0x70000000ull);
        DllExports k32_exports;
        k32_exports.entries.push_back(ExportEntry{"GetTickCount", 1, [](Marshaler&) {}});
        ASSERT_TRUE(registry->register_dll("kernel32.dll", std::move(k32_exports)).is_ok());
        // Stands in for the probe's ldrmod.dll export table (ldr_modules_dll.def):
        // ProbeFunc @1, ProbeData @2, ProbeOther @3, ProbeNoName @5 NONAME.
        DllExports exp;
        exp.entries.push_back(ExportEntry{"ProbeFunc", 1, [](Marshaler&) {}});
        exp.entries.push_back(ExportEntry{"ProbeData", 2, [](Marshaler&) {}});
        exp.entries.push_back(ExportEntry{"ProbeOther", 3, [](Marshaler&) {}});
        exp.entries.push_back(ExportEntry{"", 5, [](Marshaler&) {}});
        ASSERT_TRUE(registry->register_dll("ldrexp.dll", std::move(exp)).is_ok());

        modules = std::make_unique<ModuleManager>(*registry);
        modules->attach_dynamic_loader(memory, vfs, x64);
        modules->set_main_module(kExeBase, "C:\\App\\ldr_modules_probe.exe");
        modules->register_main_module_exports(kExeBase, "C:\\App\\ldr_modules_probe.exe",
                                              kExeBase + 0x10000, x64 ? 64 : 32,
                                              std::span<const u8>{});
        modules->set_current_directory("C:\\Work");
        modules->set_path_variable_provider([this] { return path_variable; });

        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        pe::TebConfig config;
        config.stack_base = 0x30000000;
        config.stack_bottom = 0x2FF00000;
        config.image_base = kExeBase;
        config.is_64bit = x64;
        config.image_path = "C:\\App\\ldr_modules_probe.exe";
        pe::TebModuleInfo exe{kExeBase, config.image_path};
        exe.is_executable = true;
        exe.size_of_image = 0x10000;
        config.loaded_modules = {exe};
        const auto teb = pe::setup_teb(memory, cpu, config);
        ASSERT_TRUE(teb.is_ok());
        peb = teb.value().peb_address;
        modules->set_main_peb(peb);

        ASSERT_TRUE(memory.map_region(kScratch, 0x40000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kStack, 0x10000, MemoryProtection::ReadWrite).is_ok());
        mgr.set_module_manager(modules.get());
        mgr.set_vfs(&vfs);
        exports = make_ntdll_ext_exports(mgr);
        marshaler = std::make_unique<Marshaler>(memory);
        marshaler->attach_cpu(cpu);

        k32 = modules->load_library("kernel32.dll");
        ASSERT_NE(k32, 0u);
        mod = modules->load_library("C:\\App\\ldrmod.dll");
        ASSERT_NE(mod, 0u);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    const ExportEntry* find(std::string_view name) const {
        for (const auto& e : exports.entries) {
            if (e.name == name) return &e;
        }
        return nullptr;
    }

    /// Call an export with the guest ABI of this bitness; returns the status.
    u32 call(std::string_view name, std::initializer_list<u64> args) {
        const ExportEntry* e = find(name);
        EXPECT_NE(e, nullptr) << name;
        if (e == nullptr) return 0xFFFFFFFFu;
        cpu.pending_raise.active = false;
        const std::vector<u64> a(args);
        const GuestAddr sp = kStack + 0x8000;
        cpu.set_sp(sp);
        if (x64) {
            u64* regs[4] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
            for (usize i = 0; i < a.size(); ++i) {
                if (i < 4) *regs[i] = a[i];
                else (void)memory.write_u64(sp + 0x28 + (i - 4) * 8, a[i]);
            }
        } else {
            for (usize i = 0; i < a.size(); ++i) {
                (void)memory.write_u32(sp + 4 + i * 4, static_cast<u32>(a[i]));
            }
        }
        e->handler(*marshaler);
        return static_cast<u32>(cpu.gpr.rax);
    }
    bool faulted() const {
        return cpu.pending_raise.active && cpu.pending_raise.code == kAccessViolation;
    }

    u32 ps() const { return x64 ? 8u : 4u; }
    GuestAddr rd_ptr(GuestAddr at) {
        return x64 ? memory.read_u64(at).value() : memory.read_u32(at).value();
    }
    void wr_ptr(GuestAddr at, u64 v) {
        if (x64) (void)memory.write_u64(at, v); else (void)memory.write_u32(at, static_cast<u32>(v));
    }
    /// A UNICODE_STRING at @p at whose text lives at at+0x20.
    GuestAddr us(GuestAddr at, std::string_view text) {
        for (usize i = 0; i < text.size(); ++i) (void)memory.write_u16(at + 0x20 + i * 2, static_cast<u8>(text[i]));
        (void)memory.write_u16(at + 0x20 + text.size() * 2, 0);
        (void)memory.write_u16(at, static_cast<u16>(text.size() * 2));
        (void)memory.write_u16(at + 2, static_cast<u16>(text.size() * 2 + 2));
        wr_ptr(at + ps(), at + 0x20);
        return at;
    }
    GuestAddr as(GuestAddr at, std::string_view text) {
        for (usize i = 0; i < text.size(); ++i) (void)memory.write_u8(at + 0x20 + i, static_cast<u8>(text[i]));
        (void)memory.write_u8(at + 0x20 + text.size(), 0);
        (void)memory.write_u16(at, static_cast<u16>(text.size()));
        (void)memory.write_u16(at + 2, static_cast<u16>(text.size() + 1));
        wr_ptr(at + ps(), at + 0x20);
        return at;
    }
    GuestAddr wz(GuestAddr at, std::string_view text) {
        for (usize i = 0; i < text.size(); ++i) (void)memory.write_u16(at + i * 2, static_cast<u8>(text[i]));
        (void)memory.write_u16(at + text.size() * 2, 0);
        return at;
    }
    std::string read_w(GuestAddr at, usize units) {
        std::string s;
        for (usize i = 0; i < units; ++i) s.push_back(static_cast<char>(memory.read_u16(at + i * 2).value()));
        return s;
    }
    std::string read_wz(GuestAddr at) {
        std::string s;
        for (usize i = 0; i < 4096; ++i) {
            const u16 c = memory.read_u16(at + i * 2).value();
            if (c == 0) break;
            s.push_back(static_cast<char>(c));
        }
        return s;
    }

    GuestAddr entry_of(GuestAddr base) { return pe::find_peb_loader_entry(memory, peb, x64, base); }
    long load_count(GuestAddr base) {
        const GuestAddr e = entry_of(base);
        if (e == 0) return -999;
        const auto& o = pe::ldr_entry_offsets(x64);
        const GuestAddr node = rd_ptr(e + o.ddag_node);
        return static_cast<i32>(memory.read_u32(node + o.ddag_load_count).value());
    }
    u32 entry_flags(GuestAddr base) {
        return memory.read_u32(entry_of(base) + pe::ldr_entry_offsets(x64).flags).value();
    }
    u16 obsolete_count(GuestAddr base) {
        return memory.read_u16(entry_of(base) + (x64 ? 0x6C : 0x38)).value();
    }

    /// The handle relation the probe prints for an output slot.
    std::string relation(GuestAddr h) {
        if (h == kSentinel) return "sentinel";
        if (h == 0) return "NULL";
        if (h == mod) return "ldrmod";
        if (h == k32) return "kernel32";
        if (h == kExeBase) return "exe";
        for (const auto& [name, base] : named) {
            if (h == base) return name;
        }
        return "other";
    }

    bool x64{true};
    std::optional<Oracle> oracle;
    std::filesystem::path root;
    capsule::Vfs vfs;
    GuestMemory memory;
    cpu::CpuState cpu;
    std::unique_ptr<ThunkRegistry> registry;
    std::unique_ptr<ModuleManager> modules;
    NtdllExtManager mgr;
    DllExports exports;
    std::unique_ptr<Marshaler> marshaler;
    GuestAddr peb{0};
    GuestAddr k32{0};
    GuestAddr mod{0};
    std::map<std::string, GuestAddr> named;
    std::string path_variable;
};

constexpr GuestAddr kNameUs = LdrModulesTest::kScratch;
constexpr GuestAddr kOut = LdrModulesTest::kScratch + 0x1000;
constexpr GuestAddr kBuf = LdrModulesTest::kScratch + 0x2000;
constexpr GuestAddr kName2 = LdrModulesTest::kScratch + 0x3000;
constexpr GuestAddr kData = LdrModulesTest::kScratch + 0x8000;  // no image here

}  // namespace

// =============================================================================
// Exports
// =============================================================================

TEST_P(LdrModulesTest, EveryNativeIsExportedWithTheSdkStdcallSize) {
    std::ifstream in(oracle_dir() / "ldr_modules_stdcall.x86.expected");
    usize rows = 0;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const usize at = line.find('@');
        ASSERT_NE(at, std::string::npos);
        const ExportEntry* e = find(line.substr(0, at));
        ASSERT_NE(e, nullptr) << line;
        EXPECT_EQ(e->stdcall_bytes, std::stoul(line.substr(at + 1))) << line;
        ++rows;
    }
    EXPECT_EQ(rows, 22u);
}

// =============================================================================
// LdrGetDllHandle / LdrGetDllHandleEx
// =============================================================================

TEST_P(LdrModulesTest, GetDllHandleNameFormsMatchWindows) {
    const std::vector<std::pair<const char*, std::string>> cases = {
        {"base", "ldrmod.dll"}, {"noext", "ldrmod"}, {"upper", "LDRMOD.DLL"},
        {"fullpath", "C:\\App\\ldrmod.dll"}, {"fullpath_slash", "C:/App/ldrmod.dll"},
        {"fullpath_dotdir", "C:\\App\\.\\ldrmod.dll"}, {"wrongdir", "C:\\NoSuchDir\\ldrmod.dll"},
        {"trailing_dot", "ldrmod.dll."}, {"noext_dot", "ldrmod."}, {"wrong_ext", "ldrmod.exe"},
        {"relative_sub", "sub\\ldrmod.dll"}, {"relative_dot", ".\\ldrmod.dll"},
        {"k32", "kernel32"}, {"k32_dll", "kernel32.dll"}, {"k32_upper", "KERNEL32.DLL"},
        {"k32_system32", "C:\\Windows\\System32\\kernel32.dll"},
        {"k32_syswow64", "C:\\Windows\\SysWOW64\\kernel32.dll"},
        {"exe_base", "ldr_modules_probe.exe"}, {"exe_noext", "ldr_modules_probe"},
        {"notloaded", "ldrmod_notloaded.dll"}, {"notloaded_noext", "ldrmod_notloaded"},
        {"notloaded_path", "C:\\NoSuchDir\\ldrmod_notloaded.dll"},
        {"empty", ""}, {"space", " "}, {"dot", "."},
    };
    for (const auto& [label, name] : cases) {
        wr_ptr(kOut, kSentinel);
        const long lc = load_count(mod);
        const u32 status = call("LdrGetDllHandle", {0, 0, us(kNameUs, name), kOut});
        const std::string key = std::string("GetDllHandle ") + label;
        EXPECT_EQ(status, oracle->status(key)) << label;
        EXPECT_EQ(relation(rd_ptr(kOut)), oracle->field(key, "h")) << label;
        EXPECT_EQ(load_count(mod) - lc, std::stol(oracle->field(key, "ldrmod_lc_delta"))) << label;
    }
    // fault 60: "ldrmod.dll..", "ldrmod.dll ", "ldrmod.DlL", " ldrmod.dll", "LdrMod".
    const char* more[] = {"ldrmod.dll..", "ldrmod.dll ", "ldrmod.DlL", " ldrmod.dll", "LdrMod"};
    for (int i = 0; i < 5; ++i) {
        wr_ptr(kOut, kSentinel);
        const u32 status = call("LdrGetDllHandle", {0, 0, us(kNameUs, more[i]), kOut});
        const std::string key = "fault 60 name" + std::to_string(i);
        EXPECT_EQ(status, oracle->status(key)) << more[i];
        EXPECT_EQ(relation(rd_ptr(kOut)), oracle->field(key, "h")) << more[i];
    }
}

TEST_P(LdrModulesTest, GetDllHandleValidatesTheNameAndOutput) {
    us(kNameUs, "ldrmod.dllXYZ");
    (void)memory.write_u16(kNameUs, 20);  // counted: "ldrmod.dll"
    wr_ptr(kOut, kSentinel);
    EXPECT_EQ(call("LdrGetDllHandle", {0, 0, kNameUs, kOut}), oracle->status("GetDllHandle counted"));
    EXPECT_EQ(relation(rd_ptr(kOut)), oracle->field("GetDllHandle counted", "h"));

    us(kNameUs, "kernel32.dll");
    (void)memory.write_u16(kNameUs, 3);
    wr_ptr(kOut, kSentinel);
    EXPECT_EQ(call("LdrGetDllHandle", {0, 0, kNameUs, kOut}), oracle->status("GetDllHandle odd_length"));
    EXPECT_EQ(relation(rd_ptr(kOut)), oracle->field("GetDllHandle odd_length", "h"));
    us(kNameUs, "kernel32.dll");
    (void)memory.write_u16(kNameUs + 2, 0);
    EXPECT_EQ(call("LdrGetDllHandle", {0, 0, kNameUs, kOut}), oracle->status("GetDllHandle max_zero"));

    // DllCharacteristics is not read and DllPath does not hide a loaded module.
    (void)memory.write_u32(kBuf, 0xFFFFFFFFu);
    wr_ptr(kOut, kSentinel);
    EXPECT_EQ(call("LdrGetDllHandle", {0, kBuf, us(kNameUs, "kernel32.dll"), kOut}),
              oracle->status("GetDllHandle charsff"));
    EXPECT_EQ(memory.read_u32(kBuf).value(), 0xFFFFFFFFu);
    EXPECT_EQ(call("LdrGetDllHandle", {wz(kName2, "C:\\NoSuchDir"), 0, kNameUs, kOut}),
              oracle->status("GetDllHandle dllpath"));
    EXPECT_EQ(call("LdrGetDllHandle", {0x801, 0, kNameUs, kOut}), oracle->status("GetDllHandle dllpath_flags"));

    // fault 0: NULL name faults; fault 1 / 2 / 3: NULL output is
    // STATUS_INVALID_PARAMETER, loaded or not; fault 30: NULL Buffer.
    EXPECT_EQ(oracle->field("fault 0", "code"), "0xc0000005");
    (void)call("LdrGetDllHandle", {0, 0, 0, kOut});
    EXPECT_TRUE(faulted());
    EXPECT_EQ(call("LdrGetDllHandle", {0, 0, us(kNameUs, "kernel32.dll"), 0}), oracle->status("fault 1"));
    EXPECT_EQ(call("LdrGetDllHandle", {0, 0, us(kNameUs, "ldrmod_notloaded.dll"), 0}), oracle->status("fault 2"));
    EXPECT_EQ(call("LdrGetDllHandleEx", {0, 0, 0, us(kNameUs, "kernel32.dll"), 0}), oracle->status("fault 3"));
    (void)memory.write_u16(kNameUs, 4);
    (void)memory.write_u16(kNameUs + 2, 4);
    wr_ptr(kNameUs + ps(), 0);
    wr_ptr(kOut, kSentinel);
    EXPECT_EQ(call("LdrGetDllHandle", {0, 0, kNameUs, kOut}), oracle->status("fault 30"));
    EXPECT_EQ(relation(rd_ptr(kOut)), oracle->field("fault 30", "h"));
    EXPECT_EQ(oracle->field("fault 44", "code"), "0xc0000005");
    (void)call("LdrGetDllHandleEx", {0, 0, 0, 0, kOut});
    EXPECT_TRUE(faulted());
}

TEST_P(LdrModulesTest, GetDllHandleExFlagsAndReferences) {
    const GuestAddr mod2 = modules->load_library("C:\\App\\ldrmod2.dll");
    ASSERT_NE(mod2, 0u);
    named["ldrmod2"] = mod2;
    for (const u32 flags : {0u, 1u, 2u, 3u, 4u, 8u, 0x80000000u}) {
        const GuestAddr target = flags == 2 ? mod2 : mod;
        const std::string key = [&] {
            char b[64];
            std::snprintf(b, sizeof b, "GetDllHandleEx flags=0x%x", flags);
            return std::string(b);
        }();
        wr_ptr(kOut, kSentinel);
        const long before = (flags & 2) ? load_count(target) : load_count(mod);
        const u32 status = call("LdrGetDllHandleEx",
                                {flags, 0, 0, us(kNameUs, flags == 2 ? "ldrmod2.dll" : "ldrmod.dll"), kOut});
        EXPECT_EQ(status, oracle->status(key)) << key;
        EXPECT_EQ(relation(rd_ptr(kOut)), oracle->field(key, "h")) << key;
        if (flags != 3) {  // the probe has no target for 1|2
            EXPECT_EQ(before, std::stol(oracle->field(key, "lc_before"))) << key;
            EXPECT_EQ(load_count(target), std::stol(oracle->field(key, "lc_after"))) << key;
        }
        if (flags == 0 && status == kSuccess) (void)call("LdrUnloadDll", {mod});
    }
    us(kNameUs, "ldrmod_notloaded.dll");
    EXPECT_EQ(call("LdrGetDllHandleEx", {0, 0, 0, kNameUs, kOut}), oracle->status("GetDllHandleEx notloaded"));
    EXPECT_EQ(call("LdrGetDllHandleEx", {0x10, 0, 0, kNameUs, kOut}),
              oracle->status("GetDllHandleEx notloaded_badflag"));
    // fault 59: 5 and 6 behave as 1 and 2; 7 and higher bits are invalid.
    for (const u32 flags : {7u, 0x10u, 0x20u, 0x40u}) {
        char key[64];
        std::snprintf(key, sizeof key, "fault 59 exflags=0x%x", flags);
        EXPECT_EQ(call("LdrGetDllHandleEx", {flags, 0, 0, us(kNameUs, "ldrmod.dll"), kOut}),
                  oracle->status(key));
    }

    // A pinned module: LoadCount -1; unload and further references change
    // nothing ("pinned *").
    EXPECT_EQ(load_count(mod2), std::stol(oracle->field("pinned ldrmod2", "lc")));
    EXPECT_EQ(call("LdrUnloadDll", {mod2}), oracle->status("pinned unload"));
    EXPECT_EQ(load_count(mod2), -1);
    EXPECT_EQ(call("LdrAddRefDll", {0, mod2}), oracle->status("pinned addref"));
    EXPECT_EQ(load_count(mod2), -1);
    // A startup module ("static unload kernel32"): the PEB image here.
    EXPECT_EQ(call("LdrUnloadDll", {kExeBase}), oracle->status("static unload kernel32"));
    EXPECT_EQ(load_count(kExeBase), -1);
}

// =============================================================================
// LdrGetDllHandleByMapping / ByName / LdrGetDllFullName
// =============================================================================

TEST_P(LdrModulesTest, GetDllHandleByMapping) {
    long lc = load_count(mod);
    wr_ptr(kOut, kSentinel);
    EXPECT_EQ(call("LdrGetDllHandleByMapping", {mod, kOut}), oracle->status("ByMapping base"));
    EXPECT_EQ(relation(rd_ptr(kOut)), oracle->field("ByMapping base", "h"));
    EXPECT_EQ(load_count(mod) - lc, std::stol(oracle->field("ByMapping base", "lc_delta")));
    wr_ptr(kOut, kSentinel);
    EXPECT_EQ(call("LdrGetDllHandleByMapping", {mod + 0x1000, kOut}), oracle->status("ByMapping inside"));
    EXPECT_EQ(relation(rd_ptr(kOut)), oracle->field("ByMapping inside", "h"));
    EXPECT_EQ(call("LdrGetDllHandleByMapping", {kData, kOut}), oracle->status("ByMapping heap"));
    EXPECT_EQ(call("LdrGetDllHandleByMapping", {k32, kOut}), oracle->status("ByMapping k32"));
    EXPECT_EQ(relation(rd_ptr(kOut)), oracle->field("ByMapping k32", "h"));
    const GuestAddr res = modules->load_as_data_file("C:\\App\\ldrmod_res.dll", 0x20);
    ASSERT_NE(res, 0u);
    EXPECT_EQ(res & 3, std::stoul(oracle->field("ByMapping image_resource", "tag")));
    wr_ptr(kOut, kSentinel);
    EXPECT_EQ(call("LdrGetDllHandleByMapping", {res & ~GuestAddr{3}, kOut}),
              oracle->status("ByMapping image_resource"));
    EXPECT_EQ(relation(rd_ptr(kOut)), oracle->field("ByMapping image_resource", "h"));
    // An image-resource mapping is no module for the export lookup either.
    wr_ptr(kOut, kSentinel);
    EXPECT_EQ(call("LdrGetProcedureAddress", {res, as(kName2, "ProbeFunc"), 0, kOut}),
              oracle->status("GPA image_resource_tagged"));
    EXPECT_EQ(relation(rd_ptr(kOut)), oracle->field("GPA image_resource_tagged", "p"));
    // fault 32: NULL; fault 56: unmapped; fault 4: NULL output.
    EXPECT_EQ(call("LdrGetDllHandleByMapping", {0, kOut}), oracle->status("fault 32"));
    EXPECT_EQ(oracle->field("fault 56", "code"), "0xc0000005");
    (void)call("LdrGetDllHandleByMapping", {0x01200000, kOut});
    EXPECT_TRUE(faulted());
    (void)call("LdrGetDllHandleByMapping", {mod, 0});
    EXPECT_TRUE(faulted());
}

TEST_P(LdrModulesTest, GetDllHandleByName) {
    struct Case { const char* label; const char* base; const char* full; };
    const Case cases[] = {
        {"base", "ldrmod.dll", nullptr}, {"base_upper", "LDRMOD.DLL", nullptr},
        {"base_noext", "ldrmod", nullptr}, {"base_is_fullpath", "C:\\App\\ldrmod.dll", nullptr},
        {"full", nullptr, "C:\\App\\ldrmod.dll"}, {"full_upper", nullptr, "C:\\APP\\LDRMOD.DLL"},
        {"full_is_base", nullptr, "ldrmod.dll"}, {"full_wrongdir", nullptr, "C:\\NoSuchDir\\ldrmod.dll"},
        {"both", "ldrmod.dll", "C:\\App\\ldrmod.dll"},
        {"both_mismatch_full", "ldrmod.dll", "C:\\NoSuchDir\\ldrmod.dll"},
        {"both_mismatch_base", "kernel32.dll", "C:\\App\\ldrmod.dll"},
        {"k32_noext", "kernel32", nullptr}, {"notloaded", "ldrmod_notloaded.dll", nullptr},
        {"empty", "", nullptr},
    };
    for (const Case& c : cases) {
        const std::string key = std::string("ByName ") + c.label;
        wr_ptr(kOut, kSentinel);
        const long lc = load_count(mod);
        const u32 status = call("LdrGetDllHandleByName",
                                {c.base ? us(kNameUs, c.base) : 0, c.full ? us(kName2, c.full) : 0, kOut});
        EXPECT_EQ(status, oracle->status(key)) << key;
        EXPECT_EQ(relation(rd_ptr(kOut)), oracle->field(key, "h")) << key;
        EXPECT_EQ(load_count(mod) - lc, std::stol(oracle->field(key, "lc_delta"))) << key;
    }
    // fault 38 / 45: no name at all faults; fault 5: NULL output faults.
    (void)call("LdrGetDllHandleByName", {0, 0, kOut});
    EXPECT_TRUE(faulted());
    (void)call("LdrGetDllHandleByName", {us(kNameUs, "ldrmod.dll"), 0, 0});
    EXPECT_TRUE(faulted());
}

TEST_P(LdrModulesTest, GetDllFullNameCopiesLikeTheLoader) {
    const std::string path = "C:\\App\\ldrmod.dll";
    const auto set_us = [&](u16 length, u16 maximum, GuestAddr buffer) {
        (void)memory.write_u16(kNameUs, length);
        (void)memory.write_u16(kNameUs + 2, maximum);
        wr_ptr(kNameUs + ps(), buffer);
        for (u32 i = 0; i < 0x400; i += 2) (void)memory.write_u16(kBuf + i, 0xCCCC);
    };
    set_us(0x77, 520, kBuf);
    EXPECT_EQ(call("LdrGetDllFullName", {mod, kNameUs}), oracle->status("FullName mod"));
    EXPECT_EQ(memory.read_u16(kNameUs).value(), path.size() * 2);
    EXPECT_EQ(read_w(kBuf, path.size()), path);
    EXPECT_EQ(memory.read_u16(kBuf + path.size() * 2).value(),
              oracle->field("FullName mod", "nul") == "1" ? 0u : 0xCCCCu);
    const u16 full = static_cast<u16>(path.size() * 2);
    set_us(0x77, full, kBuf);
    EXPECT_EQ(call("LdrGetDllFullName", {mod, kNameUs}), oracle->status("FullName exact_no_nul"));
    EXPECT_EQ(memory.read_u16(kBuf + full).value(), 0xCCCCu);  // at_len=0xcccc
    set_us(0x77, full + 2, kBuf);
    EXPECT_EQ(call("LdrGetDllFullName", {mod, kNameUs}), oracle->status("FullName exact_nul"));
    EXPECT_EQ(memory.read_u16(kBuf + full).value(), 0u);
    set_us(0x77, 10, kBuf);
    EXPECT_EQ(call("LdrGetDllFullName", {mod, kNameUs}), oracle->status("FullName small"));
    EXPECT_EQ(memory.read_u16(kNameUs).value(), std::stoul(oracle->field("FullName small", "len")));
    EXPECT_EQ(memory.read_u16(kBuf).value(), 'C');  // first=0x43
    set_us(0x77, 0, 0);
    EXPECT_EQ(call("LdrGetDllFullName", {mod, kNameUs}), oracle->status("FullName nullbuf"));
    EXPECT_EQ(memory.read_u16(kNameUs).value(), std::stoul(oracle->field("FullName nullbuf", "len")));
    set_us(0, 520, kBuf);
    EXPECT_EQ(call("LdrGetDllFullName", {mod + 0x1000, kNameUs}), oracle->status("FullName inside"));
    set_us(0x77, 520, kBuf);
    EXPECT_EQ(call("LdrGetDllFullName", {kData, kNameUs}), oracle->status("FullName heap"));
    EXPECT_EQ(memory.read_u16(kNameUs).value(), std::stoul(oracle->field("FullName heap", "len")));
    // fault 33: NULL is the process image; fault 29: garbage; fault 6: NULL string.
    set_us(0, 520, kBuf);
    EXPECT_EQ(call("LdrGetDllFullName", {0, kNameUs}), oracle->status("fault 33"));
    EXPECT_EQ(read_w(kBuf, memory.read_u16(kNameUs).value() / 2), "C:\\App\\ldr_modules_probe.exe");
    EXPECT_EQ(call("LdrGetDllFullName", {0x10000, kNameUs}), oracle->status("fault 29"));
    (void)call("LdrGetDllFullName", {k32, 0});
    EXPECT_TRUE(faulted());
}

// =============================================================================
// LdrAddRefDll / LdrUnloadDll
// =============================================================================

TEST_P(LdrModulesTest, AddRefAndUnloadFollowTheLoadCount) {
    GuestAddr m3 = modules->load_library("C:\\App\\ldrmod3.dll");
    ASSERT_NE(m3, 0u);
    const auto step = [&](const char* label, const char* api, std::initializer_list<u64> args) {
        const std::string l = oracle->line(label);
        const long before = load_count(m3);
        EXPECT_EQ(call(api, args), oracle->status(label)) << label;
        const usize lc_at = l.find(" lc ");
        if (lc_at != std::string::npos) {
            long ob = 0, oa = 0;
            ASSERT_EQ(std::sscanf(l.c_str() + lc_at, " lc %ld->%ld", &ob, &oa), 2) << l;
            EXPECT_EQ(before, ob) << label;
            EXPECT_EQ(load_count(m3), oa) << label;
        }
    };
    step("AddRef 0", "LdrAddRefDll", {0, m3});
    step("AddRef 2", "LdrAddRefDll", {2, m3});
    step("AddRef 80000000", "LdrAddRefDll", {0x80000000u, m3});
    step("AddRef inside", "LdrAddRefDll", {0, m3 + 0x1000});
    EXPECT_EQ(call("LdrAddRefDll", {0, kData}), oracle->status("AddRef heap"));
    EXPECT_EQ(call("LdrAddRefDll", {2, kData}), oracle->status("AddRef heap_badflag"));
    EXPECT_EQ(call("LdrUnloadDll", {kData}), oracle->status("Unload heap"));
    step("Unload inside", "LdrUnloadDll", {m3 + 0x1000});
    step("Unload 1", "LdrUnloadDll", {m3});
    EXPECT_EQ(call("LdrUnloadDll", {m3}), oracle->status("Unload 2"));
    wr_ptr(kOut, kSentinel);
    EXPECT_NE(call("LdrGetDllHandle", {0, 0, us(kNameUs, "ldrmod3.dll"), kOut}), kSuccess);  // still=0
    EXPECT_EQ(call("LdrUnloadDll", {m3}), oracle->status("Unload after_free"));
    EXPECT_EQ(call("LdrAddRefDll", {0, m3}), oracle->status("AddRef after_free"));
    // fault 34 / 35 / 27 / 26: NULL and garbage are no module.
    EXPECT_EQ(call("LdrUnloadDll", {0}), oracle->status("fault 34"));
    EXPECT_EQ(call("LdrAddRefDll", {0, 0}), oracle->status("fault 35"));
    EXPECT_EQ(call("LdrUnloadDll", {0x10000}), oracle->status("fault 27"));

    // Pin through LdrAddRefDll: LoadCount -1 and ObsoleteLoadCount 0xFFFF.
    m3 = modules->load_library("C:\\App\\ldrmod3.dll");
    ASSERT_NE(m3, 0u);
    step("AddRef pin", "LdrAddRefDll", {1, m3});
    EXPECT_EQ(obsolete_count(m3), std::stoul(oracle->field("AddRef pin", "obsolete")));
    EXPECT_EQ(call("LdrUnloadDll", {m3}), oracle->status("Unload pinned1"));
    EXPECT_EQ(call("LdrUnloadDll", {m3}), oracle->status("Unload pinned2"));
    EXPECT_EQ(load_count(m3), std::stol(oracle->field("Unload pinned2", "lc")));
    EXPECT_EQ(call("LdrAddRefDll", {3, m3}), oracle->status("AddRef pin_flags3"));

    // LdrLoadDll of a loaded module is one more reference.
    const long before = load_count(mod);
    wr_ptr(kOut, kSentinel);
    EXPECT_EQ(call("LdrLoadDll", {0, 0, us(kNameUs, "ldrmod.dll"), kOut}), oracle->status("LoadDll loaded"));
    EXPECT_EQ(rd_ptr(kOut), mod);
    EXPECT_EQ(load_count(mod), before + 1);
}

// =============================================================================
// LdrFindEntryForAddress / LdrEnumerateLoadedModules
// =============================================================================

TEST_P(LdrModulesTest, FindEntryForAddressReturnsThePebEntry) {
    const GuestAddr entry = entry_of(mod);
    ASSERT_NE(entry, 0u);
    const u32 size = memory.read_u32(entry + pe::ldr_entry_offsets(x64).size_of_image).value();
    for (const auto& [label, address] : std::vector<std::pair<const char*, GuestAddr>>{
             {"base", mod}, {"inside", mod + 0x1000}, {"last", mod + size - 1}, {"end", mod + size},
             {"heap", kData}}) {
        const std::string key = std::string("FindEntry ") + label;
        wr_ptr(kOut, kSentinel);
        EXPECT_EQ(call("LdrFindEntryForAddress", {address, kOut}), oracle->status(key)) << key;
        const std::string l = oracle->line(key);
        if (l.find("is_peb_entry=1") != std::string::npos) EXPECT_EQ(rd_ptr(kOut), entry) << key;
        if (l.find("e=sentinel") != std::string::npos) EXPECT_EQ(rd_ptr(kOut), kSentinel) << key;
    }
    EXPECT_EQ(call("LdrFindEntryForAddress", {0, kOut}), oracle->status("fault 37"));
    (void)call("LdrFindEntryForAddress", {mod, 0});
    EXPECT_TRUE(faulted());  // fault 7
}

TEST_P(LdrModulesTest, EnumerateLoadedModulesWalksTheLoadOrderList) {
    std::vector<GuestAddr> seen;
    GuestAddr seen_context = 0;
    usize stop_at = 0;
    bool initial_stop_nonzero = false;
    modules->set_guest_call([&](GuestAddr fn, const u64* args, usize count, bool b64) -> u64 {
        EXPECT_EQ(fn, 0x5000u);
        EXPECT_EQ(count, 3u);
        EXPECT_EQ(b64, x64);
        seen.push_back(args[0]);
        seen_context = args[1];
        if (memory.read_u8(args[2]).value() != 0) initial_stop_nonzero = true;
        if (seen.size() == stop_at) (void)memory.write_u8(args[2], 1);
        return 0;
    });
    // The PEB list, in order.
    std::vector<GuestAddr> list;
    const auto& o = pe::ldr_entry_offsets(x64);
    const GuestAddr head = rd_ptr(peb + o.peb_ldr) + o.load_order_head;
    for (GuestAddr l = rd_ptr(head); l != head; l = rd_ptr(l)) list.push_back(l);
    ASSERT_GE(list.size(), 3u);

    EXPECT_EQ(call("LdrEnumerateLoadedModules", {0, 0x5000, 0xABC0}), oracle->status("Enum all"));
    EXPECT_EQ(seen, list);  // load_order=1, calls == peb_count
    EXPECT_EQ(seen_context, 0xABC0u);
    EXPECT_FALSE(initial_stop_nonzero);
    for (const auto& [label, n] : {std::pair{"Enum stop2", 2u}, std::pair{"Enum stop1", 1u}}) {
        seen.clear();
        stop_at = n;
        EXPECT_EQ(call("LdrEnumerateLoadedModules", {0, 0x5000, 0}), oracle->status(label));
        EXPECT_EQ(seen.size(), std::stoul(oracle->field(label, "calls")));
    }
    seen.clear();
    EXPECT_EQ(call("LdrEnumerateLoadedModules", {2, 0x5000, 0}), oracle->status("Enum flags2"));
    EXPECT_EQ(call("LdrEnumerateLoadedModules", {0x80000000u, 0x5000, 0}),
              oracle->status("Enum flags80000000"));
    EXPECT_EQ(call("LdrEnumerateLoadedModules", {0, 0, 0}), oracle->status("fault 8"));
    EXPECT_TRUE(seen.empty());
}

// =============================================================================
// LdrDisableThreadCalloutsForDll
// =============================================================================

TEST_P(LdrModulesTest, DisableThreadCallouts) {
    constexpr u32 kDontCallForThreads = 0x00040000u;
    u32 before = entry_flags(mod);
    EXPECT_EQ(call("LdrDisableThreadCalloutsForDll", {mod}), oracle->status("Disable ldrmod"));
    EXPECT_EQ(entry_flags(mod) & ~before,
              std::stoul(oracle->field("Disable ldrmod", "flags_added"), nullptr, 16));
    EXPECT_EQ(entry_flags(mod) & kDontCallForThreads, kDontCallForThreads);
    EXPECT_EQ(call("LdrDisableThreadCalloutsForDll", {mod}), oracle->status("Disable ldrmod again"));

    modules->set_guest_call([](GuestAddr, const u64*, usize, bool) -> u64 { return 1; });
    const GuestAddr tls = modules->load_library("C:\\App\\ldrmod_tls.dll");
    ASSERT_NE(tls, 0u);
    before = entry_flags(tls);
    EXPECT_EQ(call("LdrDisableThreadCalloutsForDll", {tls}), oracle->status("Disable tls"));
    EXPECT_EQ(entry_flags(tls) & ~before,
              std::stoul(oracle->field("Disable tls", "flags_added"), nullptr, 16));
    EXPECT_FALSE(modules->get_module_info_by_handle(tls)->thread_notifications_disabled);
    EXPECT_EQ(call("LdrDisableThreadCalloutsForDll", {mod + 0x1000}), oracle->status("Disable inside"));
    EXPECT_EQ(call("LdrDisableThreadCalloutsForDll", {kData}), oracle->status("Disable heap"));
    EXPECT_EQ(call("LdrDisableThreadCalloutsForDll", {0}), oracle->status("fault 36"));
}

// =============================================================================
// LdrGetProcedureAddress / Ex / ForCaller
// =============================================================================

TEST_P(LdrModulesTest, GetProcedureAddressStatuses) {
    const GuestAddr exp = modules->load_library("ldrexp.dll");
    ASSERT_NE(exp, 0u);
    const GuestAddr probe_func = modules->get_proc_address(exp, "ProbeFunc");
    ASSERT_NE(probe_func, 0u);
    const auto gpa = [&](const char* label, GuestAddr module, const char* name, int length, u32 ordinal) {
        GuestAddr as_at = 0;
        if (name != nullptr) {
            as_at = as(kNameUs, name);
            if (length >= 0) (void)memory.write_u16(kNameUs, static_cast<u16>(length));
        }
        wr_ptr(kOut, kSentinel);
        const std::string key = std::string("GPA ") + label;
        EXPECT_EQ(call("LdrGetProcedureAddress", {module, as_at, ordinal, kOut}), oracle->status(key)) << key;
        const std::string p = oracle->field(key, "p");
        if (p == "NULL") EXPECT_EQ(rd_ptr(kOut), 0u) << key;
        else EXPECT_NE(rd_ptr(kOut), 0u) << key;
        if (p == "ProbeFunc") EXPECT_EQ(rd_ptr(kOut), probe_func) << key;
    };
    gpa("name", exp, "ProbeFunc", -1, 0);
    gpa("name_missing", exp, "NoSuchExport", -1, 0);
    gpa("name_case", exp, "probefunc", -1, 0);
    gpa("name_counted", exp, "ProbeFuncXYZ", 9, 0);
    gpa("name_empty", exp, "", -1, 0);
    gpa("name_empty_ord1", exp, "", -1, 1);
    gpa("name_missing_ord1", exp, "NoSuchExport", -1, 1);
    gpa("ord1", exp, nullptr, 0, 1);
    gpa("ord6", exp, nullptr, 0, 6);
    gpa("ord0", exp, nullptr, 0, 0);
    gpa("ord100", exp, nullptr, 0, 100);
    gpa("ord10001", exp, nullptr, 0, 0x10001);
    gpa("inside", mod + 0x1000, "ProbeFunc", -1, 0);
    gpa("exe_missing", kExeBase, "NoSuchExport", -1, 0);
    // name_and_ord: the name wins over the ordinal.
    wr_ptr(kOut, kSentinel);
    EXPECT_EQ(call("LdrGetProcedureAddress", {exp, as(kNameUs, "ProbeOther"), 1, kOut}),
              oracle->status("GPA name_and_ord"));
    EXPECT_EQ(rd_ptr(kOut), modules->get_proc_address(exp, "ProbeOther"));
    // ord5_noname: an ordinal-only export.
    EXPECT_EQ(call("LdrGetProcedureAddress", {exp, 0, 5, kOut}), oracle->status("GPA ord5_noname"));
    EXPECT_NE(rd_ptr(kOut), 0u);

    // fault 18 / 19 / 41: NULL and garbage handles leave NULL; 17 / 20:
    // NULL output faults; 31: a NULL Buffer with a length faults; 42: ord 0.
    for (const auto& [label, h] : {std::pair{"fault 18", GuestAddr{0}}, std::pair{"fault 19", GuestAddr{0x10000}}}) {
        wr_ptr(kOut, kSentinel);
        EXPECT_EQ(call("LdrGetProcedureAddress", {h, as(kNameUs, "ProbeFunc"), 0, kOut}), oracle->status(label));
        EXPECT_EQ(rd_ptr(kOut), 0u);
    }
    EXPECT_EQ(call("LdrGetProcedureAddressEx", {0, as(kNameUs, "ProbeFunc"), 0, kOut, 0}),
              oracle->status("fault 41"));
    (void)call("LdrGetProcedureAddress", {exp, as(kNameUs, "ProbeFunc"), 0, 0});
    EXPECT_TRUE(faulted());
    (void)call("LdrGetProcedureAddressEx", {exp, as(kNameUs, "ProbeFunc"), 0, 0, 0});
    EXPECT_TRUE(faulted());
    (void)memory.write_u16(kNameUs, 4);
    wr_ptr(kNameUs + ps(), 0);
    (void)call("LdrGetProcedureAddress", {exp, kNameUs, 0, kOut});
    EXPECT_TRUE(faulted());
    EXPECT_EQ(call("LdrGetProcedureAddress", {k32, 0, 0, kOut}), oracle->status("fault 42"));

    // Ex: every flag value; ForCaller: any caller slot.
    for (const u32 flags : {0u, 1u, 2u, 4u, 0x80000000u}) {
        char key[64];
        std::snprintf(key, sizeof key, "GPAEx flags=0x%x", flags);
        wr_ptr(kOut, kSentinel);
        EXPECT_EQ(call("LdrGetProcedureAddressEx", {exp, as(kNameUs, "ProbeFunc"), 0, kOut, flags}),
                  oracle->status(key));
        EXPECT_EQ(rd_ptr(kOut), probe_func);
        std::snprintf(key, sizeof key, "GPAFC flags=0x%x", flags);
        wr_ptr(kBuf, 0x401000);
        EXPECT_EQ(call("LdrGetProcedureAddressForCaller",
                       {exp, as(kNameUs, "ProbeFunc"), 0, kOut, flags, kBuf}),
                  oracle->status(key));
        EXPECT_EQ(rd_ptr(kOut), probe_func);
    }
    EXPECT_EQ(call("LdrGetProcedureAddressEx", {exp, as(kNameUs, "NoSuchExport"), 0, kOut, 0}),
              oracle->status("GPAEx missing"));
    EXPECT_EQ(call("LdrGetProcedureAddressEx", {exp, 0, 6, kOut, 0}), oracle->status("GPAEx ord6"));
    EXPECT_EQ(call("LdrGetProcedureAddressForCaller", {exp, as(kNameUs, "ProbeFunc"), 0, kOut, 0, 0}),
              oracle->status("GPAFC nullcb"));
    EXPECT_EQ(call("LdrGetProcedureAddressForCaller", {exp, as(kNameUs, "ProbeFunc"), 0, kOut, 0, 0x10}),
              oracle->status("fault 43"));
    EXPECT_EQ(call("LdrGetProcedureAddressForCaller", {exp, 0, 1, kOut, 0, kBuf}), oracle->status("GPAFC ord1"));
}

// =============================================================================
// LdrQueryProcessModuleInformation
// =============================================================================

TEST_P(LdrModulesTest, QueryProcessModuleInformationLayoutAndSizes) {
    const u32 header = std::stoul(oracle->field("Query layout", "first"));
    const u32 record = std::stoul(oracle->field("Query layout", "entry_size"));
    EXPECT_EQ(header, ps());
    const auto& o = pe::ldr_entry_offsets(x64);
    std::vector<GuestAddr> list;
    const GuestAddr head = rd_ptr(peb + o.peb_ldr) + o.load_order_head;
    for (GuestAddr l = rd_ptr(head); l != head; l = rd_ptr(l)) list.push_back(l);
    const u32 n = static_cast<u32>(list.size());
    const u32 need = header + n * record;
    const auto fill = [&](u8 v) {
        for (u32 i = 0; i < need + 0x200; ++i) (void)memory.write_u8(kData + i, v);
    };

    // fault 48 / size0 / size4: STATUS_INFO_LENGTH_MISMATCH, ReturnedSize
    // always the full size, NumberOfModules written once the header fits.
    (void)memory.write_u32(kOut, 0x1234);
    EXPECT_EQ(call("LdrQueryProcessModuleInformation", {0, 0, kOut}), oracle->status("fault 48"));
    EXPECT_EQ(memory.read_u32(kOut).value(), need);
    fill(0xCC);
    EXPECT_EQ(call("LdrQueryProcessModuleInformation", {kData, 4, kOut}), oracle->status("Query size4"));
    EXPECT_EQ(memory.read_u32(kData).value(),
              std::stoul(oracle->field("Query size4", "count_field"), nullptr, 16));
    // fault 57: hdr+record-1 -> count 0, nothing filled; hdr+record -> the
    // total count, one record.
    fill(0xCC);
    EXPECT_EQ(call("LdrQueryProcessModuleInformation", {kData, header + record - 1, kOut}),
              oracle->status("Query size0"));
    EXPECT_EQ(memory.read_u32(kData).value(), 0u);
    EXPECT_EQ(memory.read_u32(kData + header + 3 * ps()).value(), 0xCCCCCCCCu);
    fill(0xCC);
    EXPECT_EQ(call("LdrQueryProcessModuleInformation", {kData, header + record, kOut}),
              oracle->status("Query size0"));
    EXPECT_EQ(memory.read_u32(kData).value(), n);
    EXPECT_NE(memory.read_u32(kData + header + 3 * ps()).value(), 0xCCCCCCCCu);
    EXPECT_EQ(memory.read_u32(kData + header + record + 3 * ps()).value(), 0xCCCCCCCCu);

    // Exact size, 0xCC-filled: success; Section, MappedBase and
    // LoadOrderIndex untouched, InitOrderIndex added to ("Query ccfill").
    fill(0xCC);
    EXPECT_EQ(call("LdrQueryProcessModuleInformation", {kData, need, 0}), oracle->status("Query exact"));
    EXPECT_EQ(memory.read_u32(kData).value(), n);
    const GuestAddr ih = rd_ptr(peb + o.peb_ldr) + o.init_order_head;
    std::vector<GuestAddr> init;
    for (GuestAddr l = rd_ptr(ih); l != ih; l = rd_ptr(l)) init.push_back(l - o.init_links);
    for (u32 i = 0; i < n; ++i) {
        const GuestAddr r = kData + header + i * record;
        const GuestAddr e = list[i];
        EXPECT_EQ(rd_ptr(r), x64 ? 0xCCCCCCCCCCCCCCCCull : 0xCCCCCCCCull);           // Section
        EXPECT_EQ(rd_ptr(r + ps()), x64 ? 0xCCCCCCCCCCCCCCCCull : 0xCCCCCCCCull);    // MappedBase
        EXPECT_EQ(rd_ptr(r + 2 * ps()), rd_ptr(e + o.dll_base));
        EXPECT_EQ(memory.read_u32(r + 3 * ps()).value(), memory.read_u32(e + o.size_of_image).value());
        EXPECT_EQ(memory.read_u32(r + 3 * ps() + 4).value(), memory.read_u32(e + o.flags).value());
        EXPECT_EQ(memory.read_u16(r + 3 * ps() + 8).value(), 0xCCCCu);              // LoadOrderIndex
        const auto pos = std::find(init.begin(), init.end(), e);
        const u16 steps = static_cast<u16>(pos == init.end() ? init.size() : (pos - init.begin()) + 1);
        EXPECT_EQ(memory.read_u16(r + 3 * ps() + 10).value(), static_cast<u16>(0xCCCC + steps));
        EXPECT_EQ(memory.read_u16(r + 3 * ps() + 12).value(),
                  static_cast<u16>(memory.read_u32(rd_ptr(e + o.ddag_node) + o.ddag_load_count).value()));
        const u16 offset = memory.read_u16(r + 3 * ps() + 14).value();
        std::string full;
        for (u32 k = 0; k < 256; ++k) {
            const u8 c = memory.read_u8(r + 3 * ps() + 16 + k).value();
            if (c == 0) break;
            full.push_back(static_cast<char>(c));
        }
        EXPECT_EQ(full.substr(0, offset).back(), '\\');
        EXPECT_EQ(rd_ptr(e + o.dll_base) == kExeBase, full == "C:\\App\\ldr_modules_probe.exe");
    }
    // The oracle: the image is first, its InitOrderIndex the init list length.
    EXPECT_EQ(oracle->field("Query mod 0", "image"), "exe");
    EXPECT_EQ(rd_ptr(kData + header + 2 * ps()), kExeBase);

    // fault 22: a NULL buffer with a size faults; fault 23: ReturnedSize optional.
    (void)call("LdrQueryProcessModuleInformation", {0, 0x10000, kOut});
    EXPECT_TRUE(faulted());
    EXPECT_EQ(call("LdrQueryProcessModuleInformation", {kData, need + 0x100, 0}), oracle->status("fault 23"));
}

// =============================================================================
// LdrLoadDll
// =============================================================================

TEST_P(LdrModulesTest, LoadDllStatusesAndSearchPath) {
    const auto load = [&](const char* label, u64 path, u64 chars, const char* name) {
        wr_ptr(kOut, kSentinel);
        const std::string key = std::string("LoadDll ") + label;
        EXPECT_EQ(call("LdrLoadDll", {path, chars, us(kNameUs, name), kOut}), oracle->status(key)) << key;
        const bool loaded = oracle->field(key, "loaded") == "1";
        if (!loaded) EXPECT_EQ(rd_ptr(kOut), kSentinel) << key;
        else EXPECT_NE(rd_ptr(kOut), kSentinel) << key;
        return rd_ptr(kOut);
    };
    load("notfound", 0, 0, "ldrmod_nosuch.dll");
    load("notfound_path", 0, 0, "C:\\NoSuchDir\\ldrmod_nosuch.dll");
    load("notfound_noext", 0, 0, "ldrmod_nosuch");
    load("bad_image", 0, 0, "C:\\App\\bad.dll");
    load("empty", 0, 0, "");
    EXPECT_EQ(load("exe_self", 0, 0, "C:\\App\\ldr_modules_probe.exe"), kExeBase);
    const GuestAddr sub = load("searchpath_sub", wz(kBuf, "C:\\App\\sub"), 0, "ldrsub.dll");
    EXPECT_EQ(*modules->module_path(sub), "C:\\App\\sub\\ldrsub.dll");
    load("searchpath_multi", wz(kBuf, "C:\\NoSuchDir;C:\\App\\sub"), 0, "ldrsub2.dll");
    load("searchpath_flags_sys32", 0x800 | 1, 0, "ldrsub3.dll");

    // IMAGE_FILE_EXECUTABLE_IMAGE: no entry-point call; the value stays.
    (void)memory.write_u32(kName2, 2);
    bool entry_called = false;
    modules->set_guest_call([&](GuestAddr, const u64*, usize, bool) -> u64 {
        entry_called = true;
        return 1;
    });
    write_test_file(root / "App" / "ldrmod_dr_tls.dll", build_static_tls_test_dll(x64));
    wr_ptr(kOut, kSentinel);
    EXPECT_EQ(call("LdrLoadDll", {0, kName2, us(kNameUs, "C:\\App\\ldrmod_dr_tls.dll"), kOut}),
              oracle->status("LoadDll chars_exec_image"));
    EXPECT_EQ(memory.read_u32(kName2).value(),
              std::stoul(oracle->value_after("LoadDll chars_exec_image chars_after="), nullptr, 16));
    EXPECT_FALSE(entry_called);

    // DllMain returning FALSE: STATUS_DLL_INIT_FAILED, nothing left loaded.
    modules->set_guest_call([](GuestAddr, const u64*, usize, bool) -> u64 { return 0; });
    write_test_file(root / "App" / "ldrmod_fail.dll", build_static_tls_test_dll(x64));
    wr_ptr(kOut, kSentinel);
    EXPECT_EQ(call("LdrLoadDll", {0, 0, us(kNameUs, "C:\\App\\ldrmod_fail.dll"), kOut}),
              oracle->status("LoadDll init_fail"));
    EXPECT_EQ(rd_ptr(kOut), kSentinel);

    // fault 61: wrong machine, an MZ stub; fault 62: an explicit path does
    // not hide a loaded module but is the only place an unloaded one is found.
    wr_ptr(kOut, kSentinel);
    EXPECT_EQ(call("LdrLoadDll", {0, 0, us(kNameUs, "C:\\App\\otherarch.dll"), kOut}),
              oracle->status("fault 61 wrong_arch"));
    EXPECT_EQ(call("LdrLoadDll", {0, 0, us(kNameUs, "C:\\App\\badmz.dll"), kOut}),
              oracle->status("fault 61 bad_mz"));
    EXPECT_EQ(call("LdrLoadDll", {wz(kBuf, "C:\\NoSuchDir"), 0, us(kNameUs, "kernel32.dll"), kOut}),
              oracle->status("fault 62 k32_badpath"));
    EXPECT_EQ(rd_ptr(kOut), k32);
    EXPECT_EQ(call("LdrLoadDll", {wz(kBuf, "C:\\NoSuchDir"), 0, us(kNameUs, "ldrmod.dll"), kOut}),
              oracle->status("fault 62 loaded_badpath"));
    EXPECT_EQ(call("LdrLoadDll", {wz(kBuf, "C:\\NoSuchDir"), 0, us(kNameUs, "ldrexp.dll"), kOut}),
              oracle->status("fault 62 version_badpath"));
    // fault 24 / 25: NULL name or handle pointer faults.
    (void)call("LdrLoadDll", {0, 0, 0, kOut});
    EXPECT_TRUE(faulted());
    (void)call("LdrLoadDll", {0, 0, us(kNameUs, "kernel32.dll"), 0});
    EXPECT_TRUE(faulted());
}

// =============================================================================
// DLL directories, default directories and LdrGetDllPath
// =============================================================================

TEST_P(LdrModulesTest, DllDirectoryGetAndSet) {
    const auto set_us = [&](u16 length, u16 maximum, GuestAddr buffer) {
        (void)memory.write_u16(kNameUs, length);
        (void)memory.write_u16(kNameUs + 2, maximum);
        wr_ptr(kNameUs + ps(), buffer);
        for (u32 i = 0; i < 0x400; i += 2) (void)memory.write_u16(kBuf + i, 0xCCCC);
    };
    set_us(0x77, 520, kBuf);
    EXPECT_EQ(call("LdrGetDllDirectory", {kNameUs}), oracle->status("GetDir initial"));
    EXPECT_EQ(memory.read_u16(kNameUs).value(), 0u);
    EXPECT_EQ(memory.read_u16(kBuf).value(), 0u);
    const std::string dir = "C:\\App\\sub";
    EXPECT_EQ(call("LdrSetDllDirectory", {us(kName2, dir)}), oracle->status("SetDir sub"));
    set_us(0x77, 520, kBuf);
    EXPECT_EQ(call("LdrGetDllDirectory", {kNameUs}), oracle->status("GetDir after"));
    EXPECT_EQ(memory.read_u16(kNameUs).value(), dir.size() * 2);
    EXPECT_EQ(read_wz(kBuf), dir);
    set_us(0x77, static_cast<u16>(dir.size() * 2), kBuf);
    EXPECT_EQ(call("LdrGetDllDirectory", {kNameUs}), oracle->status("GetDir exact_no_nul"));
    EXPECT_EQ(memory.read_u16(kNameUs).value(), dir.size() * 2 + 2);  // len=62 for 30 chars
    EXPECT_EQ(memory.read_u16(kBuf).value(), 0u);
    set_us(0x77, 4, kBuf);
    EXPECT_EQ(call("LdrGetDllDirectory", {kNameUs}), oracle->status("GetDir small"));
    // Relative, missing and trailing-separator directories are stored as given.
    for (const auto& [label, value] : {std::pair{"SetDir trailing", std::string("C:\\App\\sub\\")},
                                       std::pair{"SetDir relative", std::string("relative\\dir")},
                                       std::pair{"SetDir nonexistent", std::string("C:\\NoSuchDir")}}) {
        EXPECT_EQ(call("LdrSetDllDirectory", {us(kName2, value)}), oracle->status(label));
        EXPECT_EQ(*modules->dll_directory(), value);
    }
    EXPECT_EQ(call("LdrSetDllDirectory", {us(kName2, "")}), oracle->status("SetDir empty"));
    EXPECT_EQ(modules->dll_directory(), std::optional<std::string>(""));
    (void)memory.write_u16(kName2, 8);
    wr_ptr(kName2 + ps(), 0);
    EXPECT_EQ(call("LdrSetDllDirectory", {kName2}), oracle->status("fault 46"));
    EXPECT_FALSE(modules->dll_directory().has_value());
    set_us(0, 0, 0);
    EXPECT_EQ(call("LdrGetDllDirectory", {kNameUs}), oracle->status("fault 47"));
    EXPECT_EQ(memory.read_u16(kNameUs).value(), std::stoul(oracle->field("fault 47", "len")));
    (void)call("LdrGetDllDirectory", {0});
    EXPECT_TRUE(faulted());  // fault 9
    (void)call("LdrSetDllDirectory", {0});
    EXPECT_TRUE(faulted());  // fault 10
}

TEST_P(LdrModulesTest, AddAndRemoveDllDirectory) {
    const std::vector<std::pair<const char*, const char*>> cases = {
        {"AddDir abs", "C:\\App\\sub2"}, {"AddDir relative", "relative\\dir"},
        {"AddDir nonexistent", "C:\\NoSuchDir"}, {"AddDir empty", ""},
        {"AddDir extended", "\\\\?\\C:\\Windows"}, {"AddDir drive_relative", "C:sub"},
        {"AddDir file", "C:\\App\\ldrmod.dll"},
    };
    std::vector<GuestAddr> cookies;
    for (const auto& [label, path] : cases) {
        wr_ptr(kOut, kSentinel);
        EXPECT_EQ(call("LdrAddDllDirectory", {us(kNameUs, path), kOut}), oracle->status(label)) << label;
        const std::string cookie = oracle->field(label, "cookie");
        if (cookie == "sentinel") EXPECT_EQ(rd_ptr(kOut), kSentinel) << label;
        else {
            EXPECT_NE(rd_ptr(kOut), kSentinel) << label;
            EXPECT_NE(rd_ptr(kOut), 0u) << label;
            cookies.push_back(rd_ptr(kOut));
        }
    }
    // Each add is a new cookie ("AddDir again same_cookie=0").
    EXPECT_EQ(call("LdrAddDllDirectory", {us(kNameUs, "C:\\App\\sub2"), kOut}), oracle->status("AddDir again"));
    EXPECT_EQ(std::count(cookies.begin(), cookies.end(), rd_ptr(kOut)), 0);
    cookies.push_back(rd_ptr(kOut));
    for (const GuestAddr c : cookies) EXPECT_EQ(call("LdrRemoveDllDirectory", {c}), oracle->status("RemoveDir 1"));
    // fault 13 / 55: garbage and NULL cookies fault; fault 11 / 12: NULL arguments.
    (void)call("LdrRemoveDllDirectory", {0x12345678});
    EXPECT_TRUE(faulted());
    (void)call("LdrRemoveDllDirectory", {0});
    EXPECT_TRUE(faulted());
    (void)call("LdrAddDllDirectory", {0, kOut});
    EXPECT_TRUE(faulted());
    (void)call("LdrAddDllDirectory", {us(kNameUs, "C:\\App"), 0});
    EXPECT_TRUE(faulted());
}

TEST_P(LdrModulesTest, SetDefaultDllDirectoriesFlags) {
    for (const u32 flags : {0u, 2u, 0x100u, 0x8u, 0x2000u, 0x80000000u, 0x1002u, 0x200u, 0xC00u, 0x1000u}) {
        char key[64];
        std::snprintf(key, sizeof key, "SetDefault flags=0x%x", flags);
        EXPECT_EQ(call("LdrSetDefaultDllDirectories", {flags}), oracle->status(key)) << key;
    }
    EXPECT_EQ(modules->default_dll_directories(), 0x1000u);
}

namespace {

/// The oracle path with its placeholders mapped onto this test's layout.
std::string expected_path(std::string text) {
    const auto replace = [&](std::string_view from, std::string_view to) {
        for (usize at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
            text.replace(at, from.size(), to);
        }
    };
    replace("<dir>", "C:\\App");
    replace("<win>", "C:\\Windows");
    replace("<profile>", "C:\\Users\\Owner");
    return text;
}

}  // namespace

TEST_P(LdrModulesTest, GetDllPathComposition) {
    // PATH is the oracle machine's, so every standard-order string compares
    // whole: the part after ".;" of "rel_0".
    const std::string rel0 = expected_path(oracle->field("GetDllPath rel_0", "path"));
    const usize dot = rel0.find(";.;");
    ASSERT_NE(dot, std::string::npos);
    path_variable = rel0.substr(dot + 3);

    const auto check = [&](const std::string& key, const char* name, u32 flags) {
        wr_ptr(kOut, kSentinel);
        wr_ptr(kOut + 8, kSentinel);
        const u32 status = call("LdrGetDllPath", {name ? wz(kName2, name) : 0, flags, kOut, kOut + 8});
        EXPECT_EQ(status, oracle->status(key)) << key;
        const std::string l = oracle->line(key);
        if (status != kSuccess) {
            EXPECT_EQ(rd_ptr(kOut), kSentinel) << key;
            EXPECT_EQ(rd_ptr(kOut + 8), kSentinel) << key;
            return;
        }
        EXPECT_EQ(rd_ptr(kOut + 8), 0u) << key;  // sp=NULL
        const GuestAddr text = rd_ptr(kOut);
        ASSERT_NE(text, 0u);
        if (l.find(" path=") == std::string::npos) {
            // fault 16 records only the status.
        } else if (l.find("path=<unowned>") != std::string::npos) {
            EXPECT_EQ(read_wz(text), "") << key;  // an empty path
        } else {
            EXPECT_EQ(read_wz(text), expected_path(Oracle::field_of(l, "path"))) << key;
        }
        EXPECT_EQ(call("RtlReleasePath", {text}), 0u);
        EXPECT_TRUE(memory.read_u16(text).is_err()) << key;  // released
    };
    const char* full = "C:\\App\\sub\\ldrsub.dll";
    check("GetDllPath rel_0", "x.dll", 0);
    check("GetDllPath full_0", full, 0);
    check("GetDllPath full_altered", full, 0x8);
    check("GetDllPath rel_altered", "x.dll", 0x8);
    check("GetDllPath rel_default_dirs", "x.dll", 0x1000);
    check("GetDllPath rel_system32", "x.dll", 0x800);
    check("GetDllPath rel_appdir", "x.dll", 0x200);
    check("GetDllPath rel_userdirs", "x.dll", 0x400);
    check("GetDllPath rel_loaddir", "x.dll", 0x100);
    check("GetDllPath full_loaddir", full, 0x100);
    check("GetDllPath full_loaddir_sys32", full, 0x900);
    check("GetDllPath rel_altered_sys32", "x.dll", 0x808);
    check("GetDllPath rel_safe_current", "x.dll", 0x2000);
    check("GetDllPath rel_flag2", "x.dll", 2);
    check("GetDllPath rel_flag1", "x.dll", 1);
    check("GetDllPath rel_flag10", "x.dll", 0x10);
    check("GetDllPath rel_flag4000", "x.dll", 0x4000);
    check("GetDllPath rel_subdir", "sub\\x.dll", 0);
    check("GetDllPath empty", "", 0);
    check("fault 16", nullptr, 0);
    // fault 58: one bit at a time.
    for (u32 bit = 0; bit < 32; ++bit) {
        const u32 f = 1u << bit;
        if (f == 0x100) continue;
        char key[64];
        std::snprintf(key, sizeof key, "fault 58 bit=0x%x", f);
        const std::string l = oracle->line(key);
        wr_ptr(kOut, kSentinel);
        ASSERT_EQ(call("LdrGetDllPath", {wz(kName2, "x.dll"), f, kOut, kOut + 8}), oracle->status(key)) << key;
        const std::string got = read_wz(rd_ptr(kOut));
        if (l.find("heap_off=-1") != std::string::npos) EXPECT_EQ(got, "") << key;
        else EXPECT_EQ(got.rfind(expected_path(Oracle::field_of(l, "path")), 0), 0u)
            << key << " got " << got;  // the oracle keeps 80 characters
    }

    // SetDllDirectory: inserted after the application directory, "." gone;
    // "" drops "." only; a NULL Buffer restores the standard order.
    (void)call("LdrSetDllDirectory", {us(kNameUs, "C:\\App\\sub")});
    check("GetDllPath after_setdir", "x.dll", 0);
    (void)call("LdrSetDllDirectory", {us(kNameUs, "")});
    check("GetDllPath after_setdir_empty", "x.dll", 0);
    (void)memory.write_u16(kNameUs, 0);
    wr_ptr(kNameUs + ps(), 0);
    (void)call("LdrSetDllDirectory", {kNameUs});
    check("GetDllPath after_setdir_null", "x.dll", 0);

    // User directories, newest first, inside the restricted orders.
    (void)call("LdrAddDllDirectory", {us(kNameUs, "C:\\App\\sub"), kOut + 0x10});
    (void)call("LdrAddDllDirectory", {us(kNameUs, "C:\\App\\sub2"), kOut + 0x18});
    check("GetDllPath two_userdirs", "x.dll", 0x400);
    check("GetDllPath two_userdirs_default", "x.dll", 0x1000);
    check("GetDllPath two_userdirs_app_sys", "x.dll", 0xA00 | 0x400);
    check("GetDllPath two_userdirs_all", full, 0x1F00);
    (void)call("LdrRemoveDllDirectory", {rd_ptr(kOut + 0x10)});
    (void)call("LdrRemoveDllDirectory", {rd_ptr(kOut + 0x18)});

    // Default directories replace the order of a flagless call, and refuse
    // ALTERED_SEARCH_PATH.
    (void)call("LdrSetDefaultDllDirectories", {0x200});
    check("GetDllPath after_default_appdir", "x.dll", 0);
    (void)call("LdrSetDefaultDllDirectories", {0xC00});
    check("GetDllPath after_default_c00", "x.dll", 0);
    check("GetDllPath after_default_c00_altered", "x.dll", 0x8);
    (void)call("LdrSetDefaultDllDirectories", {0x1000});
    check("GetDllPath after_default_1000", "x.dll", 0);

    // fault 14 / 15: NULL outputs fault.
    (void)call("LdrGetDllPath", {wz(kName2, "x.dll"), 0, 0, kOut + 8});
    EXPECT_TRUE(faulted());
    (void)call("LdrGetDllPath", {wz(kName2, "x.dll"), 0, kOut, 0});
    EXPECT_TRUE(faulted());
}

INSTANTIATE_TEST_SUITE_P(Bitness, LdrModulesTest, ::testing::Values(true, false),
                         [](const ::testing::TestParamInfo<bool>& info) {
                             return info.param ? "x64" : "x86";
                         });
