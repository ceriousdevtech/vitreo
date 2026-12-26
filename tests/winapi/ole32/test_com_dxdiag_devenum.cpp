// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_com_dxdiag_devenum.cpp
/// @brief CLSID_DxDiagProvider and CLSID_SystemDeviceEnum through
/// CoCreateInstance, x86 and x64. Every expected value is read from the
/// Windows 11 captures in tests/oracle_data (dxdiag_tree_probe,
/// dxdiag_devenum_edge_probe, devenum_probe, devenum_bag_probe), never from
/// Vitreo.

#include "com_test_common.hpp"

#include <winapi/com/ole32/dxdiag_provider.hpp>
#include <winapi/com/ole32/system_device_enum.hpp>

#include <map>
#include <sstream>

namespace {

using vitreo::winapi::DevEnumInterface;
using vitreo::winapi::DxDiagHostFacts;
using vitreo::winapi::DxDiagInterface;

std::filesystem::path probe_dir() {
    return std::filesystem::path(VITREO_ORACLE_PROBE_DIR);
}

std::vector<std::string> probe_lines(const std::string& name) {
    std::ifstream in(probe_dir() / name);
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

/// "label hr=XXXXXXXX" lines -> label -> HRESULT.
std::map<std::string, u32> probe_hresults(const std::vector<std::string>& lines) {
    std::map<std::string, u32> out;
    for (const auto& line : lines) {
        const auto at = line.find(" hr=");
        if (at == std::string::npos || line.find(' ') != at) continue;
        out[line.substr(0, at)] = static_cast<u32>(std::stoul(line.substr(at + 4, 8), nullptr, 16));
    }
    return out;
}

/// "key=value" lines (no hr) -> key -> value.
std::map<std::string, std::string> probe_values(const std::vector<std::string>& lines) {
    std::map<std::string, std::string> out;
    for (const auto& line : lines) {
        const auto eq = line.find('=');
        if (eq == std::string::npos || line.find(' ') < eq) continue;
        out[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return out;
}

struct ProbeProp {
    std::string name;
    u16 vt;
    std::string value;
};

/// Property names, VARTYPEs and values of one container in a tree capture.
std::vector<ProbeProp> probe_props(const std::vector<std::string>& lines,
                                   const std::string& container) {
    std::vector<ProbeProp> out;
    const std::string prefix = "P " + container + ".";
    for (const auto& line : lines) {
        if (line.rfind(prefix, 0) != 0) continue;
        const auto rest = line.substr(prefix.size());
        const auto space = rest.find(' ');
        const std::string name = rest.substr(0, space);
        if (name.find('.') != std::string::npos) continue;  // a deeper container
        const auto vt_at = rest.find(" vt=");
        const auto value_at = rest.find(' ', vt_at + 1);
        out.push_back({name, static_cast<u16>(std::stoul(rest.substr(vt_at + 4))),
                       rest.substr(value_at + 1)});
    }
    return out;
}

std::vector<std::string> probe_root_children(const std::vector<std::string>& lines) {
    std::vector<std::string> out;
    for (const auto& line : lines) {
        if (line.rfind("C ", 0) != 0 || line.rfind("C <root>", 0) == 0) continue;
        const std::string path = line.substr(2, line.find(" props=") - 2);
        if (path.find('.') == std::string::npos) out.push_back(path);
    }
    return out;
}

constexpr Guid kClsidDxDiagProvider{0xA65B8071u, 0x3BFEu, 0x4213u,
                                    {0x9A, 0x5B, 0x49, 0x1D, 0xA4, 0x46, 0x1C, 0xA7}};
constexpr Guid kIidDxDiagProvider{0x9C6B4CB0u, 0x23F8u, 0x49CCu,
                                  {0xA3, 0xED, 0x45, 0xA5, 0x50, 0x00, 0xA6, 0xD2}};
constexpr Guid kIidDxDiagContainer{0x7D0F462Fu, 0x4064u, 0x4862u,
                                   {0xBC, 0x7F, 0x93, 0x3E, 0x50, 0x58, 0xC1, 0x0F}};
constexpr Guid kClsidSystemDeviceEnum{0x62BE5D10u, 0x60EBu, 0x11D0u,
                                      {0xBD, 0x3B, 0x00, 0xA0, 0xC9, 0x11, 0xCE, 0x86}};
constexpr Guid kIidCreateDevEnum{0x29840822u, 0x5B84u, 0x11D0u,
                                 {0xBD, 0x3B, 0x00, 0xA0, 0xC9, 0x11, 0xCE, 0x86}};
constexpr Guid kAudioRendererCategory{0xE0F158E1u, 0xCB04u, 0x11D0u,
                                      {0xBD, 0x4E, 0x00, 0xA0, 0xC9, 0x11, 0xCE, 0x86}};
constexpr Guid kIidPropertyBag{0x55272A00u, 0x42CBu, 0x11CEu,
                               {0x81, 0x35, 0x00, 0xAA, 0x00, 0x4B, 0xB8, 0x51}};
constexpr Guid kBogusCategory{0x12345678u, 0x1234u, 0x1234u, {1, 2, 3, 4, 5, 6, 7, 8}};

class DxDiagDevEnumTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr DATA = 0x00100000;
    static constexpr GuestAddr STACK = 0x00200000;
    static constexpr GuestAddr COM = ComCoreManager::COM_SCRATCH_BASE;

    bool is64() const { return GetParam(); }
    GuestAddr ptr_size() const { return is64() ? 8u : 4u; }

    void SetUp() override {
        ASSERT_TRUE(memory_.map_region(DATA, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(STACK, 0x1000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(COM, ComCoreManager::COM_SCRATCH_SIZE,
                                       MemoryProtection::ReadWrite).is_ok());
        if (is64()) cpu_.init_long_mode(); else cpu_.init_protected_mode();
        ASSERT_TRUE(registry_.register_dll("ole32.dll", create_com_core_thunks(mgr_)).is_ok());
        mgr_.set_thunk_registry(&registry_);
        mgr_.set_registry(&capsule_registry_);
        mgr_.set_automation_bstr_allocator([this](Marshaler& m, std::span<const Byte> bytes) {
            const GuestAddr base = task_memory_.allocate(4u + bytes.size() + 2u);
            if (base == 0) return GuestAddr{0};
            (void)m.write_u32(base, static_cast<u32>(bytes.size()));
            (void)m.memory().write_bytes(base + 4u, bytes.data(), bytes.size());
            (void)m.write_u16(base + 4u + bytes.size(), 0);
            return base + 4u;
        });
        mgr_.set_dxdiag_facts_provider([](Marshaler&, DxDiagHostFacts& f) {
            f.installed_memory_bytes = 24ull << 30;
            f.total_phys_bytes = (24ull << 30) - (8ull << 20);
            f.total_page_file_bytes = 30ull << 30;
            f.avail_page_file_bytes = 20ull << 30;
            f.computer_name = "VITREOTEST";
            f.windows_directory = "C:\\Windows";
            f.logical_processors = 12;
            f.processor_name = "Test CPU";
            f.processor_mhz = 3200;
            f.product_name = "Windows 10 Enterprise";
            f.current_build = "19041";
            f.ubr = 1;
            f.system_file_build = 19041;
            f.system_file_revision = 1;
            vitreo::winapi::DxDiagAdapterFacts a;
            a.description = "Test GPU";
            a.vendor_id = 0x106B;
            a.dedicated_video_memory = 8ull << 30;
            a.driver_version = (32ull << 48) | (101ull << 16) | 5972ull;
            // The oracle machine's driver package (dxdiag_tree_probe.expected):
            // DriverDate 11-20-2020, displayed at UTC-7.
            a.provider_name = "Red Hat, Inc.";
            a.dac_type = "QXL 1B36";
            a.driver_date = (1605830400ull + 11644473600ull) * 10'000'000ull;
            a.driver_date_utc_offset_minutes = -7 * 60;
            f.adapters.push_back(a);
            return true;
        });
        (void)mgr_.co_initialize();
    }

    Marshaler call(std::initializer_list<u64> args) {
        const GuestAddr frame = STACK + 0x400;
        cpu_.set_sp(frame);
        std::vector<u64> a(args);
        if (is64()) {
            u64* regs[4] = {&cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
            for (usize i = 0; i < a.size(); ++i) {
                if (i < 4) *regs[i] = a[i];
                else (void)memory_.write_u64(frame + 0x28 + (i - 4) * 8, a[i]);
            }
        } else {
            (void)memory_.write_u32(frame, 0xDEADBEEF);
            for (usize i = 0; i < a.size(); ++i) {
                (void)memory_.write_u32(frame + 4 + i * 4, static_cast<u32>(a[i]));
            }
        }
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        return m;
    }

    GuestAddr read_ptr(GuestAddr at) {
        return is64() ? memory_.read_u64(at).value_or(0) : memory_.read_u32(at).value_or(0);
    }
    void write_guid(GuestAddr at, const Guid& g) {
        ASSERT_TRUE(memory_.write_bytes(at, reinterpret_cast<const Byte*>(&g), 16).is_ok());
    }
    GuestAddr wide(GuestAddr at, std::string_view text) {
        for (usize i = 0; i < text.size(); ++i) (void)memory_.write_u16(at + i * 2, text[i]);
        (void)memory_.write_u16(at + text.size() * 2, 0);
        return at;
    }
    std::string read_wide(GuestAddr at) {
        std::string out;
        for (usize i = 0; at != 0 && i < 4096; ++i) {
            const u16 c = memory_.read_u16(at + i * 2).value_or(0);
            if (c == 0) break;
            out.push_back(static_cast<char>(c));
        }
        return out;
    }

    u32 create(const Guid& clsid, const Guid& iid, GuestAddr& object) {
        write_guid(DATA, clsid);
        write_guid(DATA + 0x20, iid);
        (void)memory_.write_u64(DATA + 0x40, 0);
        auto m = call({DATA, 0, 1, DATA + 0x20, DATA + 0x40});
        const u32 hr = mgr_.co_create_instance(m);
        object = read_ptr(DATA + 0x40);
        return hr;
    }
    u32 dx(DxDiagInterface iface, u32 slot, std::initializer_list<u64> args) {
        auto m = call(args);
        return vitreo::winapi::dxdiag_method(mgr_, m, iface, slot);
    }
    u32 de(DevEnumInterface iface, u32 slot, std::initializer_list<u64> args) {
        auto m = call(args);
        return vitreo::winapi::devenum_method(mgr_, m, iface, slot);
    }

    /// A provider initialized with valid DXDIAG_INIT_PARAMS and its root.
    GuestAddr initialized_root(GuestAddr& provider) {
        EXPECT_EQ(create(kClsidDxDiagProvider, kIidDxDiagProvider, provider), 0u);
        const GuestAddr params = DATA + 0x100;
        (void)memory_.write_u32(params, is64() ? 24u : 16u);
        (void)memory_.write_u32(params + 4, 111u);
        EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 3, {provider, params}), 0u);
        (void)memory_.write_u64(DATA + 0x180, 0);
        EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 4, {provider, DATA + 0x180}), 0u);
        return read_ptr(DATA + 0x180);
    }

    std::string tree_capture() const {
        return is64() ? "dxdiag_tree_probe.expected" : "dxdiag_tree_probe.x86.expected";
    }

    GuestMemory memory_;
    HandleTable handles_;
    VirtualMemoryManager vmm_{memory_};
    HeapManager heap_manager_{vmm_, memory_, handles_};
    ComTaskMemoryManager task_memory_{heap_manager_};
    cpu::CpuState cpu_;
    ComCoreManager mgr_{task_memory_};
    ThunkRegistry registry_{is64() ? 0x7FFB00000000ull : 0x70000000ull};
    capsule::Registry capsule_registry_;
};

TEST_P(DxDiagDevEnumTest, DxDiagProviderStatusContract) {
    const auto lines = probe_lines(tree_capture());
    ASSERT_FALSE(lines.empty()) << tree_capture();
    const auto hr = probe_hresults(lines);
    GuestAddr provider = 0;
    ASSERT_EQ(create(kClsidDxDiagProvider, kIidDxDiagProvider, provider), hr.at("create"));
    ASSERT_NE(provider, 0u);
    const GuestAddr out = DATA + 0x180;
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 4, {provider, out}), hr.at("root_before_init"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 3, {provider, 0}), hr.at("init_null"));
    const GuestAddr params = DATA + 0x100;
    const u32 size = is64() ? 24u : 16u;
    (void)memory_.write_u32(params, size - 4);
    (void)memory_.write_u32(params + 4, 111u);
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 3, {provider, params}), hr.at("init_badsize"));
    (void)memory_.write_u32(params, size);
    (void)memory_.write_u32(params + 4, 0);
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 3, {provider, params}), hr.at("init_badversion"));
    (void)memory_.write_u32(params + 4, 111u);
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 3, {provider, params}), hr.at("init"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 3, {provider, params}), hr.at("init_again"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 4, {provider, out}), hr.at("root"));
    const GuestAddr root = read_ptr(out);
    ASSERT_NE(root, 0u);

    const GuestAddr name = DATA + 0x200;
    const GuestAddr child = DATA + 0x400;
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 5,
                 {root, wide(name, "DxDiag_DisplayDevices.0"), child}), hr.at("dotted"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 5, {root, wide(name, "NoSuchContainer"), child}),
              hr.at("missing"));
    const GuestAddr variant = DATA + 0x500;
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 8, {root, wide(name, "nope"), variant}),
              hr.at("missing_prop"));
    const GuestAddr small = DATA + 0x600;
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 4, {root, 0, small, 4}), hr.at("enum_small"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 4, {root, 999, small, 4}), hr.at("enum_oob"));

    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 2, {root}), 0u);
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 2, {provider}), 0u);
}

TEST_P(DxDiagDevEnumTest, DxDiagEdgeContract) {
    const auto lines = probe_lines(is64() ? "dxdiag_devenum_edge_probe.expected"
                                          : "dxdiag_devenum_edge_probe.x86.expected");
    ASSERT_FALSE(lines.empty());
    const auto hr = probe_hresults(lines);
    const auto values = probe_values(lines);
    GuestAddr provider = 0;
    const GuestAddr root = initialized_root(provider);
    ASSERT_NE(root, 0u);

    // Header versions other than DXDIAG_DX9_SDK_VERSION, an oversized dwSize.
    const GuestAddr params = DATA + 0x100;
    for (const u32 v : {110u, 112u, 200u, 0xFFFFFFFFu}) {
        (void)memory_.write_u32(params + 4, v);
        EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 3, {provider, params}),
                  hr.at("init_ver_" + std::to_string(v)));
    }
    (void)memory_.write_u32(params, (is64() ? 24u : 16u) + 4);
    (void)memory_.write_u32(params + 4, 111u);
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 3, {provider, params}), hr.at("init_bigsize"));

    // QueryInterface.
    const GuestAddr iid = DATA + 0x700;
    const GuestAddr out = DATA + 0x740;
    write_guid(iid, kIidDxDiagContainer);
    (void)memory_.write_u64(out, 1);
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 0, {provider, iid, out}), hr.at("prov_qi_container"));
    EXPECT_EQ(read_ptr(out) == 0 ? "1" : "0", values.at("prov_qi_container_out_null"));
    write_guid(iid, kIidDxDiagProvider);
    (void)memory_.write_u64(out, 1);
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 0, {root, iid, out}), hr.at("cont_qi_provider"));
    EXPECT_EQ(read_ptr(out) == 0 ? "1" : "0", values.at("cont_qi_provider_out_null"));
    EXPECT_EQ(std::to_string(dx(DxDiagInterface::IDxDiagContainer, 1, {root})), values.at("cont_addref"));
    EXPECT_EQ(std::to_string(dx(DxDiagInterface::IDxDiagContainer, 2, {root})), values.at("cont_release"));

    // Child paths.
    const GuestAddr name = DATA + 0x200;
    const GuestAddr child = DATA + 0x400;
    (void)memory_.write_u64(child, 1);
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 5, {root, 0, child}), hr.at("child_null_name"));
    EXPECT_EQ(values.at("child_null_name_out"), read_ptr(child) == 1 ? "untouched" : "changed");
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 5, {root, wide(name, "DxDiag_SystemInfo"), 0}),
              hr.at("child_null_out"));
    (void)memory_.write_u64(child, 1);
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 5, {root, wide(name, "Nope"), child}),
              hr.at("child_missing"));
    EXPECT_EQ(values.at("child_missing_out"), read_ptr(child) == 0 ? "NULL" : "not NULL");
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 5, {root, wide(name, ""), child}), hr.at("child_empty"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 5, {root, wide(name, "DxDiag_SystemInfo."), child}),
              hr.at("child_trailing_dot"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 5, {root, wide(name, "dxdiag_systeminfo"), child}),
              hr.at("child_case"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 5, {root, wide(name, "DxDiag_SystemInfo"), child}), 0u);
    const GuestAddr sysinfo = read_ptr(child);
    ASSERT_NE(sysinfo, 0u);

    // Counts and name buffers.
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 3, {root, 0}), hr.at("nchild_null"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 6, {root, 0}), hr.at("nprops_null"));
    const GuestAddr buf = DATA + 0x800;
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 4, {root, 0, 0, 64}), hr.at("enum_null_buf"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 4, {root, 0, buf, 0}), hr.at("enum_zero_cch"));
    (void)memory_.write_u16(buf, 0x4141);
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 4, {root, 0, buf, 17}), hr.at("enum_exact"));
    char hex[8];
    std::snprintf(hex, sizeof(hex), "%04x", memory_.read_u16(buf).value_or(0));
    EXPECT_EQ(hex, values.at("enum_exact_buf0"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 4, {root, 0, buf, 18}), hr.at("enum_exact_plus1"));
    EXPECT_EQ(read_wide(buf), values.at("enum_exact_plus1"));
    (void)memory_.write_u16(buf, 0x4141);
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 4, {root, 0, buf, 4}), hr.at("enum_small"));
    char small[32];
    std::snprintf(small, sizeof(small), "%04x buf3=%04x", memory_.read_u16(buf).value_or(0),
                  memory_.read_u16(buf + 6).value_or(0));
    EXPECT_EQ(small, values.at("enum_small_buf0"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 7, {sysinfo, 0, buf, 4}), hr.at("enumprop_small"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 7, {sysinfo, 9999, buf, 64}), hr.at("enumprop_oob"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 7, {sysinfo, 0, 0, 64}), hr.at("enumprop_null"));

    // GetProp failures leave the VARIANT alone.
    const GuestAddr variant = DATA + 0x900;
    (void)memory_.write_u16(variant, 2);  // VT_I2
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 8, {sysinfo, wide(name, "nope"), variant}),
              hr.at("getprop_missing"));
    EXPECT_EQ(std::to_string(memory_.read_u16(variant).value_or(0)), values.at("getprop_missing_vt"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 8, {sysinfo, wide(name, "dwOSMajorVersion"), 0}),
              hr.at("getprop_null_var"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 8, {sysinfo, 0, variant}), hr.at("getprop_null_name"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 8, {sysinfo, wide(name, "DWOSMAJORVERSION"), variant}),
              hr.at("getprop_case"));
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 8,
                 {root, wide(name, "DxDiag_SystemInfo.dwOSMajorVersion"), variant}),
              hr.at("getprop_dotted"));

    // Containers outlive the provider.
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagProvider, 2, {provider}), 0u);
    EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 8, {sysinfo, wide(name, "dwOSMajorVersion"), variant}),
              hr.at("getprop_after_provider_release"));
}

