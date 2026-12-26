// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_com_filter_mapper.cpp
/// @brief quartz's Filter Mapper (CLSID_FilterMapper2 / CLSID_FilterMapper)
/// through CoCreateInstance, x86 and x64. The test replays the registration
/// sequence of tools/oracle_probe/dshow_filter_mapper_probe.c against the
/// capsule registry and compares the registry keys, HRESULTs and enumeration
/// lists with the Windows 11 captures
/// tests/oracle_data/dshow_filter_mapper_probe{64,32}.expected, line for
/// line; every guest structure is laid out from the capture's "layout" lines.

#include "com_test_common.hpp"

#include <winapi/com/ole32/filter_mapper.hpp>
#include <winapi/com/ole32/system_device_enum.hpp>

#include <cwctype>
#include <map>
#include <optional>
#include <variant>

namespace {

using vitreo::winapi::DevEnumInterface;
using vitreo::winapi::FilterMapperInterface;

constexpr Guid TG(u32 n) { return Guid{0x5A1E0000u + n, 0x7E57u, 0x4B1Du, {0x9C, 0x0D, 0, 0, 0, 0, 0, 0}}; }

// The probe's throwaway GUIDs.
constexpr Guid kCat = TG(0xC0), kCat2 = TG(0xC1), kCat3 = TG(0xC2), kCat4 = TG(0xC3), kCat5 = TG(0xBF);
constexpr Guid kMajor = TG(0xA0), kSub1 = TG(0xA1), kSub2 = TG(0xA2), kSub3 = TG(0xA3), kSub4 = TG(0xA4),
               kSub5 = TG(0xA5);
constexpr Guid kMedium1 = TG(0xB0), kMedium2 = TG(0xB1), kPinCat = TG(0xD0);
constexpr Guid kFA = TG(0x01), kFB = TG(0x02), kFC = TG(0x03), kFD = TG(0x04), kFE = TG(0x00), kFF = TG(0x06),
               kFG = TG(0x07), kFH = TG(0x08), kFP = TG(0x10), kFQ = TG(0x11), kFConn = TG(0x12),
               kFR = TG(0x13);
constexpr Guid kNull{};

// strmif.h / uuids.h / objidl.h.
constexpr Guid kClsidFilterMapper2{0xCDA42200u, 0xBD88u, 0x11D0u, {0xBD, 0x4E, 0x00, 0xA0, 0xC9, 0x11, 0xCE, 0x86}};
constexpr Guid kClsidFilterMapper{0xE436EBB2u, 0x524Fu, 0x11CEu, {0x9F, 0x53, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70}};
constexpr Guid kIidFM1{0x56A868A3u, 0x0AD4u, 0x11CEu, {0xB0, 0x3A, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70}};
constexpr Guid kIidFM2{0xB79BB0B0u, 0x33C1u, 0x11D1u, {0xAB, 0xE1, 0x00, 0xA0, 0xC9, 0x05, 0xF3, 0x75}};
constexpr Guid kIidFM3{0xB79BB0B1u, 0x33C1u, 0x11D1u, {0xAB, 0xE1, 0x00, 0xA0, 0xC9, 0x05, 0xF3, 0x75}};
constexpr Guid kIidUnknown{0x00000000u, 0x0000u, 0x0000u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidEnumMoniker{0x00000102u, 0x0000u, 0x0000u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidCreateDevEnum{0x29840822u, 0x5B84u, 0x11D0u, {0xBD, 0x3B, 0x00, 0xA0, 0xC9, 0x11, 0xCE, 0x86}};
constexpr Guid kAmCats{0xDA4E3DA0u, 0xD07Du, 0x11D0u, {0xBD, 0x50, 0x00, 0xA0, 0xC9, 0x11, 0xCE, 0x86}};
constexpr Guid kLegacy{0x083863F1u, 0x70DEu, 0x11D0u, {0xBD, 0x40, 0x00, 0xA0, 0xC9, 0x11, 0xCE, 0x86}};

constexpr u32 kPinZero = 1, kPinRenderer = 2, kPinMany = 4, kPinOutput = 8;  // REG_PINFLAG_B_*

std::string gtext(const Guid& g) {
    char b[64];
    std::snprintf(b, sizeof(b), "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g.data1, g.data2, g.data3,
                  g.data4[0], g.data4[1], g.data4[2], g.data4[3], g.data4[4], g.data4[5], g.data4[6], g.data4[7]);
    return b;
}
std::wstring wtext(const Guid& g) {
    const std::string s = gtext(g);
    return std::wstring(s.begin(), s.end());
}
std::string narrow(std::wstring_view w) { return std::string(w.begin(), w.end()); }

class FilterMapperTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr DATA = 0x00100000;
    static constexpr usize DATA_SIZE = 0x80000;
    static constexpr GuestAddr STACK = 0x00200000;
    static constexpr GuestAddr COM = ComCoreManager::COM_SCRATCH_BASE;

    bool is64() const { return GetParam(); }
    GuestAddr ptr_size() const { return is64() ? 8u : 4u; }

    void SetUp() override {
        ASSERT_TRUE(memory_.map_region(DATA, DATA_SIZE, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(STACK, 0x2000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(COM, ComCoreManager::COM_SCRATCH_SIZE,
                                       MemoryProtection::ReadWrite).is_ok());
        if (is64()) cpu_.init_long_mode(); else cpu_.init_protected_mode();
        ASSERT_TRUE(registry_.register_dll("ole32.dll", create_com_core_thunks(mgr_)).is_ok());
        mgr_.set_thunk_registry(&registry_);
        mgr_.set_registry(&capsule_registry_);
        (void)mgr_.co_initialize();
        std::ifstream in(std::filesystem::path(VITREO_ORACLE_PROBE_DIR) /
                         (is64() ? "dshow_filter_mapper_probe64.expected"
                                 : "dshow_filter_mapper_probe32.expected"));
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines_.push_back(line);
        }
        ASSERT_FALSE(lines_.empty());
        for (const auto& line : lines_) {
            if (line.rfind("layout ", 0) == 0) {
                const auto eq = line.find('=');
                layout_[line.substr(7, eq - 7)] = static_cast<GuestAddr>(std::stoul(line.substr(eq + 1)));
            }
        }
        ASSERT_FALSE(layout_.empty());
    }

    // --- guest calls --------------------------------------------------------
    Marshaler call(const std::vector<u64>& a, GuestAddr frame_offset = 0x800) {
        const GuestAddr frame = STACK + frame_offset;
        cpu_.set_sp(frame);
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
    u32 fm(FilterMapperInterface iface, u32 slot, const std::vector<u64>& args) {
        auto m = call(args);
        return vitreo::winapi::filter_mapper_method(mgr_, m, iface, slot);
    }
    u32 de(DevEnumInterface iface, u32 slot, const std::vector<u64>& args) {
        auto m = call(args);
        return vitreo::winapi::devenum_method(mgr_, m, iface, slot);
    }
    bool take_fault() {
        const bool raised = cpu_.pending_raise.active;
        cpu_.pending_raise.active = false;
        return raised;
    }
    /// "<hr>" in the probe's TRY form, "FAULT" when Windows faulted.
    std::string tried(u32 hr) {
        if (take_fault()) return "FAULT";
        char b[16];
        std::snprintf(b, sizeof(b), "hr=%08X", hr);
        return b;
    }

    // --- guest memory -------------------------------------------------------
    GuestAddr alloc(usize n) {
        const GuestAddr at = DATA + next_;
        next_ += (n + 15) & ~usize{15};
        EXPECT_LT(next_, DATA_SIZE);
        const std::vector<Byte> zero(n, Byte{0});
        if (n != 0) (void)memory_.write_bytes(at, zero.data(), n);
        return at;
    }
    GuestAddr g(const Guid& v) {
        const GuestAddr at = alloc(16);
        (void)memory_.write_bytes(at, reinterpret_cast<const Byte*>(&v), 16);
        return at;
    }
    GuestAddr w(std::string_view text) {
        const GuestAddr at = alloc((text.size() + 1) * 2);
        for (usize i = 0; i < text.size(); ++i) (void)memory_.write_u16(at + i * 2, text[i]);
        return at;
    }
    GuestAddr read_ptr(GuestAddr at) {
        return is64() ? memory_.read_u64(at).value_or(0) : memory_.read_u32(at).value_or(0);
    }
    void put_ptr(GuestAddr at, GuestAddr v) {
        if (is64()) (void)memory_.write_u64(at, v); else (void)memory_.write_u32(at, static_cast<u32>(v));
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
    /// A by-value CLSID argument: four stack DWORDs on x86, a pointer on x64.
    void clsid_arg(std::vector<u64>& args, const Guid& v) {
        if (is64()) { args.push_back(g(v)); return; }
        u32 d[4];
        std::memcpy(d, &v, 16);
        for (u32 x : d) args.push_back(x);
    }
    GuestAddr L(const std::string& name) { return layout_.at(name); }

    // REGPINTYPES[] of (major, minor) pointers (nullopt: NULL pointer).
    GuestAddr pin_types(const std::vector<std::pair<std::optional<Guid>, std::optional<Guid>>>& types) {
        const GuestAddr at = alloc(L("REGPINTYPES.size") * std::max<usize>(types.size(), 1));
        for (usize i = 0; i < types.size(); ++i) {
            const GuestAddr e = at + i * L("REGPINTYPES.size");
            put_ptr(e + L("REGPINTYPES.clsMajorType"), types[i].first ? g(*types[i].first) : 0);
            put_ptr(e + L("REGPINTYPES.clsMinorType"), types[i].second ? g(*types[i].second) : 0);
        }
        return at;
    }
    struct Pin1 {
        bool rendered, output, zero, many;
        std::vector<std::pair<std::optional<Guid>, std::optional<Guid>>> types;
    };
    GuestAddr pins1(const std::vector<Pin1>& pins) {
        const GuestAddr sz = L("REGFILTERPINS.size");
        const GuestAddr at = alloc(sz * pins.size());
        for (usize i = 0; i < pins.size(); ++i) {
            const GuestAddr p = at + i * sz;
            put_ptr(p + L("REGFILTERPINS.strName"), w("Pin"));
            (void)memory_.write_u32(p + L("REGFILTERPINS.bRendered"), pins[i].rendered);
            (void)memory_.write_u32(p + L("REGFILTERPINS.bOutput"), pins[i].output);
            (void)memory_.write_u32(p + L("REGFILTERPINS.bZero"), pins[i].zero);
            (void)memory_.write_u32(p + L("REGFILTERPINS.bMany"), pins[i].many);
            put_ptr(p + L("REGFILTERPINS.clsConnectsToFilter"), g(kFConn));
            put_ptr(p + L("REGFILTERPINS.strConnectsToPin"), w("ConnPin"));
            (void)memory_.write_u32(p + L("REGFILTERPINS.nMediaTypes"), static_cast<u32>(pins[i].types.size()));
            put_ptr(p + L("REGFILTERPINS.lpMediaType"), pin_types(pins[i].types));
        }
        return at;
    }
    struct Medium { Guid clsid; u32 dw1, dw2; };
    GuestAddr medium(const Medium& md) {
        const GuestAddr at = alloc(L("REGPINMEDIUM.size"));
        (void)memory_.write_bytes(at + L("REGPINMEDIUM.clsMedium"), reinterpret_cast<const Byte*>(&md.clsid), 16);
        (void)memory_.write_u32(at + L("REGPINMEDIUM.dw1"), md.dw1);
        (void)memory_.write_u32(at + L("REGPINMEDIUM.dw2"), md.dw2);
        return at;
    }
    struct Pin2 {
        u32 flags, instances;
        std::vector<std::pair<std::optional<Guid>, std::optional<Guid>>> types;
        std::vector<Medium> mediums;
        std::optional<Guid> category;
    };
    GuestAddr pins2(const std::vector<Pin2>& pins) {
        const GuestAddr sz = L("REGFILTERPINS2.size");
        const GuestAddr at = alloc(sz * pins.size());
        for (usize i = 0; i < pins.size(); ++i) {
            const GuestAddr p = at + i * sz;
            (void)memory_.write_u32(p + L("REGFILTERPINS2.dwFlags"), pins[i].flags);
            (void)memory_.write_u32(p + L("REGFILTERPINS2.cInstances"), pins[i].instances);
            (void)memory_.write_u32(p + L("REGFILTERPINS2.nMediaTypes"), static_cast<u32>(pins[i].types.size()));
            put_ptr(p + L("REGFILTERPINS2.lpMediaType"), pins[i].types.empty() ? 0 : pin_types(pins[i].types));
            (void)memory_.write_u32(p + L("REGFILTERPINS2.nMediums"), static_cast<u32>(pins[i].mediums.size()));
            GuestAddr meds = 0;
            if (!pins[i].mediums.empty()) {
                meds = alloc(L("REGPINMEDIUM.size") * pins[i].mediums.size());
                for (usize j = 0; j < pins[i].mediums.size(); ++j) {
                    const GuestAddr m = meds + j * L("REGPINMEDIUM.size");
                    (void)memory_.write_bytes(m, reinterpret_cast<const Byte*>(&pins[i].mediums[j].clsid), 16);
                    (void)memory_.write_u32(m + L("REGPINMEDIUM.dw1"), pins[i].mediums[j].dw1);
                    (void)memory_.write_u32(m + L("REGPINMEDIUM.dw2"), pins[i].mediums[j].dw2);
                }
            }
            put_ptr(p + L("REGFILTERPINS2.lpMedium"), meds);
            put_ptr(p + L("REGFILTERPINS2.clsPinCategory"), pins[i].category ? g(*pins[i].category) : 0);
        }
        return at;
    }
    GuestAddr rf2(u32 version, u32 merit, u32 cpins, GuestAddr pins) {
        const GuestAddr at = alloc(L("REGFILTER2.size"));
        (void)memory_.write_u32(at + L("REGFILTER2.dwVersion"), version);
        (void)memory_.write_u32(at + L("REGFILTER2.dwMerit"), merit);
        (void)memory_.write_u32(at + L("REGFILTER2.cPins"), cpins);
        put_ptr(at + L("REGFILTER2.rgPins"), pins);
        return at;
    }

    // --- the mapper ----------------------------------------------------------
    u32 create(const Guid& clsid, GuestAddr outer, const Guid& iid, GuestAddr& object) {
        const GuestAddr args = alloc(0x40);
        (void)memory_.write_bytes(args, reinterpret_cast<const Byte*>(&clsid), 16);
        (void)memory_.write_bytes(args + 0x10, reinterpret_cast<const Byte*>(&iid), 16);
        (void)memory_.write_u64(args + 0x20, 0);
        auto m = call({args, outer, 1, args + 0x10, args + 0x20});
        const u32 hr = mgr_.co_create_instance(m);
        object = read_ptr(args + 0x20);
        return hr;
    }
    GuestAddr qi(FilterMapperInterface iface, GuestAddr self, const Guid& iid, u32* hr_out = nullptr) {
        const GuestAddr out = alloc(8);
        const u32 hr = fm(iface, 0, {self, g(iid), out});
        if (hr_out != nullptr) *hr_out = hr;
        return read_ptr(out);
    }
    u32 register_filter(GuestAddr fm2, const Guid& clsid, const char* name, GuestAddr ppmk,
                        std::optional<Guid> cat, const char* inst, GuestAddr prf2) {
        return fm(FilterMapperInterface::IFilterMapper3, 5,
                  {fm2, g(clsid), name ? w(name) : 0, ppmk, cat ? g(*cat) : 0, inst ? w(inst) : 0, prf2});
    }
    u32 unregister_filter(GuestAddr fm2, std::optional<Guid> cat, const char* inst, const Guid& clsid) {
        return fm(FilterMapperInterface::IFilterMapper3, 4, {fm2, cat ? g(*cat) : 0, inst ? w(inst) : 0, g(clsid)});
    }
    u32 create_category(GuestAddr fm2, const Guid& cat, u32 merit, const char* desc) {
        return fm(FilterMapperInterface::IFilterMapper3, 3, {fm2, g(cat), merit, desc ? w(desc) : 0});
    }

    // --- registry dumps in the probe's format ---------------------------------
    void dump(std::vector<std::string>& out, const std::wstring& path, const std::string& rel) {
        auto key = capsule_registry_.open_key(capsule::HKEY_CLASSES_ROOT, path, false);
        if (key.is_err()) { out.push_back("K " + rel + " missing(2)"); return; }
        out.push_back("K " + rel);
        std::vector<std::string> values;
        for (const auto& name : capsule_registry_.enum_values(key.value()).value_or(std::vector<std::wstring>{})) {
            const auto v = capsule_registry_.query_value(key.value(), name).value();
            std::string line = "  V " + (name.empty() ? std::string("(default)") : narrow(name));
            char b[64];
            if (v.type == capsule::RegType::Sz) {
                const auto& s = std::get<std::wstring>(v.data);
                std::snprintf(b, sizeof(b), " type=1 len=%zu ", (s.size() + 1) * 2);
                line += b + ("\"" + narrow(s) + "\"");
            } else if (v.type == capsule::RegType::Dword) {
                std::snprintf(b, sizeof(b), " type=4 len=4 0x%08X", std::get<u32>(v.data));
                line += b;
            } else {
                const auto& bytes = std::get<std::vector<u8>>(v.data);
                std::snprintf(b, sizeof(b), " type=3 len=%zu ", bytes.size());
                line += b;
                for (u8 x : bytes) { std::snprintf(b, sizeof(b), "%02X", x); line += b; }
            }
            values.push_back(line);
        }
        std::sort(values.begin(), values.end());
        out.insert(out.end(), values.begin(), values.end());
        std::vector<std::wstring> children = capsule_registry_.enum_keys(key.value()).value_or(std::vector<std::wstring>{});
        capsule_registry_.close_key(key.value());
        std::sort(children.begin(), children.end(), [](const std::wstring& a, const std::wstring& b) {
            for (usize i = 0; i < std::min(a.size(), b.size()); ++i) {
                const auto x = std::towupper(static_cast<wint_t>(a[i]));
                const auto y = std::towupper(static_cast<wint_t>(b[i]));
                if (x != y) return x < y;
            }
            return a.size() < b.size();
        });
        for (const auto& c : children) dump(out, path + L"\\" + c, rel + "\\" + narrow(c));
    }
    /// The probe's dump_* for @p label, compared with its capture block.
    void expect_dump(const std::string& label, const std::wstring& path) {
        std::vector<std::string> got;
        const std::string rel = narrow(path);
        dump(got, path, label + ":" + rel);
        EXPECT_EQ(got, expected_block("K " + label + ":" + rel, true)) << label;
    }
    void expect_instance(const std::string& label, const Guid& cat, const std::wstring& inst) {
        expect_dump(label, L"CLSID\\" + wtext(cat) + L"\\Instance\\" + inst);
    }
    void expect_clsid(const std::string& label, const Guid& clsid) { expect_dump(label, L"CLSID\\" + wtext(clsid)); }
    void expect_filter_v1(const std::string& label, const Guid& clsid) {
        expect_dump(label, L"Filter\\" + wtext(clsid));
    }
    /// The capture's lines from the first one starting with @p prefix. For a
    /// registry dump (@p prefix "K <label>:<path>") that is the key line, its
    /// values (sorted per key: the capsule does not keep Windows' creation
    /// order) and its subkeys' lines; otherwise every following line with
    /// the same prefix.
    std::vector<std::string> expected_block(const std::string& prefix, bool registry) {
        std::vector<std::string> out;
        const auto key_line = [&](const std::string& l) {
            return l == prefix || l == prefix + " missing(2)" || l.rfind(prefix + "\\", 0) == 0;
        };
        usize i = from_;
        while (i < lines_.size() && !(registry ? key_line(lines_[i]) : lines_[i].rfind(prefix, 0) == 0)) ++i;
        EXPECT_LT(i, lines_.size()) << prefix;
        std::vector<std::string> values;
        const auto flush = [&] {
            std::sort(values.begin(), values.end());
            out.insert(out.end(), values.begin(), values.end());
            values.clear();
        };
        for (; i < lines_.size(); ++i) {
            const auto& l = lines_[i];
            if (registry) {
                if (key_line(l)) { flush(); out.push_back(l); continue; }
                if (l.rfind("  V ", 0) == 0) { values.push_back(l); continue; }
                break;
            }
            if (l.rfind(prefix, 0) == 0) { out.push_back(l); continue; }
            break;
        }
        flush();
        return out;
    }
    std::string expected_line(const std::string& label) {
        for (usize i = from_; i < lines_.size(); ++i) {
            const auto& l = lines_[i];
            if (l.rfind(label, 0) != 0) continue;
            if (l.size() == label.size() || l[label.size()] == ' ' || l[label.size()] == '=') return l;
        }
        ADD_FAILURE() << "no capture line " << label;
        return {};
    }
    void expect_tried(const std::string& label, u32 hr) {
        EXPECT_EQ(label + " " + tried(hr), expected_line(label));
    }

    // --- enumeration lists -------------------------------------------------------
    std::wstring key_of_display(const std::string& display) {
        // "@device:sw:{category}\<instance>"
        const std::string rest = display.substr(11);
        const auto slash = rest.find('\\');
        const std::string cat = rest.substr(0, slash);
        const std::string inst = rest.substr(slash + 1);
        return L"CLSID\\" + std::wstring(cat.begin(), cat.end()) + L"\\Instance\\" +
               std::wstring(inst.begin(), inst.end());
    }
    std::string reg_sz(const std::wstring& path, const wchar_t* name) {
        auto key = capsule_registry_.open_key(capsule::HKEY_CLASSES_ROOT, path, false);
        if (key.is_err()) return "?";
        auto v = capsule_registry_.query_value(key.value(), name);
        capsule_registry_.close_key(key.value());
        if (v.is_err()) return "?";
        return narrow(std::get<std::wstring>(v.value().data));
    }
    std::string moniker_line(const std::string& label, GuestAddr moniker) {
        const GuestAddr out = alloc(8);
        EXPECT_EQ(de(DevEnumInterface::IMoniker, 20, {moniker, 0, 0, out}), 0u);
        const std::string disp = read_wide(read_ptr(out));
        const std::wstring key = key_of_display(disp);
        return "  " + label + " M name=\"" + reg_sz(key, L"FriendlyName") + "\" clsid=" + reg_sz(key, L"CLSID") +
               " disp=" + disp;
    }
    std::vector<std::string> list_monikers(const std::string& label, GuestAddr e) {
        std::vector<std::string> out;
        const GuestAddr slot = alloc(8), got = alloc(4);
        while (fm(FilterMapperInterface::IEnumMoniker, 3, {e, 1, slot, got}) == 0) {
            const GuestAddr mk = read_ptr(slot);
            const std::string line = moniker_line(label, mk);
            if (line.find("name=\"VitreoProbe") != std::string::npos) out.push_back(line);
            (void)de(DevEnumInterface::IMoniker, 2, {mk});
        }
        out.push_back("  " + label + " end");
        return out;
    }
    struct Query {
        u32 flags = 0; bool exact = false; u32 merit = 0; bool in_needed = false; u32 cin = 0;
        std::vector<Guid> in; std::optional<Medium> med_in; std::optional<Guid> cat_in; bool render = false;
        bool out_needed = false; u32 cout = 0; std::vector<Guid> out; std::optional<Medium> med_out;
        std::optional<Guid> cat_out;
    };
    GuestAddr guids(const std::vector<Guid>& v) {
        if (v.empty()) return 0;
        const GuestAddr at = alloc(16 * v.size());
        for (usize i = 0; i < v.size(); ++i) (void)memory_.write_bytes(at + 16 * i, reinterpret_cast<const Byte*>(&v[i]), 16);
        return at;
    }
    GuestAddr enum2(GuestAddr fm2, const Query& q, u32& hr) {
        const GuestAddr out = alloc(8);
        hr = fm(FilterMapperInterface::IFilterMapper3, 6,
                {fm2, out, q.flags, q.exact, q.merit, q.in_needed, q.cin, guids(q.in),
                 q.med_in ? medium(*q.med_in) : 0, q.cat_in ? g(*q.cat_in) : 0, q.render, q.out_needed, q.cout,
                 guids(q.out), q.med_out ? medium(*q.med_out) : 0, q.cat_out ? g(*q.cat_out) : 0});
        return read_ptr(out);
    }
    /// The probe's match(): "<label> hr=.. enum=set" then the listing.
    void expect_match(GuestAddr fm2, const std::string& label, const Query& q) {
        u32 hr = 0;
        const GuestAddr e = enum2(fm2, q, hr);
        char b[64];
        std::snprintf(b, sizeof(b), " hr=%08X enum=%s", hr, e ? "set" : "null");
        std::vector<std::string> got{label + b};
        if (e != 0) {
            const auto listed = list_monikers(label, e);
            got.insert(got.end(), listed.begin(), listed.end());
            (void)fm(FilterMapperInterface::IEnumMoniker, 2, {e});
        }
        std::vector<std::string> want{expected_line(label)};
        const auto listed = expected_block("  " + label + " ", false);
        want.insert(want.end(), listed.begin(), listed.end());
        EXPECT_EQ(got, want) << label;
    }
    std::vector<std::string> list_v1(const std::string& label, GuestAddr e) {
        std::vector<std::string> out;
        const GuestAddr slot = alloc(8), got = alloc(4);
        while (fm(FilterMapperInterface::IEnumRegFilters, 3, {e, 1, slot, got}) == 0 &&
               memory_.read_u32(got).value_or(0) == 1) {
            const GuestAddr rf = read_ptr(slot);
            Guid c{};
            (void)memory_.read_bytes(rf, reinterpret_cast<Byte*>(&c), 16);
            const std::string name = read_wide(read_ptr(rf + L("REGFILTER.Name")));
            if (name.rfind("VitreoProbe", 0) == 0) {
                out.push_back("  " + label + " R name=\"" + name + "\" clsid=" + gtext(c));
            }
        }
        out.push_back("  " + label + " end");
        return out;
    }
    void expect_v1_list(GuestAddr fm1, const std::string& label, bool inn, const Guid& im, const Guid& is,
                        bool render, bool outn, const Guid& om, const Guid& os, u32 merit) {
        std::vector<u64> args{fm1};
        const GuestAddr out = alloc(8);
        args.push_back(out);
        args.push_back(merit);
        args.push_back(inn);
        clsid_arg(args, im);
        clsid_arg(args, is);
        args.push_back(render);
        args.push_back(outn);
        clsid_arg(args, om);
        clsid_arg(args, os);
        const u32 hr = fm(FilterMapperInterface::IFilterMapper, 10, args);
        char b[32];
        std::snprintf(b, sizeof(b), " hr=%08X", hr);
        std::vector<std::string> got{label + b};
        const auto listed = list_v1(label, read_ptr(out));
        got.insert(got.end(), listed.begin(), listed.end());
        std::vector<std::string> want{expected_line(label)};
        const auto wl = expected_block("  " + label + " ", false);
        want.insert(want.end(), wl.begin(), wl.end());
        EXPECT_EQ(got, want) << label;
    }
    std::vector<u64> v1_args(GuestAddr fm1, std::initializer_list<std::variant<u64, Guid>> list) {
        std::vector<u64> args{fm1};
        for (const auto& a : list) {
            if (std::holds_alternative<Guid>(a)) clsid_arg(args, std::get<Guid>(a));
            else args.push_back(std::get<u64>(a));
        }
        return args;
    }
    u32 v1(GuestAddr fm1, u32 slot, std::initializer_list<std::variant<u64, Guid>> list) {
        return fm(FilterMapperInterface::IFilterMapper, slot, v1_args(fm1, list));
    }
    void delete_tree(const std::wstring& path) {
        auto key = capsule_registry_.open_key(capsule::HKEY_CLASSES_ROOT, path, false);
        if (key.is_err()) return;
        auto children = capsule_registry_.enum_keys(key.value()).value_or(std::vector<std::wstring>{});
        capsule_registry_.close_key(key.value());
        for (const auto& c : children) delete_tree(path + L"\\" + c);
        const auto cut = path.rfind(L'\\');
        auto parent = capsule_registry_.open_key(capsule::HKEY_CLASSES_ROOT, path.substr(0, cut), false);
        if (parent.is_ok()) {
            (void)capsule_registry_.delete_key(parent.value(), path.substr(cut + 1));
            capsule_registry_.close_key(parent.value());
        }
    }

    /// A mapper and its three interfaces, as the probe's main() makes them.
    void make_mapper(GuestAddr& unk, GuestAddr& fm1, GuestAddr& fm2, GuestAddr& fm3) {
        ASSERT_EQ(create(kClsidFilterMapper2, 0, kIidUnknown, unk), 0u);
        fm2 = qi(FilterMapperInterface::InnerUnknown, unk, kIidFM2);
        fm1 = qi(FilterMapperInterface::InnerUnknown, unk, kIidFM1);
        fm3 = qi(FilterMapperInterface::InnerUnknown, unk, kIidFM3);
        ASSERT_NE(fm1, 0u);
        ASSERT_NE(fm2, 0u);
        ASSERT_EQ(fm2, fm3);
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
    std::vector<std::string> lines_;
    std::map<std::string, GuestAddr> layout_;
    usize next_ = 0x100;
    usize from_ = 0;  // capture line where lookups start (labels repeat across sections)
    void start_at(const std::string& marker) {
        from_ = static_cast<usize>(std::find(lines_.begin(), lines_.end(), marker) - lines_.begin());
        ASSERT_LT(from_, lines_.size()) << marker;
    }
};

TEST_P(FilterMapperTest, IdentitiesAndReferenceCounts) {
    GuestAddr unk = 0, fm1 = 0, fm2 = 0, fm3 = 0;
    make_mapper(unk, fm1, fm2, fm3);
    EXPECT_NE(unk, fm1);
    EXPECT_NE(unk, fm2);
    EXPECT_NE(fm1, fm2);
    // printf evaluates its arguments right to left: Release, then AddRef.
    const u32 r = fm(FilterMapperInterface::InnerUnknown, 2, {unk});
    const u32 a = fm(FilterMapperInterface::InnerUnknown, 1, {unk});
    EXPECT_EQ("addref_unk=" + std::to_string(a) + " release_unk=" + std::to_string(r), expected_line("addref_unk=4"));
    const u32 r1 = fm(FilterMapperInterface::IFilterMapper, 2, {fm1});
    const u32 a1 = fm(FilterMapperInterface::IFilterMapper, 1, {fm1});
    EXPECT_EQ("addref_fm1=" + std::to_string(a1) + " release_fm1=" + std::to_string(r1),
              expected_line("addref_fm1=4"));
    u32 hr = 0;
    EXPECT_EQ(qi(FilterMapperInterface::IFilterMapper3, fm2, kIidEnumMoniker, &hr), 0u);
    EXPECT_EQ(expected_line("x3_fm2_qi_other"), "x3_fm2_qi_other hr=" + [&] { char b[16]; std::snprintf(b, sizeof(b), "%08X", hr); return std::string(b); }() + " out=null");
    expect_tried("x3_fm2_qi_null_out", fm(FilterMapperInterface::IFilterMapper3, 0, {fm2, g(kIidFM1), 0}));
    EXPECT_EQ(qi(FilterMapperInterface::IFilterMapper, fm1, kIidUnknown), unk);
    // Release everything the way the probe does; the object goes away at 0.
    (void)fm(FilterMapperInterface::IFilterMapper, 2, {fm1});
    (void)fm(FilterMapperInterface::IFilterMapper, 2, {fm1});
    (void)fm(FilterMapperInterface::IFilterMapper3, 2, {fm2});
    (void)fm(FilterMapperInterface::IFilterMapper3, 2, {fm3});
    EXPECT_EQ("final_release=" + std::to_string(fm(FilterMapperInterface::InnerUnknown, 2, {unk})),
              expected_line("final_release=0"));
    GuestAddr other = 0;
    char b[32];
    std::snprintf(b, sizeof(b), "fm1_create hr=%08X", create(kClsidFilterMapper, 0, kIidFM2, other));
    EXPECT_EQ(std::string(b), expected_line("fm1_create"));
    EXPECT_NE(other, 0u);
}

TEST_P(FilterMapperTest, RegistrationLayoutAndMatching) {
    GuestAddr unk = 0, fm1 = 0, fm2 = 0, fm3 = 0;
    make_mapper(unk, fm1, fm2, fm3);
    // The capsule lists "DirectShow Filters" the way Windows does.
    {
        auto key = capsule_registry_.open_key(
            capsule::HKEY_CLASSES_ROOT, L"CLSID\\" + wtext(kAmCats) + L"\\Instance\\" + wtext(kLegacy), false);
        ASSERT_TRUE(key.is_ok());
        capsule_registry_.close_key(key.value());
    }

    // CreateCategory
    expect_tried("cat_create", create_category(fm2, kCat, 0x00600000, "VitreoProbe Category"));
    expect_instance("cat", kAmCats, wtext(kCat));
    expect_clsid("cat", kCat);
    expect_tried("cat_create_again", create_category(fm2, kCat, 0x00500000, "VitreoProbe Category Renamed"));
    expect_instance("cat_again", kAmCats, wtext(kCat));
    expect_tried("cat3_create", create_category(fm2, kCat3, 0x00100000, "VitreoProbe Low Category"));
    expect_tried("cat_create_null_desc", create_category(fm2, kCat2, 0x00600000, nullptr));
    expect_instance("cat_null_desc", kAmCats, wtext(kCat2));
    delete_tree(L"CLSID\\" + wtext(kAmCats) + L"\\Instance\\" + wtext(kCat2));  // as the probe does

    // RegisterFilter, REGFILTERPINS
    const GuestAddr pA = pins1({{false, false, false, false, {{kMajor, kSub1}}},
                                {false, true, false, false, {{kMajor, kSub2}, {kMajor, kNull}}}});
    expect_tried("reg_v1_A", register_filter(fm2, kFA, "VitreoProbe A", 0, kCat, nullptr, rf2(1, 0x00600000, 2, pA)));
    expect_instance("A", kCat, wtext(kFA));
    expect_clsid("A", kFA);
    expect_filter_v1("A", kFA);
    const GuestAddr pE = pins1({{true, false, true, true, {{kMajor, kSub1}}}});
    expect_tried("reg_v1_E", register_filter(fm2, kFE, "VitreoProbe E", 0, kCat, nullptr, rf2(1, 0x00600000, 1, pE)));
    expect_instance("E", kCat, wtext(kFE));

    // RegisterFilter, REGFILTERPINS2
    const std::vector<Pin2> pinsB{
        {kPinZero | kPinRenderer, 0, {{kMajor, kSub1}, {kMajor, kSub3}}, {{kMedium1, 7, 9}}, std::nullopt},
        {kPinOutput | kPinMany, 3, {{kMajor, kSub2}}, {{kMedium1, 1, 2}, {kMedium2, 3, 4}}, kPinCat}};
    const GuestAddr pB = pins2(pinsB);
    expect_tried("reg_v2_B", register_filter(fm2, kFB, "VitreoProbe B", 0, kCat, "MyInstance", rf2(2, 0x00800000, 2, pB)));
    expect_instance("B", kCat, L"MyInstance");
    expect_clsid("B", kFB);
    expect_tried("reg_v3_C", register_filter(fm2, kFC, "VitreoProbe C", 0, kCat, nullptr, rf2(3, 0x00400000, 2, pB)));
    expect_instance("C", kCat, wtext(kFC));
    expect_tried("reg_v0", register_filter(fm2, kFQ, "VitreoProbe Q", 0, kCat, nullptr, rf2(0, 0x00400000, 0, 0)));
    expect_instance("Q_v0", kCat, wtext(kFQ));
    expect_tried("reg_v4", register_filter(fm2, kFQ, "VitreoProbe Q", 0, kCat, nullptr, rf2(4, 0x00400000, 0, 0)));
    expect_instance("Q_v4", kCat, wtext(kFQ));
    expect_tried("reg_v2_D_nullcat", register_filter(fm2, kFD, "VitreoProbe D", 0, std::nullopt, nullptr, rf2(2, 0x00200001, 0, 0)));
    expect_instance("D", kLegacy, wtext(kFD));
    expect_clsid("D", kFD);
    expect_tried("reg_v2_G_uncreated_cat", register_filter(fm2, kFG, "VitreoProbe G", 0, kCat2, nullptr, rf2(2, 0x00600000, 1, pB)));
    expect_instance("G", kCat2, wtext(kFG));
    expect_clsid("G_cat2", kCat2);
    expect_tried("reg_v2_H_lowcat", register_filter(fm2, kFH, "VitreoProbe H", 0, kCat3, nullptr, rf2(2, 0x00600000, 1, pB)));
    expect_tried("reg_null_prf2", register_filter(fm2, kFQ, "VitreoProbe Q", 0, kCat, nullptr, 0));
    expect_instance("Q_nullprf2", kCat, wtext(kFQ));
    expect_tried("reg_null_name", register_filter(fm2, kFQ, nullptr, 0, kCat, nullptr, rf2(2, 0x00600000, 0, 0)));
    expect_instance("Q_nullname", kCat, wtext(kFQ));
    delete_tree(L"CLSID\\" + wtext(kCat) + L"\\Instance\\" + wtext(kFQ));
    const GuestAddr pbad = pins2({{0, 0, {{std::nullopt, std::nullopt}}, {}, std::nullopt}});
    expect_tried("reg_null_pintype_guids", register_filter(fm2, kFQ, "VitreoProbe Q", 0, kCat, nullptr, rf2(2, 0x00600000, 1, pbad)));
    expect_instance("Q_nulltypes", kCat, wtext(kFQ));
    delete_tree(L"CLSID\\" + wtext(kCat) + L"\\Instance\\" + wtext(kFQ));

    // *ppMoniker out, then in
    const GuestAddr ppmk = alloc(8);
    expect_tried("reg_F_moniker_out", register_filter(fm2, kFF, "VitreoProbe F", ppmk, kCat, nullptr, rf2(2, 0x00600000, 1, pB)));
    const GuestAddr mk = read_ptr(ppmk);
    EXPECT_EQ(std::string("F_moniker=") + (mk ? "set" : "null"), expected_line("F_moniker=set"));
    expect_instance("F", kCat, wtext(kFF));
    ASSERT_NE(mk, 0u);
    EXPECT_EQ(moniker_line("F_out", mk), expected_block("  F_out M", false).at(0));
    EXPECT_EQ(vitreo::winapi::devenum_add_ref(mgr_, mk), 2u);
    expect_tried("reg_F_moniker_in", register_filter(fm2, kFF, "VitreoProbe F2", ppmk, kCat3, "Other", rf2(2, 0x00500000, 0, 0)));
    EXPECT_EQ(std::string("F_moniker_in_after=") + (read_ptr(ppmk) == 0 ? "null" : "set"),
              expected_line("F_moniker_in_after=null"));
    expect_instance("F_in", kCat, wtext(kFF));
    expect_instance("F_in_other", kCat3, L"Other");
    EXPECT_EQ(moniker_line("F_in", mk), expected_block("  F_in M", false).at(0));
    EXPECT_EQ("F_in_release=" + std::to_string(vitreo::winapi::devenum_release(mgr_, mk)),
              expected_line("F_in_release=1"));

    // EnumMatchingFilters (IFilterMapper2)
    const std::vector<Guid> in_s1{kMajor, kSub1}, in_null_sub{kMajor, kNull}, in_all{kNull, kNull},
        in_two{kMajor, kSub3, kMajor, kSub2}, out_s2{kMajor, kSub2}, out_s3{kMajor, kSub3},
        in_sub_only{kNull, kSub1};
    const Medium med1{kMedium1, 7, 9}, med1b{kMedium1, 1, 2}, med1x{kMedium1, 0, 0};
    const auto in = [](std::vector<Guid> types, u32 n) { Query q; q.in_needed = true; q.cin = n; q.in = std::move(types); return q; };
    const auto outq = [](std::vector<Guid> types, u32 n) { Query q; q.out_needed = true; q.cout = n; q.out = std::move(types); return q; };
    Query q;
    expect_match(fm2, "em_in_s1", in(in_s1, 1));
    q = in(in_s1, 1); q.exact = true; expect_match(fm2, "em_in_s1_exact", q);
    expect_match(fm2, "em_in_nullsub", in(in_null_sub, 1));
    q = in(in_null_sub, 1); q.exact = true; expect_match(fm2, "em_in_nullsub_exact", q);
    expect_match(fm2, "em_in_subonly", in(in_sub_only, 1));
    expect_match(fm2, "em_in_all", in(in_all, 1));
    q = in(in_all, 1); q.exact = true; expect_match(fm2, "em_in_all_exact", q);
    expect_match(fm2, "em_in_needed_notypes", in({}, 0));
    q = in(in_s1, 1); q.in_needed = false; expect_match(fm2, "em_in_notneeded_s1", q);
    expect_match(fm2, "em_in_two", in(in_two, 2));
    q = in(in_s1, 1); q.render = true; expect_match(fm2, "em_in_s1_render", q);
    q = in(in_s1, 1); q.merit = 0x00600001; expect_match(fm2, "em_in_s1_merit600001", q);
    q = in(in_s1, 1); q.merit = 0x00600000; expect_match(fm2, "em_in_s1_merit600000", q);
    q = in(in_s1, 1); q.med_in = med1; expect_match(fm2, "em_in_s1_med1", q);
    q = in(in_s1, 1); q.med_in = med1x; expect_match(fm2, "em_in_s1_med1x", q);
    q = in(in_s1, 1); q.cat_in = kPinCat; expect_match(fm2, "em_in_s1_catin", q);
    expect_match(fm2, "em_out_s2", outq(out_s2, 1));
    expect_match(fm2, "em_out_s3", outq(out_s3, 1));
    q = outq(out_s3, 1); q.exact = true; expect_match(fm2, "em_out_s3_exact", q);
    q = outq(out_s2, 1); q.med_out = med1b; expect_match(fm2, "em_out_s2_med1b", q);
    q = outq(out_s2, 1); q.cat_out = kPinCat; expect_match(fm2, "em_out_s2_catout", q);
    q = outq({}, 0); q.cat_out = kPinCat; expect_match(fm2, "em_out_catout_only", q);
    q = in(in_s1, 1); q.out_needed = true; q.cout = 1; q.out = out_s2; expect_match(fm2, "em_in_s1_out_s2", q);
    expect_match(fm2, "em_nothing", Query{});
    q = Query{}; q.merit = 0x00200001; expect_match(fm2, "em_nothing_merit200001", q);
    q = Query{}; q.merit = 0x00200002; expect_match(fm2, "em_nothing_merit200002", q);
    q = Query{}; q.flags = 1; expect_match(fm2, "em_flags1", q);
    q = Query{}; q.flags = 0x80000000u; expect_match(fm2, "em_flags80000000", q);
    {
        u32 hr = 0;
        q = in({}, 1);  // cInputTypes 1, pInputTypes NULL
        (void)enum2(fm2, q, hr);
        EXPECT_EQ("em_cin1_null " + tried(hr), expected_line("em_cin1_null"));
    }
    expect_tried("em_null_ppenum", fm(FilterMapperInterface::IFilterMapper3, 6,
                                      {fm2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
    {
        // The IEnumMoniker contract.
        u32 hr = 0;
        const GuestAddr e = enum2(fm2, in(in_s1, 1), hr);
        ASSERT_NE(e, 0u);
        const GuestAddr arr = alloc(64), got = alloc(4);
        char b[64];
        std::snprintf(b, sizeof(b), "enum_next0 hr=%08X", fm(FilterMapperInterface::IEnumMoniker, 3, {e, 0, arr, got}));
        EXPECT_EQ(std::string(b), expected_line("enum_next0"));
        expect_tried("enum_next2_nullfetched", fm(FilterMapperInterface::IEnumMoniker, 3, {e, 2, arr, 0}));
        EXPECT_EQ(fm(FilterMapperInterface::IEnumMoniker, 5, {e}), 0u);
        std::snprintf(b, sizeof(b), "enum_skip1000 hr=%08X", fm(FilterMapperInterface::IEnumMoniker, 4, {e, 1000}));
        EXPECT_EQ(std::string(b), expected_line("enum_skip1000"));
        // The capture's got= is the value printf read before the call (99).
        std::snprintf(b, sizeof(b), "enum_next_end hr=%08X got=99", fm(FilterMapperInterface::IEnumMoniker, 3, {e, 1, arr, got}));
        EXPECT_EQ(std::string(b), expected_line("enum_next_end"));
        std::snprintf(b, sizeof(b), "enum_reset hr=%08X", fm(FilterMapperInterface::IEnumMoniker, 5, {e}));
        EXPECT_EQ(std::string(b), expected_line("enum_reset"));
        std::snprintf(b, sizeof(b), "enum_clone hr=%08X", fm(FilterMapperInterface::IEnumMoniker, 6, {e, alloc(8)}));
        EXPECT_EQ(std::string(b), expected_line("enum_clone"));
        expect_tried("enum_clone_null", fm(FilterMapperInterface::IEnumMoniker, 6, {e, 0}));
        const GuestAddr x = alloc(8);
        hr = fm(FilterMapperInterface::IEnumMoniker, 0, {e, g(kIidUnknown), x});
        std::snprintf(b, sizeof(b), "enum_qi_unknown hr=%08X same=%d", hr, read_ptr(x) == e ? 1 : 0);
        EXPECT_EQ(std::string(b), expected_line("enum_qi_unknown"));
        (void)fm(FilterMapperInterface::InnerUnknown, 2, {read_ptr(x)});
        (void)fm(FilterMapperInterface::IEnumMoniker, 2, {e});
    }

    // IFilterMapper
    expect_tried("v1_reg_P", v1(fm1, 3, {kFP, w("VitreoProbe P"), u64{0x00600000}}));
    expect_filter_v1("P", kFP);
    expect_clsid("P", kFP);
    expect_instance("P", kLegacy, wtext(kFP));
    expect_tried("v1_reg_P_again", v1(fm1, 3, {kFP, w("VitreoProbe P"), u64{0x00500000}}));
    expect_clsid("P_again", kFP);
    expect_tried("v1_pin_in", v1(fm1, 5, {kFP, w("In"), u64{0}, u64{0}, u64{0}, u64{0}, kNull, u64{0}}));
    expect_tried("v1_pin_out", v1(fm1, 5, {kFP, w("Out"), u64{1}, u64{1}, u64{1}, u64{1}, kFConn, w("ConnPin")}));
    expect_tried("v1_pin_in_again", v1(fm1, 5, {kFP, w("In"), u64{0}, u64{0}, u64{0}, u64{0}, kNull, u64{0}}));
    expect_tried("v1_pin_unreg_filter", v1(fm1, 5, {kFQ, w("In"), u64{0}, u64{0}, u64{0}, u64{0}, kNull, u64{0}}));
    expect_clsid("Q_pin_unreg", kFQ);
    expect_tried("v1_pintype_in", v1(fm1, 6, {kFP, w("In"), kMajor, kSub1}));
    expect_tried("v1_pintype_out", v1(fm1, 6, {kFP, w("Out"), kMajor, kSub2}));
    expect_tried("v1_pintype_out_null", v1(fm1, 6, {kFP, w("Out"), kMajor, kNull}));
    expect_tried("v1_pintype_nopin", v1(fm1, 6, {kFP, w("Nope"), kMajor, kSub1}));
    expect_clsid("P_pins", kFP);
    expect_instance("P_pins", kLegacy, wtext(kFP));
    expect_filter_v1("P_pins", kFP);
    const GuestAddr mrid = alloc(16);
    expect_tried("v1_reg_instance", v1(fm1, 4, {kFP, w("VitreoProbe P Instance"), u64{mrid}}));
    Guid mrid_value{};
    (void)memory_.read_bytes(mrid, reinterpret_cast<Byte*>(&mrid_value), 16);
    EXPECT_EQ("mrid_nonnull=" + std::to_string(std::memcmp(&mrid_value, &kNull, 16) != 0 ? 1 : 0),
              expected_line("mrid_nonnull=0"));
    expect_clsid("P_inst", kFP);
    expect_tried("v1_reg_instance_null_out", v1(fm1, 4, {kFP, w("VitreoProbe P Instance2"), u64{0}}));

    {
        std::vector<u64> args{fm1};
        const GuestAddr out = alloc(8);
        args.push_back(out);
        args.push_back(0);
        args.push_back(1);
        clsid_arg(args, kMajor);
        clsid_arg(args, kSub1);
        args.push_back(0);
        args.push_back(0);
        clsid_arg(args, kNull);
        clsid_arg(args, kNull);
        expect_tried("v1_enum_in_s1", fm(FilterMapperInterface::IFilterMapper, 10, args));
        const GuestAddr er = read_ptr(out);
        EXPECT_EQ(list_v1("v1_enum_in_s1", er), expected_block("  v1_enum_in_s1 ", false));
        const GuestAddr rf = alloc(32), fetched = alloc(4);
        char b[64];
        std::snprintf(b, sizeof(b), "v1_enum_next0 hr=%08X", fm(FilterMapperInterface::IEnumRegFilters, 3, {er, 0, rf, fetched}));
        EXPECT_EQ(std::string(b), expected_line("v1_enum_next0"));
        expect_tried("v1_enum_next2_nullfetched", fm(FilterMapperInterface::IEnumRegFilters, 3, {er, 2, rf, 0}));
        std::snprintf(b, sizeof(b), "v1_enum_reset hr=%08X", fm(FilterMapperInterface::IEnumRegFilters, 5, {er}));
        EXPECT_EQ(std::string(b), expected_line("v1_enum_reset"));
        std::snprintf(b, sizeof(b), "v1_enum_skip1 hr=%08X", fm(FilterMapperInterface::IEnumRegFilters, 4, {er, 1}));
        EXPECT_EQ(std::string(b), expected_line("v1_enum_skip1"));
        const GuestAddr c = alloc(8);
        const u32 hr = fm(FilterMapperInterface::IEnumRegFilters, 6, {er, c});
        std::snprintf(b, sizeof(b), "v1_enum_clone hr=%08X clone=%s", hr, read_ptr(c) ? "set" : "null");
        EXPECT_EQ(std::string(b), expected_line("v1_enum_clone"));
        (void)fm(FilterMapperInterface::IEnumRegFilters, 5, {er});
        const u32 hr4 = fm(FilterMapperInterface::IEnumRegFilters, 3, {er, 4, rf, fetched});
        std::snprintf(b, sizeof(b), "v1_enum_next4 hr=%08X got=%u", hr4, memory_.read_u32(fetched).value_or(0));
        EXPECT_EQ(std::string(b), expected_line("v1_enum_next4"));
        const GuestAddr first = read_ptr(rf);
        std::snprintf(b, sizeof(b), "v1_regfilter_name_offset=%lld",
                      static_cast<long long>(read_ptr(first + L("REGFILTER.Name")) - first));
        EXPECT_EQ(std::string(b), expected_line("v1_regfilter_name_offset=" + std::to_string(L("REGFILTER.size"))));
        (void)fm(FilterMapperInterface::IEnumRegFilters, 2, {er});
    }
    expect_v1_list(fm1, "v1_enum_out_s2", false, kNull, kNull, false, true, kMajor, kSub2, 0);
    expect_v1_list(fm1, "v1_enum_render", true, kMajor, kSub1, true, false, kNull, kNull, 0);
    expect_v1_list(fm1, "v1_enum_merit", true, kMajor, kSub1, false, false, kNull, kNull, 0x00600001);
    {
        std::vector<u64> args{fm1, 0, 0, 1};
        clsid_arg(args, kMajor);
        clsid_arg(args, kSub1);
        args.push_back(0);
        args.push_back(0);
        clsid_arg(args, kNull);
        clsid_arg(args, kNull);
        expect_tried("v1_enum_null", fm(FilterMapperInterface::IFilterMapper, 10, args));
    }
    expect_tried("v1_unreg_instance", v1(fm1, 8, {mrid_value}));
    expect_tried("v1_unreg_instance_again", v1(fm1, 8, {mrid_value}));
    expect_clsid("P_uninst", kFP);
    expect_tried("v1_unreg_pin_out", v1(fm1, 9, {kFP, w("Out")}));
    expect_tried("v1_unreg_pin_out_again", v1(fm1, 9, {kFP, w("Out")}));
    expect_clsid("P_unpin", kFP);
    expect_tried("v1_unreg_P", v1(fm1, 7, {kFP}));
    expect_clsid("P_unreg", kFP);
    expect_filter_v1("P_unreg", kFP);
    expect_instance("P_unreg", kLegacy, wtext(kFP));
    expect_tried("v1_unreg_P_again", v1(fm1, 7, {kFP}));
    expect_tried("v1_unreg_pin_nofilter", v1(fm1, 9, {kFP, w("In")}));

    // IFilterMapper2::UnregisterFilter
    expect_tried("unreg_A", unregister_filter(fm2, kCat, nullptr, kFA));
    expect_instance("A_unreg", kCat, wtext(kFA));
    expect_clsid("A_unreg", kFA);
    expect_tried("unreg_A_again", unregister_filter(fm2, kCat, nullptr, kFA));
    expect_tried("unreg_B_wrong_instance", unregister_filter(fm2, kCat, nullptr, kFB));
    expect_tried("unreg_B", unregister_filter(fm2, kCat, "MyInstance", kFB));
    expect_instance("B_unreg", kCat, L"MyInstance");
    expect_tried("unreg_D_nullcat", unregister_filter(fm2, std::nullopt, nullptr, kFD));
    expect_instance("D_unreg", kLegacy, wtext(kFD));
    expect_tried("unreg_unknown_cat", unregister_filter(fm2, kCat2, nullptr, kFA));
    expect_tried("unreg_G", unregister_filter(fm2, kCat2, nullptr, kFG));
    expect_clsid("G_unreg_cat2", kCat2);

    // IFilterMapper3::GetICreateDevEnum
    {
        const GuestAddr out = alloc(8), out2 = alloc(8);
        expect_tried("fm3_devenum", fm(FilterMapperInterface::IFilterMapper3, 7, {fm3, out}));
        const GuestAddr dev = read_ptr(out);
        EXPECT_EQ(std::string("fm3_devenum_ptr=") + (dev ? "set" : "null"), expected_line("fm3_devenum_ptr=set"));
        const GuestAddr x = alloc(8);
        char b[64];
        std::snprintf(b, sizeof(b), "fm3_devenum_qi hr=%08X",
                      de(DevEnumInterface::ICreateDevEnum, 0, {dev, g(kIidCreateDevEnum), x}));
        EXPECT_EQ(std::string(b), expected_line("fm3_devenum_qi"));
        (void)de(DevEnumInterface::ICreateDevEnum, 2, {read_ptr(x)});
        (void)fm(FilterMapperInterface::IFilterMapper3, 7, {fm3, out2});
        EXPECT_EQ("fm3_devenum_same=" + std::to_string(read_ptr(out2) == dev ? 1 : 0), expected_line("fm3_devenum_same=1"));
        (void)de(DevEnumInterface::ICreateDevEnum, 2, {dev});
        const GuestAddr e = alloc(8);
        std::snprintf(b, sizeof(b), "fm3_class_enum hr=%08X",
                      de(DevEnumInterface::ICreateDevEnum, 3, {dev, g(kCat), e, 0}));
        EXPECT_EQ(std::string(b), expected_line("fm3_class_enum"));
        (void)de(DevEnumInterface::ICreateDevEnum, 2, {dev});
        expect_tried("fm3_devenum_null", fm(FilterMapperInterface::IFilterMapper3, 7, {fm3, 0}));
    }
}

TEST_P(FilterMapperTest, MeritTiesAndCategoryOrder) {
    GuestAddr unk = 0, fm1 = 0, fm2 = 0, fm3 = 0;
    make_mapper(unk, fm1, fm2, fm3);
    ASSERT_EQ(create_category(fm2, kCat, 0x00500000, "VitreoProbe Category Renamed"), 0u);
    ASSERT_EQ(create_category(fm2, kCat3, 0x00100000, "VitreoProbe Low Category"), 0u);
    // Equal merit, shuffled registration (the probe's extra()).
    const GuestAddr p4 = pins2({{0, 0, {{kMajor, kSub4}}, {}, std::nullopt}});
    for (int i : {3, 0, 5, 1, 4, 2, 7, 6, 8, 9, 10}) {
        const u32 merit = i == 9 ? 0 : (i == 10 ? 0x00200000u : 0x00600000u);
        const std::optional<Guid> cat = i < 6 ? std::optional<Guid>(kCat)
                                      : (i < 8 ? std::optional<Guid>(kCat3) : std::nullopt);
        const std::string name = "VitreoProbe T" + std::to_string(i);
        expect_tried("tie_reg_T" + std::to_string(i),
                     register_filter(fm2, TG(0x20 + static_cast<u32>(i)), name.c_str(), 0, cat, nullptr, rf2(2, merit, 1, p4)));
    }
    Query q;
    q.in_needed = true; q.cin = 1; q.in = {kMajor, kSub4};
    expect_match(fm2, "tie_enum", q);
    expect_match(fm2, "tie_enum_merit0", q);
    q.merit = 0x00200000; expect_match(fm2, "tie_enum_merit200000", q);
    expect_v1_list(fm1, "tie_v1", true, kMajor, kSub4, false, false, kNull, kNull, 0);
    expect_v1_list(fm1, "v1_tie_merit200000", true, kMajor, kSub4, false, false, kNull, kNull, 0x00200000);

    // IEnumMoniker::Next details (the probe's extra(), same enumerator).
    q.merit = 0;
    u32 hr = 0;
    const GuestAddr e = enum2(fm2, q, hr);
    const GuestAddr arr = alloc(16 * 8), got = alloc(4);
    char b[96];
    (void)memory_.write_u32(got, 99);
    hr = fm(FilterMapperInterface::IEnumMoniker, 3, {e, 1, arr, got});
    std::snprintf(b, sizeof(b), "next1 hr=%08X got=%u", hr, memory_.read_u32(got).value_or(0));
    EXPECT_EQ(std::string(b), expected_line("next1"));
    {
        const GuestAddr mk = read_ptr(arr);
        Guid c{};
        const GuestAddr cls = alloc(16);
        hr = de(DevEnumInterface::IMoniker, 3, {mk, cls});
        (void)memory_.read_bytes(cls, reinterpret_cast<Byte*>(&c), 16);
        std::snprintf(b, sizeof(b), "moniker_classid hr=%08X clsid=%s", hr, gtext(c).c_str());
        EXPECT_EQ(std::string(b), expected_line("moniker_classid"));
        const GuestAddr sys = alloc(4);
        (void)memory_.write_u32(sys, 7);
        hr = de(DevEnumInterface::IMoniker, 22, {mk, sys});
        std::snprintf(b, sizeof(b), "moniker_issystem hr=%08X mksys=%u", hr, memory_.read_u32(sys).value_or(0));
        EXPECT_EQ(std::string(b), expected_line("moniker_issystem"));
    }
    put_ptr(arr, 0);
    hr = fm(FilterMapperInterface::IEnumMoniker, 3, {e, 1, arr, 0});
    std::snprintf(b, sizeof(b), "next1_nullfetched hr=%08X set=%d", hr, read_ptr(arr) != 0 ? 1 : 0);
    EXPECT_EQ(std::string(b), expected_line("next1_nullfetched"));
    hr = fm(FilterMapperInterface::IEnumMoniker, 3, {e, 3, arr, got});
    std::snprintf(b, sizeof(b), "next3 hr=%08X got=%u", hr, memory_.read_u32(got).value_or(0));
    EXPECT_EQ(std::string(b), expected_line("next3"));
    hr = fm(FilterMapperInterface::IEnumMoniker, 3, {e, 16, arr, got});
    std::snprintf(b, sizeof(b), "next16 hr=%08X got_nonzero=%d", hr, memory_.read_u32(got).value_or(0) != 0 ? 1 : 0);
    EXPECT_EQ(std::string(b), expected_line("next16"));
    while (fm(FilterMapperInterface::IEnumMoniker, 3, {e, 1, arr, got}) == 0) {}
    (void)memory_.write_u32(got, 99);
    put_ptr(arr, 1);
    hr = fm(FilterMapperInterface::IEnumMoniker, 3, {e, 1, arr, got});
    const GuestAddr slot = read_ptr(arr);
    std::snprintf(b, sizeof(b), "next_at_end hr=%08X got=%u slot=%s", hr, memory_.read_u32(got).value_or(0),
                  slot == 0 ? "null" : (slot == 1 ? "untouched" : "set"));
    EXPECT_EQ(std::string(b), expected_line("next_at_end"));
    hr = fm(FilterMapperInterface::IEnumMoniker, 3, {e, 2, arr, got});
    std::snprintf(b, sizeof(b), "next2_at_end hr=%08X got=%u", hr, memory_.read_u32(got).value_or(0));
    EXPECT_EQ(std::string(b), expected_line("next2_at_end"));
    std::snprintf(b, sizeof(b), "next1_at_end_nullfetched hr=%08X", fm(FilterMapperInterface::IEnumMoniker, 3, {e, 1, arr, 0}));
    EXPECT_EQ(std::string(b), expected_line("next1_at_end_nullfetched"));
    (void)fm(FilterMapperInterface::IEnumMoniker, 5, {e});
    (void)memory_.write_u32(got, 99);
    hr = fm(FilterMapperInterface::IEnumMoniker, 3, {e, 0, arr, got});
    std::snprintf(b, sizeof(b), "next0 hr=%08X got=%u", hr, memory_.read_u32(got).value_or(0));
    EXPECT_EQ(std::string(b), expected_line("next0"));
    std::snprintf(b, sizeof(b), "next0_nullfetched hr=%08X", fm(FilterMapperInterface::IEnumMoniker, 3, {e, 0, arr, 0}));
    EXPECT_EQ(std::string(b), expected_line("next0_nullfetched"));
    expect_tried("next1_null_array", fm(FilterMapperInterface::IEnumMoniker, 3, {e, 1, 0, got}));
    const GuestAddr x = alloc(8);
    hr = fm(FilterMapperInterface::IEnumMoniker, 0, {e, g(kIidEnumMoniker), x});
    std::snprintf(b, sizeof(b), "enum_qi_self hr=%08X same=%d", hr, read_ptr(x) == e ? 1 : 0);
    EXPECT_EQ(std::string(b), expected_line("enum_qi_self"));
    (void)fm(FilterMapperInterface::IEnumMoniker, 2, {e});
    std::snprintf(b, sizeof(b), "enum_addref=%u", fm(FilterMapperInterface::IEnumMoniker, 1, {e}));
    EXPECT_EQ(std::string(b), expected_line("enum_addref=2"));
    std::snprintf(b, sizeof(b), "enum_release=%u", fm(FilterMapperInterface::IEnumMoniker, 2, {e}));
    EXPECT_EQ(std::string(b), expected_line("enum_release=1"));
    std::snprintf(b, sizeof(b), "enum_release_last=%u", fm(FilterMapperInterface::IEnumMoniker, 2, {e}));
    EXPECT_EQ(std::string(b), expected_line("enum_release_last=0"));
    Query none;
    none.in_needed = true; none.cin = 1; none.in = {kSub4, kSub4};
    expect_match(fm2, "em_no_match", none);
}

TEST_P(FilterMapperTest, OutputPinCountOrdersEqualMerit) {
    GuestAddr unk = 0, fm1 = 0, fm2 = 0, fm3 = 0;
    make_mapper(unk, fm1, fm2, fm3);
    ASSERT_EQ(create_category(fm2, kCat, 0x00500000, "VitreoProbe Category Renamed"), 0u);
    ASSERT_EQ(create_category(fm2, kCat3, 0x00100000, "VitreoProbe Low Category"), 0u);
    expect_tried("cat4_create", create_category(fm2, kCat4, 0x00700000, "VitreoProbe High Category"));
    expect_tried("cat5_create", create_category(fm2, kCat5, 0x00100000, "VitreoProbe Early Category"));
    const Pin2 in5{0, 0, {{kMajor, kSub5}}, {}, std::nullopt};
    const Pin2 out_any{kPinOutput, 0, {{kMajor, kNull}}, {}, std::nullopt};
    const Pin2 three{0, 0, {{kMajor, kSub1}, {kMajor, kSub2}, {kMajor, kSub5}}, {}, std::nullopt};
    struct U { std::optional<Guid> cat; std::vector<Pin2> pins; };
    const U u[8] = {
        {kCat3, {in5}}, {kCat, {in5, out_any}}, {kCat, {three}}, {kCat, {in5}},
        {std::nullopt, {in5}}, {kCat, {out_any, in5}}, {kCat4, {in5}}, {kCat5, {in5, in5}},
    };
    for (int i : {6, 2, 0, 7, 4, 1, 5, 3}) {
        const std::string name = "VitreoProbe U" + std::to_string(i);
        expect_tried("ord_reg_U" + std::to_string(i),
                     register_filter(fm2, TG(0x30 + static_cast<u32>(i)), name.c_str(), 0, u[i].cat, nullptr,
                                     rf2(2, 0x00600000, static_cast<u32>(u[i].pins.size()), pins2(u[i].pins))));
    }
    Query q;
    q.in_needed = true; q.cin = 1; q.in = {kMajor, kSub5};
    expect_match(fm2, "ord_enum", q);
    expect_v1_list(fm1, "ord_v1", true, kMajor, kSub5, false, false, kNull, kNull, 0);
    Query o;
    o.out_needed = true; o.cout = 1; o.out = {kMajor, kSub3};
    expect_match(fm2, "ord_out_s3", o);
    o.exact = true; expect_match(fm2, "ord_out_s3_exact", o);
    expect_v1_list(fm1, "ord_v1_out_s3", false, kNull, kNull, false, true, kMajor, kSub3, 0);
}

TEST_P(FilterMapperTest, FilterDataPoolsAndEdgeRegistrations) {
    GuestAddr unk = 0, fm1 = 0, fm2 = 0, fm3 = 0;
    make_mapper(unk, fm1, fm2, fm3);
    ASSERT_EQ(create_category(fm2, kCat, 0x00500000, "VitreoProbe Category Renamed"), 0u);
    const Guid kFM = TG(0x14);
    // Shared GUIDs and mediums are stored once; a pin category can share a
    // type's GUID (the probe's extra()).
    const GuestAddr pm = pins2({{0, 0, {{kMajor, kSub1}, {kMajor, kSub1}}, {{kMedium1, 7, 9}, {kMedium1, 7, 9}}, kMajor},
                                {kPinOutput, 1, {{kMajor, kSub1}}, {{kMedium1, 7, 9}}, kPinCat}});
    const GuestAddr r = rf2(2, 0x00600000, 2, pm);
    expect_tried("reg_dedup_M", register_filter(fm2, kFM, "VitreoProbe M", 0, kCat, nullptr, r));
    expect_instance("M", kCat, wtext(kFM));
    // REGFILTERPINS with a NULL minor-type pointer (connects-to data dropped).
    const GuestAddr pz = alloc(L("REGFILTERPINS.size"));
    (void)memory_.write_u32(pz + L("REGFILTERPINS.bOutput"), 1);
    (void)memory_.write_u32(pz + L("REGFILTERPINS.nMediaTypes"), 1);
    put_ptr(pz + L("REGFILTERPINS.clsConnectsToFilter"), g(kFConn));
    put_ptr(pz + L("REGFILTERPINS.strConnectsToPin"), w("Conn"));
    put_ptr(pz + L("REGFILTERPINS.lpMediaType"), pin_types({{kMajor, std::nullopt}}));
    expect_tried("reg_v1_nullminor", register_filter(fm2, kFM, "VitreoProbe M", 0, kCat, "Z", rf2(1, 0x00600000, 1, pz)));
    expect_instance("M_z", kCat, L"Z");
    expect_tried("unreg_Z_wrong_clsid", unregister_filter(fm2, kCat, "Z", kFA));
    expect_instance("M_z_after_wrong", kCat, L"Z");
    expect_tried("unreg_Z", unregister_filter(fm2, kCat, "Z", kFM));
    expect_tried("reg_v2_nullcat_instance", register_filter(fm2, kFM, "VitreoProbe M2", 0, std::nullopt, "LegacyInst", r));
    expect_instance("M_legacy", kLegacy, L"LegacyInst");
    expect_tried("unreg_legacy_inst", unregister_filter(fm2, std::nullopt, "LegacyInst", kFM));
    expect_instance("M_legacy_after", kLegacy, L"LegacyInst");
    expect_tried("unreg_M", unregister_filter(fm2, kCat, nullptr, kFM));
    expect_tried("unreg_null_filter", fm(FilterMapperInterface::IFilterMapper3, 4, {fm2, g(kCat), 0, 0}));
    const GuestAddr ppmk = alloc(8);
    expect_tried("reg_pmk_null_inout", register_filter(fm2, kFM, "VitreoProbe M3", ppmk, kCat2, "PmkInst", rf2(2, 0x00600000, 0, 0)));
    EXPECT_EQ(std::string("pmk_null_inout_out=") + (read_ptr(ppmk) ? "set" : "null"), expected_line("pmk_null_inout_out=set"));
    EXPECT_EQ(moniker_line("pmk", read_ptr(ppmk)), expected_block("  pmk M", false).at(0));
    expect_tried("unreg_pmk", unregister_filter(fm2, kCat2, "PmkInst", kFM));
    put_ptr(ppmk, 0);
    expect_tried("reg_v3_out_moniker", register_filter(fm2, kFM, "VitreoProbe M4", ppmk, kCat, "V3", rf2(3, 0x00600000, 0, 0)));
    EXPECT_EQ(std::string("v3_out_moniker=") + (read_ptr(ppmk) ? "set" : "null"), expected_line("v3_out_moniker=null"));
    expect_instance("M_v3", kCat, L"V3");
    expect_tried("x_cat_create_empty_desc", create_category(fm2, kCat5, 0, ""));
    expect_instance("cat5_empty", kAmCats, wtext(kCat5));
    expect_tried("x_reg_empty_name", register_filter(fm2, kFA, "", 0, kCat, "Empty", rf2(2, 0x00600000, 0, 0)));
    expect_instance("empty_name", kCat, L"Empty");
    // A pin with no media types matches only a query with no input types.
    const Guid kW0 = TG(0x30), kW1 = TG(0x31), kW2 = TG(0x32);
    expect_tried("x3_reg_notypes", register_filter(fm2, kW0, "VitreoProbe W0", 0, kCat, nullptr,
                                                   rf2(2, 0x00600000, 1, pins2({{0, 0, {}, {}, std::nullopt}}))));
    expect_instance("W0", kCat, wtext(kW0));
    const GuestAddr one = pins2({{0, 0, {{kMajor, kSub5}}, {}, std::nullopt}});
    ASSERT_EQ(register_filter(fm2, kW1, "VitreoProbe W1", 0, kCat, nullptr, rf2(2, 0x00600000, 1, one)), 0u);
    ASSERT_EQ(register_filter(fm2, kW2, "VitreoProbe W2", 0, kCat, nullptr, rf2(2, 0x00600000, 1, one)), 0u);
    Query q;
    q.in_needed = true; q.cin = 1; q.in = {kMajor, kSub5};
    expect_match(fm2, "x3_in5", q);
    // Built on first Next: a filter unregistered after the call is not listed.
    u32 hr = 0;
    const GuestAddr e = enum2(fm2, q, hr);
    ASSERT_EQ(unregister_filter(fm2, kCat, nullptr, kW1), 0u);
    EXPECT_EQ(list_monikers("x3_snapshot", e), expected_block("  x3_snapshot ", false));
    (void)fm(FilterMapperInterface::IEnumMoniker, 5, {e});
    EXPECT_EQ(list_monikers("x3_snapshot_reset", e), expected_block("  x3_snapshot_reset ", false));
}

TEST_P(FilterMapperTest, FilterMapperOnePins) {
    GuestAddr unk = 0, fm1 = 0, fm2 = 0, fm3 = 0;
    make_mapper(unk, fm1, fm2, fm3);
    start_at("== extra");
    const auto pin = [&](const char* name, bool r, bool o, bool z, bool mny, const Guid& cf, const char* cp) {
        return v1(fm1, 5, {kFR, name ? w(name) : u64{0}, u64{r}, u64{o}, u64{z}, u64{mny}, cf, cp ? w(cp) : u64{0}});
    };
    expect_tried("v1_reg_R", v1(fm1, 3, {kFR, w("VitreoProbe R"), u64{0x00600000}}));
    expect_tried("v1_pin_rendered", pin("Ren", true, false, false, false, kNull, nullptr));
    expect_tried("v1_pin_output", pin("Out", false, true, true, true, kNull, nullptr));
    expect_tried("v1_pin_rendered_output", pin("RenOut", true, true, false, false, kNull, nullptr));
    expect_tried("v1_pin_connects", pin("Conn", false, false, false, false, kFConn, "ConnPin"));
    expect_tried("v1_pin_connects_pin_only", pin("ConnPinOnly", false, false, false, false, kNull, "ConnPin"));
    expect_tried("v1_pin_connects_filter_only", pin("ConnFilterOnly", false, true, false, false, kFConn, nullptr));
    expect_tried("v1_pin_null_name", pin(nullptr, false, false, false, false, kNull, nullptr));
    expect_tried("v1_pin_bool2", v1(fm1, 5, {kFR, w("Bool2"), u64{2}, u64{0}, u64{5}, u64{0}, kNull, u64{0}}));
    expect_clsid("R_pins", kFR);
    expect_tried("v1_pintype_out", v1(fm1, 6, {kFR, w("Out"), kMajor, kSub2}));
    expect_tried("v1_pintype_out_dup", v1(fm1, 6, {kFR, w("Out"), kMajor, kSub2}));
    expect_tried("v1_pintype_out_nullsub", v1(fm1, 6, {kFR, w("Out"), kNull, kNull}));
    expect_tried("v1_pintype_null_name", v1(fm1, 6, {kFR, u64{0}, kMajor, kSub2}));
    expect_tried("v1_unreg_pin_null", v1(fm1, 9, {kFR, u64{0}}));
    expect_tried("v1_reg_null_name", v1(fm1, 3, {kFQ, u64{0}, u64{0x00600000}}));
    expect_clsid("Q_v1_null_name", kFQ);
    expect_filter_v1("Q_v1_null_name", kFQ);
    // Pins after UnregisterFilter: the emptied CLSID key still takes them.
    expect_tried("x_v1_reg_R", v1(fm1, 3, {kFR, w("VitreoProbe R"), u64{0x00600000}}));
    expect_tried("x_v1_unreg_R", v1(fm1, 7, {kFR}));
    expect_tried("x_v1_pin_after_unreg", pin("After", false, false, false, false, kNull, nullptr));
    expect_clsid("x_R_after", kFR);
    expect_tried("x_v1_pintype_after_unreg", v1(fm1, 6, {kFR, w("After"), kMajor, kSub1}));
    expect_clsid("x_R_after_type", kFR);
    expect_tried("x_v1_unreg_never", v1(fm1, 7, {TG(0x14)}));
    expect_clsid("x_M_never", TG(0x14));
}

TEST_P(FilterMapperTest, AggregationDelegatesToOuter) {
    // A guest outer object: QueryInterface / AddRef / Release at fake addresses.
    const GuestAddr vtbl = alloc(3 * 8), outer = alloc(8);
    const GuestAddr kQi = 0x7100, kAddRef = 0x7200, kRelease = 0x7300;
    put_ptr(vtbl, kQi);
    put_ptr(vtbl + ptr_size(), kAddRef);
    put_ptr(vtbl + 2 * ptr_size(), kRelease);
    put_ptr(outer, vtbl);
    struct { u32 refs = 1, qis = 0, addrefs = 0, releases = 0; GuestAddr inner = 0; } o;
    mgr_.set_guest_call([&](GuestAddr fn, const u64* args, usize, bool) -> u64 {
        if (fn == kAddRef) { ++o.addrefs; return ++o.refs; }
        if (fn == kRelease) { ++o.releases; return --o.refs; }
        ++o.qis;
        Guid iid{};
        (void)memory_.read_bytes(static_cast<GuestAddr>(args[1]), reinterpret_cast<Byte*>(&iid), 16);
        if (std::memcmp(&iid, &kIidUnknown, 16) == 0) {
            put_ptr(static_cast<GuestAddr>(args[2]), outer);
            ++o.refs;
            return 0;
        }
        // Forward to the inner object, on a separate frame.
        auto m = call({o.inner, args[1], args[2]}, 0x1400);
        return vitreo::winapi::filter_mapper_method(mgr_, m, FilterMapperInterface::InnerUnknown, 0);
    });
    char b[128];
    GuestAddr inner = 1;
    {
        const GuestAddr slot = alloc(8);
        put_ptr(slot, 1);
        const GuestAddr args = alloc(0x40);
        (void)memory_.write_bytes(args, reinterpret_cast<const Byte*>(&kClsidFilterMapper2), 16);
        (void)memory_.write_bytes(args + 0x10, reinterpret_cast<const Byte*>(&kIidFM2), 16);
        auto m = call({args, outer, 1, args + 0x10, slot});
        const u32 hr = mgr_.co_create_instance(m);
        inner = read_ptr(slot);
        std::snprintf(b, sizeof(b), "agg_fm2 hr=%08X out=%s", hr, inner == 0 ? "null" : (inner == 1 ? "untouched" : "set"));
        EXPECT_EQ(std::string(b), expected_line("agg_fm2"));
    }
    u32 hr = create(kClsidFilterMapper2, outer, kIidUnknown, inner);
    std::snprintf(b, sizeof(b), "agg_unk hr=%08X outer_addrefs=%u outer_qis=%u outer_refs=%u", hr, o.addrefs, o.qis, o.refs);
    EXPECT_EQ(std::string(b), expected_line("agg_unk"));
    ASSERT_NE(inner, 0u);
    o.inner = inner;
    const u32 a0 = o.addrefs;
    const GuestAddr p = qi(FilterMapperInterface::InnerUnknown, inner, kIidFM2, &hr);
    std::snprintf(b, sizeof(b), "agg_inner_qi_fm2 hr=%08X outer_addref_delta=%u", hr, o.addrefs - a0);
    EXPECT_EQ(std::string(b), expected_line("agg_inner_qi_fm2"));
    const GuestAddr u2 = qi(FilterMapperInterface::InnerUnknown, inner, kIidUnknown, &hr);
    std::snprintf(b, sizeof(b), "agg_inner_qi_unk hr=%08X same=%d outer_addref_delta=%u", hr, u2 == inner ? 1 : 0, o.addrefs - a0);
    EXPECT_EQ(std::string(b), expected_line("agg_inner_qi_unk"));
    std::snprintf(b, sizeof(b), "agg_inner_unk_release=%u", fm(FilterMapperInterface::InnerUnknown, 2, {u2}));
    EXPECT_EQ(std::string(b), expected_line("agg_inner_unk_release"));
    const u32 q0 = o.qis, a1 = o.addrefs, r1 = o.releases;
    const u32 ar = fm(FilterMapperInterface::IFilterMapper3, 1, {p});
    std::snprintf(b, sizeof(b), "agg_fm2_addref ret=%u outer_addref_delta=%u", ar, o.addrefs - a1);
    EXPECT_EQ(std::string(b), expected_line("agg_fm2_addref"));
    const u32 rr = fm(FilterMapperInterface::IFilterMapper3, 2, {p});
    std::snprintf(b, sizeof(b), "agg_fm2_release ret=%u outer_release_delta=%u", rr, o.releases - r1);
    EXPECT_EQ(std::string(b), expected_line("agg_fm2_release"));
    const GuestAddr u3 = qi(FilterMapperInterface::IFilterMapper3, p, kIidUnknown, &hr);
    std::snprintf(b, sizeof(b), "agg_fm2_qi_unk hr=%08X is_outer=%d outer_qi_delta=%u", hr, u3 == outer ? 1 : 0, o.qis - q0);
    EXPECT_EQ(std::string(b), expected_line("agg_fm2_qi_unk"));
    --o.refs;  // the probe releases u3
    const GuestAddr p1 = qi(FilterMapperInterface::IFilterMapper3, p, kIidFM1, &hr);
    std::snprintf(b, sizeof(b), "agg_fm2_qi_fm1 hr=%08X outer_qi_delta=%u", hr, o.qis - q0);
    EXPECT_EQ(std::string(b), expected_line("agg_fm2_qi_fm1"));
    EXPECT_NE(p1, 0u);
    (void)fm(FilterMapperInterface::IFilterMapper, 2, {p1});
    (void)fm(FilterMapperInterface::IFilterMapper3, 2, {p});
    o.inner = 0;
    std::snprintf(b, sizeof(b), "agg_inner_release=%u", fm(FilterMapperInterface::InnerUnknown, 2, {inner}));
    EXPECT_EQ(std::string(b), expected_line("agg_inner_release"));

    // The graph-side entry point: an aggregated mapper and its inner IUnknown.
    GuestAddr graph_inner = 0;
    auto m = call({});
    EXPECT_EQ(vitreo::winapi::filter_mapper_create_aggregated(mgr_, m, outer, graph_inner), 0u);
    ASSERT_NE(graph_inner, 0u);
    EXPECT_NE(qi(FilterMapperInterface::InnerUnknown, graph_inner, kIidFM3), 0u);
    auto m2 = call({});
    vitreo::winapi::filter_mapper_release_inner(mgr_, m2, graph_inner);
}

INSTANTIATE_TEST_SUITE_P(Bitness, FilterMapperTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace
