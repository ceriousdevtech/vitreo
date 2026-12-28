// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_com_wmi.cpp
/// @brief CLSID_WbemLocator / IWbemServices / IEnumWbemClassObject /
/// IWbemClassObject through CoCreateInstance (x86 and x64), WQL, object paths
/// and MOF text, and the SMBIOS -> WMI instance mapping. Every expected value
/// comes from the Windows 11 recordings in tests/oracle_data:
/// wmi_contract_probe{,.x86}.expected, wmi_text_probe.expected,
/// smbios_dump_probe.vm.expected with wmi_values_probe.vm.expected (the same
/// QEMU machine), wmi_process_probe{,.x86}.expected, never from Vitreo.

#include "com_test_common.hpp"
#include "vitreo/com_iids.hpp"

#include <winapi/com/ole32/wmi_instances.hpp>
#include <winapi/com/ole32/wmi_model.hpp>
#include <winapi/com/ole32/wmi_provider.hpp>

#include <map>
#include <regex>
#include <sstream>

namespace {

using vitreo::winapi::WmiHostFacts;
using vitreo::winapi::WmiInterface;
using vitreo::winapi::WmiSnapshot;
namespace wmi = vitreo::winapi::wmi;

std::vector<std::string> probe_lines(const std::string& name) {
    std::ifstream in(std::filesystem::path(VITREO_ORACLE_PROBE_DIR) / name);
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

std::string find_line(const std::vector<std::string>& lines, const std::string& prefix) {
    for (const auto& l : lines) if (l.rfind(prefix, 0) == 0) return l;
    return {};
}

/// The hex value after "key=" on a line.
u32 hex_field(const std::string& line, const std::string& key) {
    const auto at = line.find(key + "=");
    EXPECT_NE(at, std::string::npos) << key << " in: " << line;
    if (at == std::string::npos) return 0xFFFFFFFFu;
    return static_cast<u32>(std::stoul(line.substr(at + key.size() + 1), nullptr, 16));
}

std::string text_field(const std::string& line, const std::string& key) {
    const auto at = line.find(key + "=");
    if (at == std::string::npos) return {};
    const auto end = line.find(' ', at);
    return line.substr(at + key.size() + 1, end == std::string::npos ? std::string::npos : end - at - key.size() - 1);
}

// The facts the COM-level tests serve: one machine, enough for
// Win32_ComputerSystem (the class every recorded contract line queries).
WmiHostFacts test_facts() {
    WmiHostFacts f;
    f.computer_name = u"VITREOTEST";
    f.dns_host_name = u"VITREOTEST";
    f.total_phys = 16ull << 30;
    f.logical_processors = 8;
    f.registered_owner = u"Owner";
    f.product_name = u"Windows 10 Pro";
    f.build = 19041;
    for (const u32 id : {0u, 4u, 1200u, 1312u}) {
        vitreo::winapi::WmiProcessFacts p;
        p.process_id = id;
        p.name = id == 0 ? u"" : id == 4 ? u"System" : id == 1200 ? u"parent.exe" : u"child.exe";
        if (id > 4) p.executable_path = u"C:\\Dir\\" + p.name;
        if (id == 1312) p.parent_process_id = 1200;
        f.processes.push_back(p);
    }
    return f;
}

class WmiComTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr DATA = 0x00100000;
    static constexpr GuestAddr STACK = 0x00200000;
    static constexpr GuestAddr COM = ComCoreManager::COM_SCRATCH_BASE;

    bool is64() const { return GetParam(); }
    u32 ptr_size() const { return is64() ? 8u : 4u; }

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
        mgr_.set_wmi_instances_provider([](Marshaler&, std::u16string_view ns, WmiSnapshot& snap) {
            const WmiHostFacts f = test_facts();
            snap.server = f.computer_name;
            snap.instances = vitreo::winapi::build_wmi_instances(f, ns);
            return true;
        });
        (void)mgr_.co_initialize();
        contract_ = probe_lines(is64() ? "wmi_contract_probe.expected" : "wmi_contract_probe.x86.expected");
        ASSERT_FALSE(contract_.empty());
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
            for (usize i = 0; i < a.size(); ++i) (void)memory_.write_u32(frame + 4 + i * 4, static_cast<u32>(a[i]));
        }
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        return m;
    }

    u32 method(WmiInterface iface, u32 slot, std::initializer_list<u64> args) {
        auto m = call(args);
        return vitreo::winapi::wmi_method(mgr_, m, iface, slot);
    }
    GuestAddr read_ptr(GuestAddr at) {
        return is64() ? memory_.read_u64(at).value_or(0) : memory_.read_u32(at).value_or(0);
    }
    void write_ptr(GuestAddr at, GuestAddr v) {
        if (is64()) (void)memory_.write_u64(at, v); else (void)memory_.write_u32(at, static_cast<u32>(v));
    }
    void write_guid(GuestAddr at, const Guid& g) {
        ASSERT_TRUE(memory_.write_bytes(at, reinterpret_cast<const Byte*>(&g), 16).is_ok());
    }
    /// A BSTR-shaped wide string (length prefix ignored by the provider).
    GuestAddr wide(GuestAddr at, std::string_view text) {
        (void)memory_.write_u32(at, static_cast<u32>(text.size() * 2));
        for (usize i = 0; i < text.size(); ++i) (void)memory_.write_u16(at + 4 + i * 2, text[i]);
        (void)memory_.write_u16(at + 4 + text.size() * 2, 0);
        return at + 4;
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

    GuestAddr locator() {
        constexpr Guid kClsid{0x4590F811u, 0x1D3Au, 0x11D0u, {0x89, 0x1F, 0x00, 0xAA, 0x00, 0x4B, 0x2E, 0x24}};
        constexpr Guid kIid{0xDC12A687u, 0x737Fu, 0x11CFu, {0x88, 0x4D, 0x00, 0xAA, 0x00, 0x4B, 0x2E, 0x24}};
        write_guid(DATA, kClsid);
        write_guid(DATA + 0x20, kIid);
        write_ptr(DATA + 0x40, 0);
        auto m = call({DATA, 0, 1, DATA + 0x20, DATA + 0x40});
        EXPECT_EQ(mgr_.co_create_instance(m), 0u);
        return read_ptr(DATA + 0x40);
    }
    u32 connect(GuestAddr loc, std::optional<std::string_view> ns, GuestAddr& services, u32 flags = 0) {
        const GuestAddr name = ns ? wide(DATA + 0x800, *ns) : 0;
        write_ptr(DATA + 0x48, 0);
        const u32 hr = method(WmiInterface::WbemLocator, 3, {loc, name, 0, 0, 0, flags, 0, 0, DATA + 0x48});
        services = read_ptr(DATA + 0x48);
        return hr;
    }
    u32 exec(GuestAddr services, std::optional<std::string_view> lang, std::optional<std::string_view> query,
             u32 flags, GuestAddr& enumerator) {
        const GuestAddr l = lang ? wide(DATA + 0x900, *lang) : 0;
        const GuestAddr q = query ? wide(DATA + 0xA00, *query) : 0;
        write_ptr(DATA + 0x50, 0);
        const u32 hr = method(WmiInterface::WbemServices, 20, {services, l, q, flags, 0, DATA + 0x50});
        enumerator = read_ptr(DATA + 0x50);
        return hr;
    }
    /// Next(WBEM_INFINITE, count): hr, *puReturned, objects at DATA+0x100.
    u32 next(GuestAddr e, u32 count, u32& returned, i32 timeout = -1) {
        (void)memory_.write_u32(DATA + 0x60, 99);
        const u32 hr = method(WmiInterface::EnumWbemClassObject, 4,
                              {e, static_cast<u32>(timeout), count, DATA + 0x100, DATA + 0x60});
        returned = memory_.read_u32(DATA + 0x60).value_or(0);
        return hr;
    }
    GuestAddr services() {
        GuestAddr s = 0;
        EXPECT_EQ(connect(locator(), "ROOT\\CIMV2", s), 0u);
        return s;
    }

    std::vector<std::string> contract_;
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

TEST_P(WmiComTest, ConnectServerMatchesWindows) {
    const GuestAddr loc = locator();
    ASSERT_NE(loc, 0u);
    // "connect "<ns>" hr=..." for every namespace string the probe tried.
    const std::regex row(R"re(^connect "(.*)" hr=([0-9a-f]{8})$)re");
    usize checked = 0;
    for (const auto& line : contract_) {
        std::smatch mt;
        if (!std::regex_match(line, mt, row)) continue;
        const std::string ns = mt[1];
        GuestAddr s = 0;
        const u32 hr = connect(loc, ns == "(null)" ? std::nullopt : std::optional<std::string_view>(ns), s);
        EXPECT_EQ(hr, std::stoul(mt[2], nullptr, 16)) << ns;
        ++checked;
    }
    EXPECT_EQ(checked, 12u);
    // NULL ppNamespace and undefined security flags.
    const GuestAddr name = wide(DATA + 0x800, "ROOT\\CIMV2");
    EXPECT_EQ(method(WmiInterface::WbemLocator, 3, {loc, name, 0, 0, 0, 0, 0, 0, 0}),
              hex_field(find_line(contract_, "connect-null-out"), "hr"));
    GuestAddr s = 0;
    EXPECT_EQ(connect(loc, "ROOT\\CIMV2", s, 0x7FFFFFFF), hex_field(find_line(contract_, "connect-bad-flags"), "hr"));
    // Aggregation.
    constexpr Guid kClsid{0x4590F811u, 0x1D3Au, 0x11D0u, {0x89, 0x1F, 0x00, 0xAA, 0x00, 0x4B, 0x2E, 0x24}};
    write_guid(DATA, kClsid);
    write_guid(DATA + 0x20, kIID_IUnknown);
    auto m = call({DATA, loc, 1, DATA + 0x20, DATA + 0x40});
    EXPECT_EQ(mgr_.co_create_instance(m), hex_field(find_line(contract_, "locator-aggregate"), "hr"));
    // The proxy's IClientSecurity.
    const GuestAddr svc = services();
    constexpr Guid kIidClientSecurity{0x0000013Du, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
    write_guid(DATA + 0x200, kIidClientSecurity);
    EXPECT_EQ(method(WmiInterface::WbemServices, 0, {svc, DATA + 0x200, DATA + 0x210}),
              hex_field(find_line(contract_, "services-qi-clientsecurity"), "hr"));
}

// wmi_locator_classes_probe: the administrative, authenticated and
// unauthenticated locators are the same object under other class IDs.
TEST_P(WmiComTest, EveryLocatorClassConnects) {
    constexpr Guid kClasses[] = {
        {0x4590F811u, 0x1D3Au, 0x11D0u, {0x89, 0x1F, 0x00, 0xAA, 0x00, 0x4B, 0x2E, 0x24}},
        {0xCB8555CCu, 0x9128u, 0x11D1u, {0xAD, 0x9B, 0x00, 0xC0, 0x4F, 0xD8, 0xFD, 0xFF}},
        {0xCD184336u, 0x9128u, 0x11D1u, {0xAD, 0x9B, 0x00, 0xC0, 0x4F, 0xD8, 0xFD, 0xFF}},
        {0x443E7B79u, 0xDE31u, 0x11D2u, {0xB3, 0x40, 0x00, 0x10, 0x4B, 0xCC, 0x4B, 0x4A}},
    };
    constexpr Guid kIidLocator{0xDC12A687u, 0x737Fu, 0x11CFu, {0x88, 0x4D, 0x00, 0xAA, 0x00, 0x4B, 0x2E, 0x24}};
    for (const Guid& clsid : kClasses) {
        SCOPED_TRACE(clsid.data1);
        for (const Guid& iid : {kIID_IUnknown, kIidLocator}) {
            write_guid(DATA, clsid);
            write_guid(DATA + 0x20, iid);
            write_ptr(DATA + 0x40, 0);
            auto m = call({DATA, 0, 1, DATA + 0x20, DATA + 0x40});
            EXPECT_EQ(mgr_.co_create_instance(m), 0u);
            const GuestAddr loc = read_ptr(DATA + 0x40);
            ASSERT_NE(loc, 0u);
            GuestAddr s = 0;
            EXPECT_EQ(connect(loc, "ROOT\\CIMV2", s), 0u);
            EXPECT_NE(s, 0u);
        }
    }
}

TEST_P(WmiComTest, ExecQueryStatusesMatchWindows) {
    const GuestAddr svc = services();
    struct Case { const char* label; std::optional<std::string_view> lang, query; u32 flags; };
    const Case cases[] = {
        {"lang-null", std::nullopt, "SELECT * FROM Win32_ComputerSystem", 0},
        {"lang-lower", "wql", "SELECT * FROM Win32_ComputerSystem", 0},
        {"lang-sql", "SQL", "SELECT * FROM Win32_ComputerSystem", 0},
        {"query-null", "WQL", std::nullopt, 0},
        {"query-empty", "WQL", "", 0},
        {"syntax", "WQL", "SELECT FROM", 0},
        {"syntax-ri", "WQL", "SELECT FROM", 0x10},
        {"bad-class", "WQL", "SELECT * FROM Win32_NoSuchClass", 0},
        {"bad-class-ri", "WQL", "SELECT * FROM Win32_NoSuchClass", 0x30},
        {"bad-prop", "WQL", "SELECT NoSuchProp FROM Win32_ComputerSystem", 0},
        {"bad-where-prop", "WQL", "SELECT * FROM Win32_ComputerSystem WHERE NoSuch = 1", 0},
        {"lower-keywords", "WQL", "select name from win32_computersystem", 0},
        {"where-false", "WQL", "SELECT * FROM Win32_ComputerSystem WHERE Name = 'zzzz'", 0},
        {"where-like", "WQL", "SELECT Name FROM Win32_ComputerSystem WHERE Name LIKE '%'", 0},
        {"where-dq", "WQL", "SELECT Name FROM Win32_ComputerSystem WHERE Name <> \"zz\"", 0},
        {"where-null", "WQL", "SELECT Name FROM Win32_ComputerSystem WHERE Name IS NOT NULL", 0},
        {"where-and-or", "WQL", "SELECT Name FROM Win32_ComputerSystem WHERE (Name = 'a' OR Name <> 'a') AND NOT Name = 'b'", 0},
        {"where-num", "WQL", "SELECT Name FROM Win32_ComputerSystem WHERE NumberOfLogicalProcessors > 0", 0},
        {"where-num-str", "WQL", "SELECT Name FROM Win32_ComputerSystem WHERE NumberOfLogicalProcessors > '0'", 0},
        {"trailing", "WQL", "SELECT * FROM Win32_ComputerSystem garbage", 0},
        {"meta-class", "WQL", "SELECT * FROM meta_class WHERE __CLASS = 'Win32_ComputerSystem'", 0},
    };
    for (const auto& c : cases) {
        const std::string head = find_line(contract_, std::string("Q ") + c.label + " flags=");
        ASSERT_FALSE(head.empty()) << c.label;
        GuestAddr e = 0;
        const u32 hr = exec(svc, c.lang, c.query, c.flags, e);
        EXPECT_EQ(hr, hex_field(head, "exec")) << c.label;
        EXPECT_EQ(e != 0, text_field(head, "enum") == "set") << c.label;
        if (e == 0) continue;
        // Rows on this one-instance machine equal the recording's (one
        // Win32_ComputerSystem, one class definition), and the call that ends
        // the enumeration reports what Windows reported.
        u32 rows = 0, returned = 0, end_hr = 0;
        for (;;) {
            end_hr = next(e, 1, returned);
            if (returned == 0) break;
            ++rows;
        }
        EXPECT_EQ(end_hr, hex_field(find_line(contract_, std::string("Q ") + c.label + " next-end"), "hr")) << c.label;
        EXPECT_EQ(std::to_string(rows), text_field(find_line(contract_, std::string("Q ") + c.label + " rows="), "rows"))
            << c.label;
    }
}

TEST_P(WmiComTest, EnumeratorMatchesWindows) {
    const GuestAddr svc = services();
    const auto e_lines = [&](const std::string& tag, usize pass) {
        usize seen = 0;
        for (const auto& l : contract_) {
            if (l.rfind("E flags=", 0) == 0) ++seen;
            if (seen == pass + 1 && l.rfind("E " + tag + " ", 0) == 0) return l;
        }
        return std::string();
    };
    for (usize pass = 0; pass < 2; ++pass) {
        const u32 flags = pass ? 0x30u : 0u;
        GuestAddr e = 0;
        ASSERT_EQ(exec(svc, "WQL", "SELECT * FROM Win32_ComputerSystem", flags, e), 0u);
        for (u32 i = 0; i < 4; ++i) write_ptr(DATA + 0x100 + i * ptr_size(), 0x77);
        u32 returned = 0;
        std::string line = e_lines("next4", pass);
        EXPECT_EQ(next(e, 4, returned), hex_field(line, "hr"));
        EXPECT_EQ(std::to_string(returned), text_field(line, "got"));
        EXPECT_EQ(read_ptr(DATA + 0x100 + ptr_size()) != 0, text_field(line, "slot1") == "set");
        write_ptr(DATA + 0x100, 1);
        line = e_lines("next-after-end", pass);
        EXPECT_EQ(next(e, 1, returned, 0), hex_field(line, "hr"));
        EXPECT_EQ(std::to_string(returned), text_field(line, "got"));
        EXPECT_EQ(read_ptr(DATA + 0x100), 1u);  // untouched
        EXPECT_EQ(method(WmiInterface::EnumWbemClassObject, 3, {e}), hex_field(e_lines("reset", pass), "hr"));
        line = e_lines("next-after-reset", pass);
        EXPECT_EQ(next(e, 1, returned), hex_field(line, "hr"));
        EXPECT_EQ(std::to_string(returned), text_field(line, "got"));
        write_ptr(DATA + 0x70, 0);
        EXPECT_EQ(method(WmiInterface::EnumWbemClassObject, 6, {e, DATA + 0x70}), hex_field(e_lines("clone", pass), "hr"));
        EXPECT_EQ(read_ptr(DATA + 0x70) != 0, text_field(e_lines("clone", pass), "clone") == "set");
        (void)method(WmiInterface::EnumWbemClassObject, 3, {e});
        EXPECT_EQ(method(WmiInterface::EnumWbemClassObject, 7, {e, 0xFFFFFFFFu, 5}), hex_field(e_lines("skip5", pass), "hr"));
        (void)method(WmiInterface::EnumWbemClassObject, 3, {e});
        line = e_lines("next0", pass);
        EXPECT_EQ(next(e, 0, returned), hex_field(line, "hr"));
        EXPECT_EQ(std::to_string(returned), text_field(line, "got"));
        EXPECT_EQ(method(WmiInterface::EnumWbemClassObject, 4, {e, 0xFFFFFFFFu, 1, 0, DATA + 0x60}),
                  hex_field(e_lines("next-null-array", pass), "hr"));
        EXPECT_EQ(method(WmiInterface::EnumWbemClassObject, 4, {e, 0xFFFFFFFFu, 1, DATA + 0x100, 0}),
                  hex_field(e_lines("next-null-returned", pass), "hr"));
    }
}

TEST_P(WmiComTest, ClassObjectMatchesWindows) {
    const GuestAddr svc = services();
    GuestAddr e = 0;
    ASSERT_EQ(exec(svc, "WQL", "SELECT * FROM Win32_ComputerSystem", 0x20, e), 0u);
    u32 returned = 0;
    ASSERT_EQ(next(e, 1, returned), 0u);
    const GuestAddr o = read_ptr(DATA + 0x100);
    ASSERT_NE(o, 0u);
    const GuestAddr var = DATA + 0x300, type = DATA + 0x320, flavor = DATA + 0x324;
    const auto get = [&](std::optional<std::string_view> name, u32 flags, bool with_variant) {
        (void)memory_.write_u16(var, 0);
        (void)memory_.write_u32(type, 0xFFFFFFFFu);
        (void)memory_.write_u32(flavor, 0xFFFFFFFFu);
        const GuestAddr n = name ? wide(DATA + 0xB00, *name) : 0;
        return method(WmiInterface::WbemClassObject, 4, {o, n, flags, with_variant ? var : 0, type, flavor});
    };
    std::string line = find_line(contract_, "O get-missing");
    EXPECT_EQ(get("NoSuchProperty", 0, true), hex_field(line, "hr"));
    EXPECT_EQ(memory_.read_u16(var).value_or(1), std::stoul(text_field(line, "vt")));
    EXPECT_EQ(static_cast<i32>(memory_.read_u32(type).value_or(0)), std::stoi(text_field(line, "cim")));
    line = find_line(contract_, "O get-lowercase");
    EXPECT_EQ(get("name", 0, true), hex_field(line, "hr"));
    EXPECT_EQ(memory_.read_u16(var).value_or(0), std::stoul(text_field(line, "vt")));
    EXPECT_EQ(memory_.read_u32(type).value_or(0), std::stoul(text_field(line, "cim")));
    EXPECT_EQ(get("Name", 0, false), hex_field(find_line(contract_, "O get-null-variant"), "hr"));
    EXPECT_EQ(get(std::nullopt, 0, true), hex_field(find_line(contract_, "O get-null-name"), "hr"));
    EXPECT_EQ(get("Name", 1, true), hex_field(find_line(contract_, "O get-flags1"), "hr"));

    // Property enumeration: the order and the end/unexpected statuses.
    EXPECT_EQ(method(WmiInterface::WbemClassObject, 9, {o, 0, DATA + 0x340, 0, 0, 0}),
              hex_field(find_line(contract_, "O next-without-begin"), "hr"));
    for (const u32 flags : {0x0u, 0x40u, 0x30u, 0x4u, 0x8u, 0x7FFFu}) {
        char prefix[40];
        std::snprintf(prefix, sizeof(prefix), "O enum flags=%x ", flags);
        std::vector<std::string> expected;
        std::string summary;
        for (const auto& l : contract_) {
            if (l.rfind(prefix, 0) != 0) continue;
            if (l.find(" begin=") != std::string::npos) summary = l;
            else expected.push_back(l.substr(l.rfind(' ') + 1));
        }
        ASSERT_FALSE(summary.empty()) << flags;
        const u32 begin = method(WmiInterface::WbemClassObject, 8, {o, flags});
        EXPECT_EQ(begin, hex_field(summary, "begin")) << flags;
        if (begin != 0) continue;
        std::vector<std::string> got;
        for (;;) {
            write_ptr(DATA + 0x340, 0);
            const u32 hr = method(WmiInterface::WbemClassObject, 9, {o, 0, DATA + 0x340, 0, 0, 0});
            if (hr != 0) {
                EXPECT_EQ(hr, hex_field(summary, "after-end")) << flags;
                break;
            }
            got.push_back(read_wide(read_ptr(DATA + 0x340)));
        }
        EXPECT_EQ(got, expected) << flags;
        EXPECT_EQ(method(WmiInterface::WbemClassObject, 10, {o}), 0u);
    }
}

// Learn IWbemClassObject::Get / ::Next: pVal is an [out] the method
// VariantInit's (it is typically an uninitialized stack VARIANT, so the method
// never VariantClear's what it held), and on an error it is left unmodified.
// A VariantClear of a stale VT_BSTR frees a heap block the caller still owns.
TEST_P(WmiComTest, ClassObjectGetInitializesNeverClearsOutVariant) {
    const GuestAddr svc = services();
    GuestAddr e = 0;
    ASSERT_EQ(exec(svc, "WQL", "SELECT * FROM Win32_ComputerSystem", 0x20, e), 0u);
    u32 returned = 0;
    ASSERT_EQ(next(e, 1, returned), 0u);
    const GuestAddr o = read_ptr(DATA + 0x100);
    ASSERT_NE(o, 0u);
    std::vector<std::vector<u64>> guest_calls;
    mgr_.set_guest_call([&](GuestAddr fn, const u64* a, usize n, bool) {
        std::vector<u64> rec{fn};
        rec.insert(rec.end(), a, a + n);
        guest_calls.push_back(std::move(rec));
        return u64{0};
    });
    const GuestAddr var = DATA + 0x300;
    constexpr GuestAddr kStale = 0x00ABCD04;
    const auto stale = [&] {
        (void)memory_.write_u64(var, 0x5555555555550008ull);  // vt=VT_BSTR + junk reserved
        (void)memory_.write_u64(var + 8, kStale);
    };
    const auto touched_var = [&] {
        for (const auto& c : guest_calls)
            for (usize i = 1; i < c.size(); ++i) if (c[i] == var) return true;
        return false;
    };
    // Missing property: an error, so the stale VARIANT stays exactly as it was.
    stale();
    EXPECT_EQ(method(WmiInterface::WbemClassObject, 4, {o, wide(DATA + 0xB00, "NoSuchProperty"), 0, var, 0, 0}),
              hex_field(find_line(contract_, "O get-missing"), "hr"));
    EXPECT_EQ(memory_.read_u64(var).value_or(0), 0x5555555555550008ull);
    EXPECT_EQ(memory_.read_u64(var + 8).value_or(0), kStale);
    // Present property: initialized and filled, the stale BSTR never cleared.
    stale();
    EXPECT_EQ(method(WmiInterface::WbemClassObject, 4, {o, wide(DATA + 0xB00, "Name"), 0, var, 0, 0}), 0u);
    EXPECT_FALSE(touched_var());
    EXPECT_EQ(memory_.read_u16(var).value_or(0), 8u);  // VT_BSTR
    EXPECT_EQ(memory_.read_u16(var + 2).value_or(1), 0u);
    EXPECT_NE(read_ptr(var + 8), kStale);
    EXPECT_EQ(read_wide(read_ptr(var + 8)), "VITREOTEST");
    // Property enumeration (Next) has the same [out] rule.
    ASSERT_EQ(method(WmiInterface::WbemClassObject, 8, {o, 0}), 0u);
    stale();
    EXPECT_EQ(method(WmiInterface::WbemClassObject, 9, {o, 0, 0, var, 0, 0}), 0u);
    EXPECT_FALSE(touched_var());
    EXPECT_NE(read_ptr(var + 8), kStale);
    EXPECT_EQ(method(WmiInterface::WbemClassObject, 10, {o}), 0u);
    mgr_.set_guest_call({});
}

TEST_P(WmiComTest, GetObjectMatchesWindows) {
    const GuestAddr svc = services();
    const GuestAddr p = wide(DATA + 0xC00, "Win32_NoSuchClass");
    write_ptr(DATA + 0x80, 0);
    EXPECT_EQ(method(WmiInterface::WbemServices, 6, {svc, p, 0, 0, DATA + 0x80, 0}),
              hex_field(find_line(contract_, "getobject-badclass"), "hr"));
    EXPECT_EQ(method(WmiInterface::WbemServices, 6, {svc, 0, 0, 0, DATA + 0x80, 0}),
              hex_field(find_line(contract_, "getobject-null hr"), "hr"));
    EXPECT_NE(read_ptr(DATA + 0x80), 0u);
    EXPECT_EQ(method(WmiInterface::WbemServices, 18, {svc, p, 0, 0, DATA + 0x88}),
              hex_field(find_line(contract_, "instenum-badclass"), "hr"));
    EXPECT_EQ(method(WmiInterface::WbemServices, 18, {svc, wide(DATA + 0xD00, "Win32_ComputerSystem"), 1, 0, DATA + 0x88}),
              hex_field(find_line(contract_, "instenum hr"), "hr"));
}

// The query forms wmi_process_probe names one process with: how many rows
// each returns, and GetObject by path.
TEST_P(WmiComTest, ProcessQueriesMatchWindows) {
    const auto lines = probe_lines(is64() ? "wmi_process_probe.expected" : "wmi_process_probe.x86.expected");
    ASSERT_FALSE(lines.empty());
    const GuestAddr svc = services();
    const auto rows = [&](std::string_view query) {
        GuestAddr e = 0;
        EXPECT_EQ(exec(svc, "WQL", query, 0x30, e), 0u) << query;
        u32 count = 0, returned = 0;
        while (e != 0 && next(e, 1, returned) == 0 && returned == 1) ++count;
        return std::to_string(count);
    };
    const auto windows = [&](const std::string& label) {
        const std::string line = find_line(lines, "  " + label + ": ");
        EXPECT_FALSE(line.empty()) << label;
        return line.substr(line.rfind(' ') + 1);
    };
    EXPECT_EQ("one process by ProcessId: rows " + rows("SELECT * FROM Win32_Process WHERE ProcessId = 1312"),
              find_line(lines, "one process by ProcessId"));
    EXPECT_EQ(rows("SELECT * FROM Win32_Process WHERE Handle = 1312"), windows("Handle = number"));
    EXPECT_EQ(rows("SELECT * FROM Win32_Process WHERE Handle = '1312'"), windows("Handle = 'text'"));
    EXPECT_EQ(rows("SELECT * FROM Win32_Process WHERE ProcessId = '1312'"), windows("ProcessId = 'text'"));
    EXPECT_EQ(rows("SELECT ExecutablePath, CommandLine FROM Win32_Process WHERE Name = 'child.exe' "
                   "AND ParentProcessId = 1200"),
              windows("Name and ParentProcessId"));
    // 3 is no process in the probe either.
    EXPECT_EQ(rows("SELECT * FROM Win32_Process WHERE ProcessId = 3"),
              std::string(1, find_line(lines, "  no such process: 0").back()));
    const auto by_path = [&](std::string_view path) {
        write_ptr(DATA + 0x80, 0);
        char text[40];
        const u32 hr = method(WmiInterface::WbemServices, 6, {svc, wide(DATA + 0xC00, path), 0, 0, DATA + 0x80, 0});
        std::snprintf(text, sizeof(text), "%08x %s", hr, read_ptr(DATA + 0x80) ? "set" : "null");
        return std::string(text);
    };
    EXPECT_EQ("  the process: " + by_path("Win32_Process.Handle=\"1312\""), find_line(lines, "  the process: "));
    EXPECT_EQ("  no such process: " + by_path("Win32_Process.Handle=\"3\""), find_line(lines, "  no such process: 8"));
}

INSTANTIATE_TEST_SUITE_P(Bitness, WmiComTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

// --- model ---------------------------------------------------------------------

TEST(WmiModel, LikeOperator) {
    // Learn "LIKE Operator".
    EXPECT_TRUE(wmi::wql_like(u"USB\\VID_1234&PID_5678\\0", u"USB%VID%PID%"));
    EXPECT_TRUE(wmi::wql_like(u"abc", u"a_c"));
    EXPECT_FALSE(wmi::wql_like(u"abbc", u"a_c"));
    EXPECT_TRUE(wmi::wql_like(u"Cat", u"[a-c]at"));
    EXPECT_FALSE(wmi::wql_like(u"Rat", u"[^r]at"));
    EXPECT_TRUE(wmi::wql_like(u"50%", u"50[%]"));
    EXPECT_FALSE(wmi::wql_like(u"500", u"50[%]"));
    EXPECT_TRUE(wmi::wql_like(u"Win32_PnPEntity", u"win32%"));  // case-insensitive
    EXPECT_TRUE(wmi::wql_like(u"", u"%"));
}

TEST(WmiModel, ObjectPathsAndMofTextMatchWindows) {
    // wmi_text_probe.expected: Win32_ComputerSystemProduct (three string keys),
    // Win32_BIOS (string and integer keys), Win32_LogicalDiskToPartition
    // (reference keys) and a projection.
    const auto lines = probe_lines("wmi_text_probe.expected");
    ASSERT_FALSE(lines.empty());
    const auto section = [&](const std::string& query) {
        std::vector<std::string> out;
        bool in = false;
        for (const auto& l : lines) {
            if (l.rfind("== ", 0) == 0) in = l.find(query + " hr=") != std::string::npos;
            else if (in) out.push_back(l);
        }
        return out;
    };
    const auto text_of = [](const std::vector<std::string>& sec) {
        std::string out;
        bool in = false;
        for (const auto& l : sec) {
            std::string s = l;
            if (s.rfind("TEXT<<", 0) == 0) { in = true; s = s.substr(6); }
            if (!in) continue;
            const bool last = s.size() >= 2 && s.substr(s.size() - 2) == ">>";
            if (last) s = s.substr(0, s.size() - 2);
            std::string unescaped;
            for (usize i = 0; i < s.size(); ++i) {
                if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == 'n') { unescaped += '\n'; ++i; }
                else if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == 't') { unescaped += '\t'; ++i; }
                else unescaped += s[i];
            }
            out += unescaped;
            if (last) break;
        }
        return out;
    };
    const auto value_of = [](const std::vector<std::string>& sec, const std::string& key) {
        for (const auto& l : sec) if (l.rfind(key + " ", 0) == 0) return l.substr(key.size() + 1);
        return std::string();
    };

    const auto* product = wmi::find_class(u"ROOT\\CIMV2", u"Win32_ComputerSystemProduct");
    ASSERT_NE(product, nullptr);
    auto inst = wmi::make_instance(*product);
    wmi::set_value(inst, u"Caption", wmi::CimValue::string(u"Computer System Product"));
    wmi::set_value(inst, u"Description", wmi::CimValue::string(u"Computer System Product"));
    wmi::set_value(inst, u"IdentifyingNumber", wmi::CimValue::string(u""));
    wmi::set_value(inst, u"Name", wmi::CimValue::string(u"Standard PC (i440FX + PIIX, 1996)"));
    wmi::set_value(inst, u"UUID", wmi::CimValue::string(u"C92BCE84-8D02-AB24-B8BF-58F786DE83FF"));
    wmi::set_value(inst, u"Vendor", wmi::CimValue::string(u"QEMU"));
    wmi::set_value(inst, u"Version", wmi::CimValue::string(u"pc-i440fx-7.1"));
    const auto sec = section("SELECT * FROM Win32_ComputerSystemProduct");
    const auto obj = wmi::object_from_instance(inst, u"TINY11");
    EXPECT_EQ(wmi::narrow(*wmi::relative_path(obj)), value_of(sec, "RELPATH"));
    EXPECT_EQ(wmi::narrow(std::get<std::u16string>(wmi::system_value(obj, u"__PATH")->v)), value_of(sec, "PATH"));
    EXPECT_EQ(wmi::narrow(wmi::object_text(obj)), text_of(sec));

    // A projection of the three keys: __RELPATH present, __PATH NULL, text of the three.
    auto parsed = wmi::parse_wql(u"SELECT Name,Version,IdentifyingNumber FROM Win32_ComputerSystemProduct", u"ROOT\\CIMV2");
    ASSERT_EQ(parsed.hr, 0u);
    auto run = wmi::run_wql(parsed.query, u"ROOT\\CIMV2", {inst}, u"TINY11");
    ASSERT_EQ(run.objects.size(), 1u);
    const auto psec = section("SELECT Name,Version,IdentifyingNumber FROM Win32_ComputerSystemProduct");
    EXPECT_EQ(wmi::narrow(*wmi::relative_path(run.objects[0])), value_of(psec, "RELPATH"));
    EXPECT_FALSE(wmi::system_value(run.objects[0], u"__PATH").has_value());
    EXPECT_EQ(wmi::narrow(wmi::object_text(run.objects[0])), text_of(psec));

    // Reference keys: quotes and backslashes escaped inside the key value.
    const auto* assoc = wmi::find_class(u"ROOT\\CIMV2", u"Win32_LogicalDiskToPartition");
    ASSERT_NE(assoc, nullptr);
    auto link = wmi::make_instance(*assoc);
    wmi::set_value(link, u"Antecedent", wmi::CimValue::string(
        u"\\\\TINY11\\root\\cimv2:Win32_DiskPartition.DeviceID=\"Disk #0, Partition #1\""));
    wmi::set_value(link, u"Dependent", wmi::CimValue::string(u"\\\\TINY11\\root\\cimv2:Win32_LogicalDisk.DeviceID=\"C:\""));
    wmi::set_value(link, u"EndingAddress", wmi::CimValue::unsigned_integer(535905173503ull));
    wmi::set_value(link, u"StartingAddress", wmi::CimValue::unsigned_integer(122683392ull));
    const auto lsec = section("SELECT * FROM Win32_LogicalDiskToPartition");
    const auto lobj = wmi::object_from_instance(link, u"TINY11");
    EXPECT_EQ(wmi::narrow(*wmi::relative_path(lobj)), value_of(lsec, "RELPATH"));
    EXPECT_EQ(wmi::narrow(wmi::object_text(lobj)), text_of(lsec));
}

TEST(WmiModel, QueryProjectionSystemProperties) {
    // wmi_contract_probe.expected "proj-*": which system properties a
    // projection carries.
    const auto lines = probe_lines("wmi_contract_probe.expected");
    const auto vt_of = [&](const std::string& label, const std::string& prop) {
        const std::string l = find_line(lines, "Q " + label + " obj0  " + prop + " ");
        return std::stoi(text_field(l, "vt"));
    };
    WmiHostFacts f = test_facts();
    const auto instances = vitreo::winapi::build_wmi_instances(f, u"ROOT\\CIMV2");
    const struct { const char* label; const char16_t* query; } cases[] = {
        {"proj-two", u"SELECT Name,Manufacturer FROM Win32_ComputerSystem"},
        {"proj-nonkey", u"SELECT TotalPhysicalMemory FROM Win32_ComputerSystem"},
        {"proj-dup", u"SELECT Name, Name FROM Win32_ComputerSystem"},
        {"proj-system", u"SELECT __PATH FROM Win32_ComputerSystem"},
    };
    for (const auto& c : cases) {
        auto parsed = wmi::parse_wql(c.query, u"ROOT\\CIMV2");
        ASSERT_EQ(parsed.hr, 0u) << c.label;
        auto run = wmi::run_wql(parsed.query, u"ROOT\\CIMV2", instances, f.computer_name);
        ASSERT_EQ(run.objects.size(), 1u) << c.label;
        for (auto prop : wmi::kSystemProperties) {
            const auto v = wmi::system_value(run.objects[0], prop);
            const int vt = vt_of(c.label, wmi::narrow(prop));
            EXPECT_EQ(v.has_value(), vt != 1) << c.label << " " << wmi::narrow(prop);
        }
        const auto count = wmi::system_value(run.objects[0], u"__PROPERTY_COUNT");
        const std::string l = find_line(lines, std::string("Q ") + c.label + " obj0  __PROPERTY_COUNT ");
        EXPECT_EQ(std::get<i64>(count->v), std::stoi(l.substr(l.rfind(' ') + 1))) << c.label;
    }
}

// --- SMBIOS -> instances -----------------------------------------------------------

/// The structure table smbios_dump_probe printed ("T<type> len=N: bytes", strings).
std::vector<u8> smbios_from_dump(const std::vector<std::string>& lines) {
    std::vector<u8> table;
    bool open = false, had_strings = false;
    const auto close = [&] {
        if (!open) return;
        if (!had_strings) table.push_back(0);
        table.push_back(0);
        open = false;
    };
    for (const auto& l : lines) {
        if (l.rfind("T", 0) == 0 && l.find(" len=") != std::string::npos) {
            close();
            std::istringstream in(l.substr(l.find(':') + 1));
            for (std::string b; in >> b;) table.push_back(static_cast<u8>(std::stoul(b, nullptr, 16)));
            open = true;
            had_strings = false;
        } else if (open && l.rfind("  s", 0) == 0) {
            const auto q = l.find('"');
            const std::string s = l.substr(q + 1, l.rfind('"') - q - 1);
            table.insert(table.end(), s.begin(), s.end());
            table.push_back(0);
            had_strings = true;
        }
    }
    close();
    return table;
}

TEST(WmiInstances, SmbiosMappingMatchesWindows) {
    // The QEMU machine's raw SMBIOS table and the WMI values Windows built
    // from it (identity strings that are not SMBIOS-derived were removed
    // from the recording).
    const auto dump = probe_lines("smbios_dump_probe.vm.expected");
    const auto values = probe_lines("wmi_values_probe.vm.expected");
    ASSERT_FALSE(dump.empty());
    ASSERT_FALSE(values.empty());
    WmiHostFacts f;
    f.smbios = smbios_from_dump(dump);
    f.smbios_major = 2;
    f.smbios_minor = 8;
    f.system_bios_version = {u"BOCHS  - 1", u"unknown", u"EDK II - 10000"};
    f.cpu_identifier = u"Intel64 Family 6 Model 151 Stepping 2";
    f.cpu_vendor = u"GenuineIntel";
    f.cpu_name = u"12th Gen Intel(R) Core(TM) i9-12900KF";
    const auto instances = vitreo::winapi::build_wmi_instances(f, u"ROOT\\CIMV2");

    // Property -> source on the QEMU machine, from Learn's MappingStrings.
    const struct { const char16_t* cls; const char* props[24]; } checks[] = {
        {u"Win32_BIOS", {"BiosCharacteristics", "BIOSVersion", "Caption", "Description", "Name",
                         "SMBIOSBIOSVersion", "SoftwareElementID", "Version", "Manufacturer",
                         "ReleaseDate", "SMBIOSMajorVersion", "SMBIOSMinorVersion", "SMBIOSPresent",
                         "EmbeddedControllerMajorVersion", "EmbeddedControllerMinorVersion",
                         "SystemBiosMajorVersion", "SystemBiosMinorVersion", "PrimaryBIOS",
                         "SoftwareElementState", "TargetOperatingSystem", "Status"}},
        {u"Win32_ComputerSystemProduct", {"Caption", "Description", "IdentifyingNumber", "Name", "UUID",
                                          "Vendor", "Version", "SKUNumber"}},
        {u"Win32_Processor", {"AssetTag", "Characteristics", "CpuStatus", "ExtClock", "Family", "Name",
                              "Manufacturer", "Caption", "NumberOfCores", "NumberOfEnabledCore", "ThreadCount",
                              "PartNumber", "ProcessorId", "ProcessorType", "SerialNumber", "SocketDesignation",
                              "UpgradeMethod", "Version", "VoltageCaps", "CurrentVoltage"}},
        {u"Win32_PhysicalMemory", {"BankLabel", "Capacity", "DeviceLocator", "FormFactor", "Manufacturer",
                                   "MemoryType", "SMBIOSMemoryType", "Tag", "TypeDetail", "DataWidth",
                                   "TotalWidth", "Speed", "PartNumber", "SerialNumber"}},
        {u"Win32_ComputerSystem", {"Manufacturer", "Model", "WakeUpType", "ChassisBootupState",
                                   "PowerSupplyState", "ThermalState", "ChassisSKUNumber", "SystemFamily",
                                   "SystemSKUNumber", "AdminPasswordStatus", "KeyboardPasswordStatus",
                                   "PowerOnPasswordStatus", "FrontPanelResetStatus", "ResetCount",
                                   "ResetLimit", "PauseAfterReset", "PCSystemType"}},
    };
    const auto shown = [](const std::optional<wmi::CimValue>& v, u16 cimtype) -> std::string {
        if (!v) return "vt=1";
        const u16 vt = wmi::variant_type_for(cimtype);
        std::string text;
        if (const auto* s = std::get_if<std::u16string>(&v->v)) text = "\"" + wmi::narrow(*s) + "\"";
        else if (const auto* b = std::get_if<bool>(&v->v)) text = *b ? "1" : "0";
        else if (const auto* i = std::get_if<i64>(&v->v)) text = vt == 8 ? "\"" + std::to_string(*i) + "\"" : std::to_string(*i);
        else if (const auto* u = std::get_if<u64>(&v->v)) text = "\"" + std::to_string(*u) + "\"";
        else if (const auto* sa = std::get_if<std::vector<std::u16string>>(&v->v)) {
            text = "[";
            for (usize k = 0; k < sa->size(); ++k) text += (k ? ",\"" : "\"") + wmi::narrow((*sa)[k]) + "\"";
            text += "]";
        } else if (const auto* ia = std::get_if<std::vector<i64>>(&v->v)) {
            text = "[";
            for (usize k = 0; k < ia->size(); ++k) text += (k ? "," : "") + std::to_string((*ia)[k]);
            text += "]";
        }
        return "vt=" + std::to_string(vt) + " " + text;
    };
    for (const auto& c : checks) {
        const wmi::WmiInstance* inst = nullptr;
        for (const auto& i : instances) if (vitreo::ascii_iequals(i.cls->name, c.cls)) { inst = &i; break; }
        ASSERT_NE(inst, nullptr) << wmi::narrow(c.cls);
        for (const char* prop : c.props) {
            if (prop == nullptr) break;
            const std::string l = find_line(values, "Q I " + wmi::narrow(c.cls) + " obj0  " + prop + " ");
            ASSERT_FALSE(l.empty()) << prop;
            const std::string expected = l.substr(l.find(" vt=") + 1);
            const int idx = wmi::find_property(*inst->cls, wmi::widen(prop));
            ASSERT_GE(idx, 0) << prop;
            EXPECT_EQ(shown(inst->values[static_cast<usize>(idx)], inst->cls->props[idx].cimtype), expected)
                << wmi::narrow(c.cls) << "." << prop;
        }
    }
}

// wmi_contract_probe.expected "Q I Win32_VideoController obj0": the properties a
// Windows display adapter with an installed driver fills and the ones it leaves
// NULL. The driver package's values mirror the display class key (winoracle:
// ProviderName "Red Hat, Inc." -> AdapterCompatibility, DriverDateData of
// 11-20-2020 -> DriverDate "20201120000000.000000-000").
TEST(WmiInstances, VideoControllerFillsWhatWindowsFills) {
    const auto lines = probe_lines("wmi_contract_probe.expected");
    ASSERT_FALSE(lines.empty());
    WmiHostFacts f;
    f.computer_name = u"HOST";
    vitreo::winapi::WmiAdapterFacts a;
    a.name = u"Apple M4 Pro";
    a.dedicated_video_memory = 1ull << 30;
    a.driver_version = (32ull << 48) | (101ull << 16) | 5972ull;
    a.pnp_device_id = u"ROOT\\DISPLAY\\0000";
    a.provider_name = u"Red Hat, Inc.";
    a.dac_type = u"Internal";
    a.inf_path = u"oem15.inf";
    a.inf_section = u"QxlDod_Inst";
    a.driver_date = (1605830400ull + 11644473600ull) * 10'000'000ull;  // 2020-11-20 00:00 UTC
    a.width = 1920;
    a.height = 1080;
    a.refresh_hz = 60;
    f.adapters.push_back(a);
    const auto instances = vitreo::winapi::build_wmi_instances(f, u"ROOT\\CIMV2");
    const wmi::WmiInstance* inst = nullptr;
    for (const auto& i : instances)
        if (vitreo::ascii_iequals(i.cls->name, u"Win32_VideoController")) inst = &i;
    ASSERT_NE(inst, nullptr);
    const std::string prefix = "Q I Win32_VideoController obj0  ";
    usize checked = 0;
    for (const auto& l : lines) {
        if (l.rfind(prefix, 0) != 0 || l.compare(prefix.size(), 2, "__") == 0) continue;
        const std::string prop = l.substr(prefix.size(), l.find(' ', prefix.size()) - prefix.size());
        const bool windows_has = std::stoi(l.substr(l.find(" vt=") + 4)) != 1;  // VT_NULL
        const int idx = wmi::find_property(*inst->cls, wmi::widen(prop));
        ASSERT_GE(idx, 0) << prop;
        EXPECT_EQ(inst->values[static_cast<usize>(idx)].has_value(), windows_has) << prop;
        ++checked;
    }
    EXPECT_EQ(checked, 59u);
    const int date = wmi::find_property(*inst->cls, u"DriverDate");
    ASSERT_GE(date, 0);
    ASSERT_TRUE(inst->values[static_cast<usize>(date)].has_value());
    EXPECT_EQ(wmi::narrow(std::get<std::u16string>(inst->values[static_cast<usize>(date)]->v)),
              "20201120000000.000000-000");
    const int compat = wmi::find_property(*inst->cls, u"AdapterCompatibility");
    EXPECT_EQ(wmi::narrow(std::get<std::u16string>(inst->values[static_cast<usize>(compat)]->v)),
              "Red Hat, Inc.");
}

// wmi_process_probe prints, for every property, the Win32 fact it repeats
// ("  PageFileUsage: PagefileUsage, KB"). One process is described by those
// facts here, and each property must hold the fact the recording names.
TEST(WmiInstances, ProcessMatchesWindows) {
    WmiHostFacts f;
    f.computer_name = u"HOST";
    f.product_name = u"Windows 10 Pro";
    f.build = 26200;
    vitreo::winapi::WmiProcessFacts p;
    p.process_id = 4711;
    p.parent_process_id = 815;
    p.session_id = 2;
    p.name = u"a.exe";
    p.executable_path = u"C:\\d\\a.exe";
    p.command_line = u"\"C:\\d\\a.exe\"  wait";
    // 2020-11-20 00:00:00.123456 local, two hours east of UTC.
    p.creation_local_100ns = (1605830400ull + 11644473600ull) * 10'000'000ull + 1'234'567ull;
    p.creation_offset_minutes = 120;
    p.kernel_time = 156250;
    p.user_time = 312500;
    p.thread_count = 3;
    p.handle_count = 44;
    p.base_priority = 8;
    p.page_faults = 1234;
    p.working_set = 5 << 20;
    p.page_file_usage = 3 << 20;
    p.peak_page_file_usage = 4 << 20;
    p.minimum_working_set = 204800;
    p.maximum_working_set = 1413120;
    p.io = vitreo::winapi::WmiProcessFacts::Io{8, 1, 9, 7000, 10, 90};
    f.processes.push_back(p);
    const auto instances = vitreo::winapi::build_wmi_instances(f, u"ROOT\\CIMV2");
    const auto value = [&](std::u16string_view cls, const std::string& prop) {
        for (const auto& i : instances) {
            if (!vitreo::ascii_iequals(i.cls->name, cls)) continue;
            const int idx = wmi::find_property(*i.cls, wmi::widen(prop));
            EXPECT_GE(idx, 0) << prop;
            if (idx < 0) return std::string("no property");
            const auto& v = i.values[static_cast<usize>(idx)];
            if (!v) return std::string("NULL");
            if (const auto* s = std::get_if<std::u16string>(&v->v)) return wmi::narrow(*s);
            if (const auto* n = std::get_if<i64>(&v->v)) return std::to_string(*n);
            if (const auto* n = std::get_if<u64>(&v->v)) return std::to_string(*n);
            return std::string("other type");
        }
        return std::string("no instance");
    };
    const std::map<std::string, std::string> facts = {
        {"NULL", "NULL"},
        {"the image's file name", "a.exe"},
        {"the command line, as given", "\"C:\\d\\a.exe\"  wait"},
        {"the image's path", "C:\\d\\a.exe"},
        {"the class's name", "Win32_Process"},
        {"Win32_ComputerSystem", "Win32_ComputerSystem"},
        {"Win32_OperatingSystem", "Win32_OperatingSystem"},
        {"the computer's name", "HOST"},
        {"Win32_OperatingSystem.Name", value(u"Win32_OperatingSystem", "Name")},
        {"Win32_OperatingSystem.Version", value(u"Win32_OperatingSystem", "Version")},
        {"the process ID in decimal", "4711"},
        {"the process ID", "4711"},
        {"the creator's ID", "815"},
        {"GetProcessTimes' creation time, local, microseconds", "20201120000000.123456+120"},
        {"GetProcessTimes' kernel time", "156250"},
        {"GetProcessTimes' user time", "312500"},
        {"GetProcessHandleCount", "44"},
        {"its threads", "3"},
        {"ProcessIdToSessionId", "2"},
        {"the base priority", "8"},
        {"GetProcessWorkingSetSize's minimum, KB", "200"},
        {"GetProcessWorkingSetSize's maximum, KB", "1380"},
        {"PageFaultCount", "1234"},
        {"WorkingSetSize, as is", "5242880"},
        {"PeakWorkingSetSize, KB", "5120"},
        {"PagefileUsage, KB", "3072"},
        {"PeakPagefileUsage, KB", "4096"},
        {"PrivateUsage, as is", "3145728"},
        {"ReadOperationCount", "8"},
        {"ReadTransferCount", "7000"},
        {"WriteOperationCount", "1"},
        {"WriteTransferCount", "10"},
        {"OtherOperationCount", "9"},
        {"OtherTransferCount", "90"},
    };
    // No source in Vitreo: NULL, named in the log.
    const std::string quotas = "Quota";
    for (const char* recording : {"wmi_process_probe.expected", "wmi_process_probe.x86.expected"}) {
        const auto lines = probe_lines(recording);
        usize checked = 0;
        bool in = false;
        for (const auto& l : lines) {
            if (l.rfind("one process", 0) == 0) { in = true; continue; }
            if (l.rfind("by path", 0) == 0) break;
            const auto colon = l.find(": ");
            if (!in || colon == std::string::npos || l.find(' ', 2) < colon) continue;
            const std::string prop = l.substr(2, colon - 2), fact = l.substr(colon + 2);
            if (prop.rfind(quotas, 0) == 0) {
                EXPECT_EQ(value(u"Win32_Process", prop), "NULL") << prop;
                continue;
            }
            const auto known = facts.find(fact);
            ASSERT_NE(known, facts.end()) << l;
            EXPECT_EQ(value(u"Win32_Process", prop), known->second) << l;
            ++checked;
        }
        EXPECT_EQ(checked, 39u) << recording;
    }
    // The Idle process has a name and no image; a process that cannot be read
    // has no command line.
    f.processes = {{}};
    const auto idle = vitreo::winapi::build_wmi_instances(f, u"ROOT\\CIMV2");
    const auto& row = idle.back();
    ASSERT_TRUE(vitreo::ascii_iequals(row.cls->name, u"Win32_Process"));
    const auto& name = row.values[static_cast<usize>(wmi::find_property(*row.cls, u"Name"))];
    ASSERT_TRUE(name.has_value());
    EXPECT_EQ(wmi::narrow(std::get<std::u16string>(name->v)), "System Idle Process");
    for (const auto* prop : {u"ExecutablePath", u"CommandLine", u"MaximumWorkingSetSize", u"CreationDate"}) {
        EXPECT_FALSE(row.values[static_cast<usize>(wmi::find_property(*row.cls, prop))].has_value());
    }
}

// --- volumes, partitions, network adapters ---------------------------------------

/// "vt=N value" as wmi_storage_net_probe prints a property.
std::string probe_text(const std::optional<wmi::CimValue>& v, u16 cimtype) {
    if (!v) return "vt=1";
    const u16 vt = wmi::variant_type_for(cimtype);
    std::string text;
    if (const auto* s = std::get_if<std::u16string>(&v->v)) text = "\"" + wmi::narrow(*s) + "\"";
    else if (const auto* b = std::get_if<bool>(&v->v)) text = *b ? "1" : "0";
    else if (const auto* i = std::get_if<i64>(&v->v)) {
        text = vt == 8 ? "\"" + std::to_string(*i) + "\"" : std::to_string(static_cast<i32>(*i));
    } else if (const auto* u = std::get_if<u64>(&v->v)) text = "\"" + std::to_string(*u) + "\"";
    return "vt=" + std::to_string(vt) + " " + text;
}

TEST(WmiInstances, StorageAndNetworkMatchWindows) {
    // The QEMU VM (wmi_storage_net_probe.vm.expected) as its Win32 APIs
    // describe it: C: is NTFS (FILE_FILE_COMPRESSION | FILE_VOLUME_QUOTAS),
    // 4 KB clusters, on a 500 GiB disk; one VirtIO adapter up at 10 Gb/s.
    const auto lines = probe_lines("wmi_storage_net_probe.vm.expected");
    ASSERT_FALSE(lines.empty());
    WmiHostFacts f;
    f.computer_name = u"TINY11";
    vitreo::winapi::WmiDriveFacts c;
    c.letter = 'C';
    c.drive_type = 3;
    c.filesystem = u"NTFS";
    c.serial = 3926022361u;
    c.max_component_length = 255;
    c.filesystem_flags = 0x10 | 0x20;
    c.bytes_per_cluster = 4096;
    c.total_bytes = 535782486016ull;
    c.free_bytes = 3073228800ull;
    c.system_drive = true;
    c.volume_guid_path = u"\\\\?\\Volume{652729c8-590b-4585-bc47-2c4d80581cd5}\\";
    f.drives.push_back(c);
    WmiHostFacts::Disk disk;
    disk.model = u"QEMU HARDDISK";
    disk.size_bytes = 500ull << 30;
    disk.partitions = vitreo::winapi::system_disk_partitions(disk.size_bytes, 512, f.drives);
    f.disks.push_back(disk);
    vitreo::winapi::WmiNetAdapterFacts a;
    a.if_index = 9;
    a.if_type = 6;
    a.description = u"Red Hat VirtIO Ethernet Adapter";
    a.friendly_name = u"Ethernet Instance 0 2";
    a.guid = u"{75CF1DD0-DDC3-47EF-ADB7-3051F2F1A6FA}";
    a.mac = {0x52, 0x54, 0x00, 0x7B, 0x2F, 0x8C};
    a.link_speed = 10000000000ull;
    a.connection = a.up = a.hardware = true;
    f.net_adapters.push_back(a);
    const auto instances = vitreo::winapi::build_wmi_instances(f, u"ROOT\\CIMV2");

    const auto find = [&](std::u16string_view cls, const char* prop, const char* value) -> const wmi::WmiInstance* {
        for (const auto& i : instances) {
            if (!vitreo::ascii_iequals(i.cls->name, cls)) continue;
            if (prop == nullptr) return &i;
            const int idx = wmi::find_property(*i.cls, wmi::widen(prop));
            const auto& v = i.values[static_cast<usize>(idx)];
            if (v && std::get<std::u16string>(v->v) == wmi::widen(value)) return &i;
        }
        return nullptr;
    };
    const struct {
        const char* label;
        const wmi::WmiInstance* inst;
        std::vector<std::string> unmodeled;
    } checks[] = {
        {"volume-c", find(u"Win32_Volume", nullptr, nullptr), {}},
        {"mountpoint", find(u"Win32_MountPoint", nullptr, nullptr), {}},
        {"partition-system", find(u"Win32_DiskPartition", "Type", "GPT: System"), {}},
        {"partition-basic", find(u"Win32_DiskPartition", "Type", "GPT: Basic Data"), {}},
        {"drive-to-partition", find(u"Win32_DiskDriveToDiskPartition", nullptr, nullptr), {}},
        {"logical-to-partition", find(u"Win32_LogicalDiskToPartition", nullptr, nullptr), {}},
        // Vitreo has no network devnode or Control\Class adapter key, and
        // its adapter description has no "#n" instance suffix.
        {"netadapter-physical", find(u"Win32_NetworkAdapter", nullptr, nullptr),
         {"Caption", "DeviceID", "Index", "Name", "Manufacturer", "PNPDeviceID", "ServiceName", "TimeOfLastReset"}},
    };
    for (const auto& check : checks) {
        ASSERT_NE(check.inst, nullptr) << check.label;
        int compared = 0;
        const std::string prefix = std::string(check.label) + "  ";
        for (const auto& l : lines) {
            if (l.rfind(prefix, 0) != 0) continue;
            const std::string prop = l.substr(prefix.size(), l.find(' ', prefix.size()) - prefix.size());
            if (std::find(check.unmodeled.begin(), check.unmodeled.end(), prop) != check.unmodeled.end()) continue;
            const int idx = wmi::find_property(*check.inst->cls, wmi::widen(prop));
            ASSERT_GE(idx, 0) << check.label << " " << prop;
            EXPECT_EQ(probe_text(check.inst->values[static_cast<usize>(idx)], check.inst->cls->props[idx].cimtype),
                      l.substr(l.find(" vt=") + 1))
                << check.label << "." << prop;
            ++compared;
        }
        EXPECT_GT(compared, 0) << check.label;
    }

    // The associations resolve both ways (wmi_storage_net_probe "partition-logical").
    auto q = wmi::parse_wql(u"ASSOCIATORS OF {Win32_DiskPartition.DeviceID=\"Disk #0, Partition #1\"} "
                            u"WHERE AssocClass = Win32_LogicalDiskToPartition", u"ROOT\\CIMV2");
    ASSERT_EQ(q.hr, 0u);
    auto run = wmi::run_wql(q.query, u"ROOT\\CIMV2", instances, f.computer_name);
    ASSERT_EQ(run.objects.size(), 1u);
    EXPECT_EQ(wmi::narrow(*wmi::relative_path(run.objects[0])), "Win32_LogicalDisk.DeviceID=\"C:\"");
    q = wmi::parse_wql(u"ASSOCIATORS OF {Win32_DiskDrive.DeviceID=\"\\\\\\\\.\\\\PHYSICALDRIVE0\"} "
                       u"WHERE AssocClass = Win32_DiskDriveToDiskPartition", u"ROOT\\CIMV2");
    ASSERT_EQ(q.hr, 0u);
    run = wmi::run_wql(q.query, u"ROOT\\CIMV2", instances, f.computer_name);
    EXPECT_EQ(run.objects.size(), 2u);
}

} // namespace