TEST_P(DxDiagDevEnumTest, DxDiagTreeMatchesWindowsSchema) {
    const auto lines = probe_lines(tree_capture());
    ASSERT_FALSE(lines.empty());
    GuestAddr provider = 0;
    const GuestAddr root = initialized_root(provider);
    ASSERT_NE(root, 0u);

    const auto children = probe_root_children(lines);
    ASSERT_EQ(children.size(), 10u);
    const GuestAddr count = DATA + 0x300;
    ASSERT_EQ(dx(DxDiagInterface::IDxDiagContainer, 3, {root, count}), 0u);
    EXPECT_EQ(memory_.read_u32(count).value_or(0), children.size());
    const GuestAddr buf = DATA + 0x800;
    for (u32 i = 0; i < children.size(); ++i) {
        ASSERT_EQ(dx(DxDiagInterface::IDxDiagContainer, 4, {root, i, buf, 256}), 0u);
        EXPECT_EQ(read_wide(buf), children[i]) << "root child " << i;
    }

    const GuestAddr name = DATA + 0x200;
    const GuestAddr child = DATA + 0x400;
    const GuestAddr variant = DATA + 0x900;
    for (const std::string container : {"DxDiag_SystemInfo", "DxDiag_DisplayDevices.0"}) {
        const auto expected = probe_props(lines, container);
        ASSERT_FALSE(expected.empty()) << container;
        ASSERT_EQ(dx(DxDiagInterface::IDxDiagContainer, 5, {root, wide(name, container), child}), 0u);
        const GuestAddr c = read_ptr(child);
        ASSERT_EQ(dx(DxDiagInterface::IDxDiagContainer, 6, {c, count}), 0u);
        ASSERT_EQ(memory_.read_u32(count).value_or(0), expected.size()) << container;
        for (u32 i = 0; i < expected.size(); ++i) {
            ASSERT_EQ(dx(DxDiagInterface::IDxDiagContainer, 7, {c, i, buf, 256}), 0u);
            const std::string prop = read_wide(buf);
            EXPECT_EQ(prop, expected[i].name) << container << " #" << i;
            (void)memory_.write_u16(variant, 0);
            EXPECT_EQ(dx(DxDiagInterface::IDxDiagContainer, 8, {c, buf, variant}), 0u)
                << container << "." << prop;
            EXPECT_EQ(memory_.read_u16(variant).value_or(0), expected[i].vt) << container << "." << prop;
        }
        (void)dx(DxDiagInterface::IDxDiagContainer, 2, {c});
    }
}

TEST_P(DxDiagDevEnumTest, DxDiagBstrPropertiesRoundTrip) {
    const auto lines = probe_lines(tree_capture());
    GuestAddr provider = 0;
    const GuestAddr root = initialized_root(provider);
    const GuestAddr name = DATA + 0x200;
    const GuestAddr child = DATA + 0x400;
    const GuestAddr variant = DATA + 0x900;
    ASSERT_EQ(dx(DxDiagInterface::IDxDiagContainer, 5, {root, wide(name, "DxDiag_SystemInfo"), child}), 0u);
    const GuestAddr sysinfo = read_ptr(child);
    const auto expected = probe_props(lines, "DxDiag_SystemInfo");
    // A machine-independent constant: the Windows value, as a real BSTR.
    const auto dx12 = std::find_if(expected.begin(), expected.end(), [](const ProbeProp& p) {
        return p.name == "szDirectXVersionLongEnglish";
    });
    ASSERT_NE(dx12, expected.end());
    ASSERT_EQ(dx(DxDiagInterface::IDxDiagContainer, 8,
                 {sysinfo, wide(name, "szDirectXVersionLongEnglish"), variant}), 0u);
    EXPECT_EQ(memory_.read_u16(variant).value_or(0), 8u);
    const GuestAddr bstr = read_ptr(variant + 8);
    ASSERT_NE(bstr, 0u);
    const std::string text = read_wide(bstr);
    EXPECT_EQ("bstr=\"" + text + "\"", dx12->value);
    EXPECT_EQ(memory_.read_u32(bstr - 4).value_or(0), text.size() * 2);  // BSTR length prefix
    // A machine-specific value comes from the facts source.
    ASSERT_EQ(dx(DxDiagInterface::IDxDiagContainer, 8,
                 {sysinfo, wide(name, "szMachineNameEnglish"), variant}), 0u);
    EXPECT_EQ(read_wide(read_ptr(variant + 8)), "VITREOTEST");
    // Windows' dxdiagn is unmanifested: it sees version 6.2 build 9200.
    const auto os_major = std::find_if(expected.begin(), expected.end(), [](const ProbeProp& p) {
        return p.name == "dwOSMajorVersion";
    });
    ASSERT_EQ(dx(DxDiagInterface::IDxDiagContainer, 8, {sysinfo, wide(name, "dwOSMajorVersion"), variant}), 0u);
    EXPECT_EQ("ui4=" + std::to_string(memory_.read_u32(variant + 8).value_or(0)), os_major->value);
}

// The display device's driver-package fields, as Windows reported them
// (dxdiag_tree_probe.expected) for the same class-key values.
TEST_P(DxDiagDevEnumTest, DxDiagDriverPackageMatchesWindows) {
    const auto lines = probe_lines(tree_capture());
    GuestAddr provider = 0;
    const GuestAddr root = initialized_root(provider);
    const GuestAddr name = DATA + 0x200;
    const GuestAddr child = DATA + 0x400;
    const GuestAddr variant = DATA + 0x900;
    ASSERT_EQ(dx(DxDiagInterface::IDxDiagContainer, 5, {root, wide(name, "DxDiag_DisplayDevices"), child}), 0u);
    const GuestAddr devices = read_ptr(child);
    ASSERT_EQ(dx(DxDiagInterface::IDxDiagContainer, 5, {devices, wide(name, "0"), child}), 0u);
    const GuestAddr device = read_ptr(child);
    const auto expected = probe_props(lines, "DxDiag_DisplayDevices.0");
    for (const char* prop : {"szManufacturer", "szDACType", "szDriverDateEnglish", "szDriverDateLocalized"}) {
        SCOPED_TRACE(prop);
        const auto want = std::find_if(expected.begin(), expected.end(),
                                       [&](const ProbeProp& p) { return p.name == prop; });
        ASSERT_NE(want, expected.end());
        ASSERT_EQ(dx(DxDiagInterface::IDxDiagContainer, 8, {device, wide(name, prop), variant}), 0u);
        ASSERT_EQ(memory_.read_u16(variant).value_or(0), 8u);
        EXPECT_EQ("bstr=\"" + read_wide(read_ptr(variant + 8)) + "\"", want->value);
    }
}

TEST_P(DxDiagDevEnumTest, SystemDeviceEnumContract) {
    const auto probe = probe_lines(is64() ? "devenum_probe.expected" : "devenum_probe.x86.expected");
    const auto edge = probe_lines(is64() ? "dxdiag_devenum_edge_probe.expected"
                                         : "dxdiag_devenum_edge_probe.x86.expected");
    const auto bag = probe_lines(is64() ? "devenum_bag_probe.expected"
                                        : "devenum_bag_probe.x86.expected");
    ASSERT_FALSE(probe.empty());
    ASSERT_FALSE(edge.empty());
    ASSERT_FALSE(bag.empty());
    const auto hr = probe_hresults(probe);
    const auto edge_hr = probe_hresults(edge);
    const auto edge_values = probe_values(edge);

    GuestAddr devenum = 0;
    ASSERT_EQ(create(kClsidSystemDeviceEnum, kIidCreateDevEnum, devenum), hr.at("create"));
    ASSERT_NE(devenum, 0u);
    const GuestAddr category = DATA + 0x700;
    const GuestAddr out = DATA + 0x740;
    write_guid(category, kAudioRendererCategory);
    EXPECT_EQ(de(DevEnumInterface::ICreateDevEnum, 3, {devenum, category, 0, 0}), hr.at("null_out"));

    // Unknown category: S_FALSE and *ppEnumMoniker NULL.
    std::string unknown_line;
    for (const auto& l : probe) if (l.rfind("cat unknown ", 0) == 0) unknown_line = l;
    write_guid(category, kBogusCategory);
    (void)memory_.write_u64(out, 0x1234);
    const u32 unknown_hr = de(DevEnumInterface::ICreateDevEnum, 3, {devenum, category, out, 0});
    char got[64];
    std::snprintf(got, sizeof(got), "cat unknown hr=%08x enum=%s", unknown_hr,
                  read_ptr(out) == 0 ? "NULL" : "set");
    EXPECT_EQ(got, unknown_line);

    // AudioRendererCategory: the measured names, in order, through the bag.
    std::vector<std::string> names;
    bool in_audio = false;
    for (const auto& l : probe) {
        if (l.rfind("cat ", 0) == 0) in_audio = l.rfind("cat AudioRenderer ", 0) == 0;
        else if (in_audio && l.rfind("  dev ", 0) == 0) {
            const auto a = l.find("name=\"") + 6;
            names.push_back(l.substr(a, l.find('"', a) - a));
        }
    }
    ASSERT_EQ(names.size(), 2u);
    write_guid(category, kAudioRendererCategory);
    ASSERT_EQ(de(DevEnumInterface::ICreateDevEnum, 3, {devenum, category, out, 0}), 0u);
    const GuestAddr em = read_ptr(out);
    ASSERT_NE(em, 0u);

    const GuestAddr monikers = DATA + 0x780;
    const GuestAddr fetched = DATA + 0x7C0;
    EXPECT_EQ(de(DevEnumInterface::IEnumMoniker, 3, {em, 3, monikers, fetched}), edge_hr.at("next_3"));
    EXPECT_EQ("next_3_got=" + std::to_string(memory_.read_u32(fetched).value_or(0)) + " m2null=1",
              "next_3_got=" + edge_values.at("next_3_got"));
    EXPECT_EQ(de(DevEnumInterface::IEnumMoniker, 3, {em, 0, monikers, fetched}), edge_hr.at("next_zero"));
    EXPECT_EQ(de(DevEnumInterface::IEnumMoniker, 5, {em}), edge_hr.at("reset"));
    EXPECT_EQ(de(DevEnumInterface::IEnumMoniker, 3, {em, 2, monikers, 0}), edge_hr.at("next_null_fetched_2"));
    EXPECT_EQ(de(DevEnumInterface::IEnumMoniker, 4, {em, 5}), edge_hr.at("skip_5"));

    const GuestAddr name = DATA + 0x200;
    const GuestAddr variant = DATA + 0x900;
    const GuestAddr iid = DATA + 0x6C0;
    for (u32 i = 0; i < names.size(); ++i) {
        const GuestAddr moniker = read_ptr(monikers + i * ptr_size());
        ASSERT_NE(moniker, 0u);
        write_guid(iid, kIidPropertyBag);
        const GuestAddr bag_out = DATA + 0x6E0;
        ASSERT_EQ(de(DevEnumInterface::IMoniker, 9, {moniker, 0, 0, iid, bag_out}), edge_hr.at("bts_bag"));
        const GuestAddr bag_iface = read_ptr(bag_out);
        (void)memory_.write_u16(variant, 0);
        ASSERT_EQ(de(DevEnumInterface::IPropertyBag, 3, {bag_iface, wide(name, "FriendlyName"), variant, 0}), 0u);
        EXPECT_EQ(memory_.read_u16(variant).value_or(0), 8u);
        EXPECT_EQ(read_wide(read_ptr(variant + 8)), names[i]);
        // Missing value, typed read of another type.
        (void)memory_.write_u16(variant, 0);
        EXPECT_EQ(de(DevEnumInterface::IPropertyBag, 3, {bag_iface, wide(name, "NoSuchValue"), variant, 0}),
                  edge_hr.at("read_missing"));
        EXPECT_EQ(std::to_string(memory_.read_u16(variant).value_or(9)), edge_values.at("read_missing_vt"));
        (void)memory_.write_u16(variant, 3);  // VT_I4
        EXPECT_EQ(de(DevEnumInterface::IPropertyBag, 3, {bag_iface, wide(name, "FriendlyName"), variant, 0}),
                  edge_hr.at("read_typed_i4"));
        EXPECT_EQ(de(DevEnumInterface::IPropertyBag, 3, {bag_iface, 0, variant, 0}), edge_hr.at("read_null_name"));
        EXPECT_EQ(de(DevEnumInterface::IPropertyBag, 3, {bag_iface, wide(name, "FriendlyName"), 0, 0}),
                  edge_hr.at("read_null_var"));
        // Lower-case names find the same registry value.
        (void)memory_.write_u16(variant, 0);
        EXPECT_EQ(de(DevEnumInterface::IPropertyBag, 3, {bag_iface, wide(name, "friendlyname"), variant, 0}), 0u);
        // Display name.
        const GuestAddr dn_out = DATA + 0x6F0;
        ASSERT_EQ(de(DevEnumInterface::IMoniker, 20, {moniker, 0, 0, dn_out}), edge_hr.at("displayname"));
        const std::string display = read_wide(read_ptr(dn_out));
        bool listed = false;
        for (const auto& l : bag) listed = listed || l == "dev " + std::to_string(i) + " display=" + display;
        EXPECT_TRUE(listed) << display;
        const GuestAddr dw = DATA + 0x6F8;
        EXPECT_EQ(de(DevEnumInterface::IMoniker, 22, {moniker, dw}), edge_hr.at("issystem"));
        EXPECT_EQ(de(DevEnumInterface::IMoniker, 4, {moniker}), edge_hr.at("isdirty"));
        EXPECT_EQ(de(DevEnumInterface::IMoniker, 13, {moniker, moniker}), edge_hr.at("isequal_self"));
        write_guid(iid, Guid{0x0000000Fu, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}});  // IID_IMoniker
        (void)memory_.write_u64(bag_out, 1);
        EXPECT_EQ(de(DevEnumInterface::IMoniker, 9, {moniker, 0, 0, iid, bag_out}), edge_hr.at("bts_unknown_iid"));
        EXPECT_EQ(read_ptr(bag_out) == 0 ? "1" : "0", edge_values.at("bts_unknown_iid_out_null"));
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, DxDiagDevEnumTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
