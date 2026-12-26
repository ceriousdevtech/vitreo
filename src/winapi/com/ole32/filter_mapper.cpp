// SPDX-License-Identifier: LGPL-2.1-only
/// @file filter_mapper.cpp
/// @brief quartz.dll's Filter Mapper: CLSID_FilterMapper2 / CLSID_FilterMapper
/// (IFilterMapper, IFilterMapper2, IFilterMapper3, IEnumRegFilters and the
/// IEnumMoniker of EnumMatchingFilters).
///
/// Measured on Windows 11, x64 and x86 identically
/// (tools/oracle_probe/dshow_filter_mapper_probe.c,
/// tests/oracle_data/dshow_filter_mapper_probe{64,32}.expected). In short:
///   * IFilterMapper2::RegisterFilter writes
///     HKCR\CLSID\{category}\Instance\<szInstance or {CLSID}> with
///     FriendlyName, CLSID and FilterData (no Merit value: the merit lives in
///     FilterData). A NULL category is CLSID_LegacyAmFilterCategory. FilterData
///     is always the version-2 serialization below, whatever dwVersion (1 or
///     2; anything else is E_INVALIDARG after FriendlyName/CLSID are written).
///     A non-NULL *ppMoniker names the key to write instead and comes back
///     NULL (its reference is not released); a NULL *ppMoniker receives the
///     instance's moniker.
///   * CreateCategory writes HKCR\CLSID\{CLSID_ActiveMovieCategories}\
///     Instance\{category}: FriendlyName, CLSID, Merit.
///   * EnumMatchingFilters walks the categories listed there (in registry
///     order, CLSID_LegacyAmFilterCategory last), keeps the instances with a
///     FilterData whose merit >= dwMerit and whose pins satisfy the query, and
///     orders them by merit (highest first), then by output-pin count (fewest
///     first), keeping walk order otherwise. dwFlags is ignored.
///   * IFilterMapper keeps its own layout: HKCR\Filter\{clsid} = Name,
///     HKCR\CLSID\{clsid}\Merit and ...\Pins\<name>\{Direction, IsRendered,
///     AllowedZero, AllowedMany[, ConnectsToFilter][, ConnectsToPin]}\
///     Types\{major}\{minor}. Its EnumMatchingFilters is IFilterMapper2's
///     (bExactMatch FALSE) as REGFILTER records; RegisterFilterInstance and
///     UnregisterFilterInstance are E_NOTIMPL on Windows.
///
/// FilterData (version 2), all little-endian DWORDs:
///   header  {2, merit, cPins, 0}
///   per pin {'0'+i 'p' 'i' '3', dwFlags, cInstances, nMediaTypes, nMediums,
///            offset of category GUID or 0}, then per type
///           {'0'+j 't' 'y' '3', 0, offset of major, offset of minor}, then
///           one offset per medium;
///   then the distinct GUIDs (first-use order: each pin's category, then its
///   types' major and minor; a NULL GUID pointer is offset 0), then the
///   distinct REGPINMEDIUMs (24 bytes each).

#include "winapi/com/ole32/filter_mapper.hpp"

#include "capsule/registry/registry.hpp"
#include "winapi/com/ole32/system_device_enum.hpp"
#include "winapi/common/guid_text.hpp"
#include "winapi/core/guest_text.hpp"
#include "winapi/core/marshaler.hpp"
#include "ole_guid_internal.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline ole32 {

namespace {

constexpr u32 kS_OK = 0;
constexpr u32 kS_FALSE = 1;
constexpr u32 kE_INVALIDARG = 0x80070057u;
constexpr u32 kE_POINTER = 0x80004003u;
constexpr u32 kE_NOINTERFACE = 0x80004002u;
constexpr u32 kE_NOTIMPL = 0x80004001u;
constexpr u32 kE_OUTOFMEMORY = 0x8007000Eu;
constexpr u32 kE_UNEXPECTED = 0x8000FFFFu;

// strmif.h REG_PINFLAG_*.
constexpr u32 kPinFlagZero = 0x1, kPinFlagRenderer = 0x2, kPinFlagMany = 0x4, kPinFlagOutput = 0x8;

#define FILTER_MAPPER_DATA
#include "winapi/com/ole32/filter_mapper_tables_generated.inc"
#undef FILTER_MAPPER_DATA

struct MethodRow {
    FilterMapperInterface iface;
    std::string_view export_name;
    u32 slot;
    u32 stdcall_bytes;
};
constexpr MethodRow kMethods[] = {
#define FILTER_MAPPER_METHOD(iface, method, slot, bytes) \
    {FilterMapperInterface::iface, "Vitreo_FilterMapper_" #iface "_" #method, slot, bytes},
#include "winapi/com/ole32/filter_mapper_tables_generated.inc"
#undef FILTER_MAPPER_METHOD
};
constexpr usize kInterfaceCount = 5;

void unimplemented_once(const std::string& what) {
    static std::mutex mutex;
    static std::set<std::string> reported;
    std::lock_guard lock(mutex);
    if (reported.insert(what).second) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED quartz!%s\n", what.c_str());
    }
}

// --- guest layouts (strmif.h; measured offsets in the probe's "layout" lines)

struct Layout {
    GuestAddr ptr;
    // REGFILTER2
    GuestAddr rf2_rgpins;
    // REGFILTERPINS
    GuestAddr rfp_size, rfp_rendered, rfp_output, rfp_zero, rfp_many, rfp_ntypes, rfp_types;
    // REGFILTERPINS2
    GuestAddr rfp2_size, rfp2_types, rfp2_nmediums, rfp2_mediums, rfp2_category;
    // REGPINTYPES
    GuestAddr rpt_size, rpt_minor;
    // REGFILTER
    GuestAddr rf_size;
};
constexpr Layout kLayout32{4, 12, 36, 4, 8, 12, 16, 28, 32, 28, 12, 16, 20, 24, 8, 4, 20};
constexpr Layout kLayout64{8, 16, 56, 8, 12, 16, 20, 40, 48, 48, 16, 24, 32, 40, 16, 8, 24};
const Layout& layout_of(Marshaler& m) { return m.cpu_is_64bit() ? kLayout64 : kLayout32; }

// --- text helpers --------------------------------------------------------------

std::wstring to_wide(std::u16string_view text) { return std::wstring(text.begin(), text.end()); }
std::u16string to_u16(std::wstring_view text) { return std::u16string(text.begin(), text.end()); }

std::wstring guid_text(const Guid& g) {
    const std::string text = format_guid_text(g, GuidTextForm::BracedUpper);
    return std::wstring(text.begin(), text.end());
}

std::optional<Guid> parse_guid_text(std::wstring_view text) {
    Guid g{};
    if (!parse_guid_string(std::string(text.begin(), text.end()), g)) return std::nullopt;
    return g;
}

constexpr guest_text::U16zLimits kText{32767, guest_text::OnFault::Fail, guest_text::OnCap::Truncate};

bool less_ci(const std::wstring& a, const std::wstring& b) {
    const usize n = std::min(a.size(), b.size());
    for (usize i = 0; i < n; ++i) {
        const wint_t x = std::towupper(static_cast<wint_t>(a[i]));
        const wint_t y = std::towupper(static_cast<wint_t>(b[i]));
        if (x != y) return x < y;
    }
    return a.size() < b.size();
}

std::optional<Guid> read_guid(Marshaler& m, GuestAddr at) {
    if (at == 0) return std::nullopt;
    auto g = m.read_struct<Guid>(at);
    if (g.is_err()) return std::nullopt;
    return g.value();
}

bool write_guid(Marshaler& m, GuestAddr at, const Guid& g) {
    return m.memory().write_bytes(at, reinterpret_cast<const Byte*>(&g), sizeof(g)).is_ok();
}

const Guid kGuidNull{};

/// Walks a method's arguments in signature order: IFilterMapper passes its
/// CLSIDs by value, which is four stack DWORDs on x86 and a pointer to the
/// caller's copy on x64.
class ArgCursor {
public:
    explicit ArgCursor(Marshaler& m) : m_(m) {}
    GuestAddr ptr() { return m_.arg_ptr(index_++); }
    u32 dword() { return m_.arg32(index_++); }
    std::optional<Guid> clsid() {
        if (m_.cpu_is_64bit()) return read_guid(m_, m_.arg_ptr(index_++));
        u32 d[4];
        for (u32& v : d) v = m_.arg32(index_++);
        Guid g{};
        static_assert(sizeof(Guid) == 16);
        std::memcpy(&g, d, sizeof(g));
        return g;
    }

private:
    Marshaler& m_;
    usize index_ = 1;  // 0 is `this`
};

// --- the registry ------------------------------------------------------------

using capsule::RegHandle;

struct RegKey {
    capsule::Registry* reg = nullptr;
    RegHandle handle = 0;
    RegKey() = default;
    RegKey(capsule::Registry* r, RegHandle h) : reg(r), handle(h) {}
    RegKey(const RegKey&) = delete;
    RegKey& operator=(const RegKey&) = delete;
    ~RegKey() { if (reg != nullptr && handle != 0) reg->close_key(handle); }
    explicit operator bool() const { return handle != 0; }
};

std::unique_ptr<RegKey> open_key(capsule::Registry& reg, RegHandle root, const std::wstring& path,
                                 bool create) {
    auto key = reg.open_key(root, path, create);
    if (key.is_err()) return nullptr;
    return std::make_unique<RegKey>(&reg, key.value());
}

bool key_exists(capsule::Registry& reg, RegHandle root, const std::wstring& path) {
    return open_key(reg, root, path, false) != nullptr;
}

std::vector<std::wstring> subkeys_sorted(capsule::Registry& reg, RegHandle root,
                                         const std::wstring& path) {
    auto key = open_key(reg, root, path, false);
    if (!key) return {};
    auto names = reg.enum_keys(key->handle);
    if (names.is_err()) return {};
    std::vector<std::wstring> out = names.value();
    std::stable_sort(out.begin(), out.end(), less_ci);
    return out;
}

/// RegDeleteTree: the key and everything under it. False when it is absent.
bool delete_tree(capsule::Registry& reg, RegHandle root, const std::wstring& path) {
    if (!key_exists(reg, root, path)) return false;
    for (const auto& child : subkeys_sorted(reg, root, path)) {
        (void)delete_tree(reg, root, path + L"\\" + child);
    }
    const usize cut = path.rfind(L'\\');
    if (cut == std::wstring::npos) return reg.delete_key(root, path).is_ok();
    auto parent = open_key(reg, root, path.substr(0, cut), false);
    if (!parent) return false;
    return reg.delete_key(parent->handle, path.substr(cut + 1)).is_ok();
}

void set_sz(capsule::Registry& reg, RegHandle key, std::wstring_view name, const std::wstring& text) {
    (void)reg.set_value(key, name, capsule::RegValue{capsule::RegType::Sz, {text}});
}
void set_dword(capsule::Registry& reg, RegHandle key, std::wstring_view name, u32 value) {
    (void)reg.set_value(key, name, capsule::RegValue{capsule::RegType::Dword, {value}});
}

std::optional<std::wstring> query_sz(capsule::Registry& reg, RegHandle key, std::wstring_view name) {
    auto v = reg.query_value(key, name);
    if (v.is_err()) return std::nullopt;
    if (v.value().type != capsule::RegType::Sz && v.value().type != capsule::RegType::ExpandSz) {
        return std::nullopt;
    }
    return std::get<std::wstring>(v.value().data);
}

std::wstring instance_path(const Guid& category, std::wstring_view instance) {
    return L"CLSID\\" + guid_text(category) + L"\\Instance\\" + std::wstring(instance);
}

// --- FilterData ----------------------------------------------------------------

struct Medium {
    Guid clsid{};
    u32 dw1 = 0;
    u32 dw2 = 0;
    bool operator==(const Medium& o) const {
        return guid_equal(clsid, o.clsid) && dw1 == o.dw1 && dw2 == o.dw2;
    }
};

struct PinType {
    std::optional<Guid> major;  // nullopt: a NULL pointer (offset 0)
    std::optional<Guid> minor;
};

struct PinData {
    u32 flags = 0;
    u32 instances = 0;
    std::vector<PinType> types;
    std::vector<Medium> mediums;
    std::optional<Guid> category;
};

struct FilterRecord {
    u32 merit = 0;
    std::vector<PinData> pins;
};

void put_u32(std::vector<u8>& out, usize at, u32 v) {
    for (usize i = 0; i < 4; ++i) out[at + i] = static_cast<u8>(v >> (8 * i));
}
u32 get_u32(std::span<const u8> in, usize at) {
    u32 v = 0;
    for (usize i = 0; i < 4; ++i) v |= static_cast<u32>(in[at + i]) << (8 * i);
    return v;
}

std::vector<u8> encode_filter_data(const FilterRecord& filter) {
    usize pin_bytes = 16;
    for (const auto& pin : filter.pins) pin_bytes += 24 + 16 * pin.types.size() + 4 * pin.mediums.size();
    std::vector<Guid> guids;
    const auto guid_index = [&](const Guid& g) {
        for (usize i = 0; i < guids.size(); ++i) if (guid_equal(guids[i], g)) return i;
        guids.push_back(g);
        return guids.size() - 1;
    };
    for (const auto& pin : filter.pins) {
        if (pin.category) (void)guid_index(*pin.category);
        for (const auto& t : pin.types) {
            if (t.major) (void)guid_index(*t.major);
            if (t.minor) (void)guid_index(*t.minor);
        }
    }
    std::vector<Medium> mediums;
    const auto medium_index = [&](const Medium& md) {
        for (usize i = 0; i < mediums.size(); ++i) if (mediums[i] == md) return i;
        mediums.push_back(md);
        return mediums.size() - 1;
    };
    for (const auto& pin : filter.pins) for (const auto& md : pin.mediums) (void)medium_index(md);
    const usize guid_base = pin_bytes;
    const usize medium_base = guid_base + 16 * guids.size();
    std::vector<u8> out(medium_base + 24 * mediums.size(), 0);
    const auto guid_offset = [&](const std::optional<Guid>& g) -> u32 {
        return g ? static_cast<u32>(guid_base + 16 * guid_index(*g)) : 0u;
    };
    put_u32(out, 0, 2);
    put_u32(out, 4, filter.merit);
    put_u32(out, 8, static_cast<u32>(filter.pins.size()));
    usize at = 16;
    for (usize p = 0; p < filter.pins.size(); ++p) {
        const PinData& pin = filter.pins[p];
        out[at] = static_cast<u8>('0' + p);
        out[at + 1] = 'p'; out[at + 2] = 'i'; out[at + 3] = '3';
        put_u32(out, at + 4, pin.flags);
        put_u32(out, at + 8, pin.instances);
        put_u32(out, at + 12, static_cast<u32>(pin.types.size()));
        put_u32(out, at + 16, static_cast<u32>(pin.mediums.size()));
        put_u32(out, at + 20, guid_offset(pin.category));
        at += 24;
        for (usize t = 0; t < pin.types.size(); ++t) {
            out[at] = static_cast<u8>('0' + t);
            out[at + 1] = 't'; out[at + 2] = 'y'; out[at + 3] = '3';
            put_u32(out, at + 8, guid_offset(pin.types[t].major));
            put_u32(out, at + 12, guid_offset(pin.types[t].minor));
            at += 16;
        }
        for (const auto& md : pin.mediums) {
            put_u32(out, at, static_cast<u32>(medium_base + 24 * medium_index(md)));
            at += 4;
        }
    }
    for (usize i = 0; i < guids.size(); ++i) {
        std::memcpy(out.data() + guid_base + 16 * i, &guids[i], 16);
    }
    for (usize i = 0; i < mediums.size(); ++i) {
        u8* dst = out.data() + medium_base + 24 * i;
        std::memcpy(dst, &mediums[i].clsid, 16);
        put_u32(out, medium_base + 24 * i + 16, mediums[i].dw1);
        put_u32(out, medium_base + 24 * i + 20, mediums[i].dw2);
    }
    return out;
}

std::optional<FilterRecord> decode_filter_data(std::span<const u8> in) {
    if (in.size() < 16) return std::nullopt;
    const u32 version = get_u32(in, 0);
    if (version != 2) {
        unimplemented_once("FilterData version " + std::to_string(version) +
                           " (only the version-2 layout RegisterFilter writes is read)");
        return std::nullopt;
    }
    FilterRecord f;
    f.merit = get_u32(in, 4);
    const u32 pins = get_u32(in, 8);
    const auto guid_at = [&](u32 off, std::optional<Guid>& out) {
        if (off == 0) { out.reset(); return true; }
        if (static_cast<usize>(off) + 16 > in.size()) return false;
        Guid g{};
        std::memcpy(&g, in.data() + off, 16);
        out = g;
        return true;
    };
    usize at = 16;
    for (u32 p = 0; p < pins; ++p) {
        if (at + 24 > in.size()) return std::nullopt;
        PinData pin;
        pin.flags = get_u32(in, at + 4);
        pin.instances = get_u32(in, at + 8);
        const u32 ntypes = get_u32(in, at + 12);
        const u32 nmediums = get_u32(in, at + 16);
        if (!guid_at(get_u32(in, at + 20), pin.category)) return std::nullopt;
        at += 24;
        if (ntypes > in.size() || nmediums > in.size()) return std::nullopt;
        for (u32 t = 0; t < ntypes; ++t) {
            if (at + 16 > in.size()) return std::nullopt;
            PinType type;
            if (!guid_at(get_u32(in, at + 8), type.major) || !guid_at(get_u32(in, at + 12), type.minor)) {
                return std::nullopt;
            }
            pin.types.push_back(type);
            at += 16;
        }
        for (u32 i = 0; i < nmediums; ++i) {
            if (at + 4 > in.size()) return std::nullopt;
            const u32 off = get_u32(in, at);
            if (static_cast<usize>(off) + 24 > in.size()) return std::nullopt;
            Medium md;
            std::memcpy(&md.clsid, in.data() + off, 16);
            md.dw1 = get_u32(in, off + 16);
            md.dw2 = get_u32(in, off + 20);
            pin.mediums.push_back(md);
            at += 4;
        }
        f.pins.push_back(std::move(pin));
    }
    return f;
}

// --- matching -------------------------------------------------------------------

struct Query {
    u32 merit = 0;
    bool exact = false;
    bool in_needed = false;
    bool render = false;
    bool out_needed = false;
    std::vector<std::pair<Guid, Guid>> in_types, out_types;
    std::optional<Medium> med_in, med_out;
    std::optional<Guid> cat_in, cat_out;
};

struct Match {
    std::u16string display;  // "@device:sw:{category}\<instance>"
    Guid clsid{};
    std::u16string name;
};

bool field_matches(const Guid& query, const std::optional<Guid>& registered, bool exact) {
    const Guid r = registered.value_or(kGuidNull);
    if (guid_equal(query, kGuidNull) || guid_equal(query, r)) return true;
    return !exact && guid_equal(r, kGuidNull);
}

bool pin_matches(const PinData& pin, bool output, const std::vector<std::pair<Guid, Guid>>& types,
                 bool exact, const std::optional<Medium>& medium, const std::optional<Guid>& category,
                 bool render) {
    if (((pin.flags & kPinFlagOutput) != 0) != output) return false;
    if (render && (pin.flags & kPinFlagRenderer) == 0) return false;
    if (!types.empty()) {
        bool any = false;
        for (const auto& [major, minor] : types) {
            for (const auto& t : pin.types) {
                if (field_matches(major, t.major, exact) && field_matches(minor, t.minor, exact)) {
                    any = true;
                    break;
                }
            }
            if (any) break;
        }
        if (!any) return false;
    }
    if (medium && !pin.mediums.empty() &&
        std::find(pin.mediums.begin(), pin.mediums.end(), *medium) == pin.mediums.end()) {
        return false;
    }
    if (category && pin.category && !guid_equal(*pin.category, *category)) return false;
    return true;
}

bool filter_matches(const FilterRecord& f, const Query& q) {
    if (f.merit < q.merit) return false;
    if (q.in_needed) {
        const bool any = std::any_of(f.pins.begin(), f.pins.end(), [&](const PinData& p) {
            return pin_matches(p, false, q.in_types, q.exact, q.med_in, q.cat_in, q.render);
        });
        if (!any) return false;
    }
    if (q.out_needed) {
        const bool any = std::any_of(f.pins.begin(), f.pins.end(), [&](const PinData& p) {
            return pin_matches(p, true, q.out_types, q.exact, q.med_out, q.cat_out, false);
        });
        if (!any) return false;
    }
    return true;
}

std::vector<Match> run_query(capsule::Registry& reg, const Query& q) {
    struct Hit {
        Match match;
        u32 merit;
        usize outputs;
    };
    const RegHandle root = capsule::HKEY_CLASSES_ROOT;
    std::vector<Guid> categories;
    bool legacy = false;
    for (const auto& name : subkeys_sorted(reg, root, L"CLSID\\" + guid_text(kClsidActiveMovieCategories) + L"\\Instance")) {
        const auto g = parse_guid_text(name);
        if (!g) continue;
        if (guid_equal(*g, kClsidLegacyAmFilterCategory)) { legacy = true; continue; }
        categories.push_back(*g);
    }
    if (legacy) categories.push_back(kClsidLegacyAmFilterCategory);
    std::vector<Hit> hits;
    for (const auto& category : categories) {
        const std::wstring cat = guid_text(category);
        const std::wstring base = L"CLSID\\" + cat + L"\\Instance";
        for (const auto& instance : subkeys_sorted(reg, root, base)) {
            auto key = open_key(reg, root, base + L"\\" + instance, false);
            if (!key) continue;
            auto data = reg.query_value(key->handle, L"FilterData");
            if (data.is_err() || data.value().type != capsule::RegType::Binary) continue;
            const auto& bytes = std::get<std::vector<u8>>(data.value().data);
            const auto filter = decode_filter_data(bytes);
            if (!filter || !filter_matches(*filter, q)) continue;
            Hit hit;
            hit.merit = filter->merit;
            hit.outputs = static_cast<usize>(std::count_if(
                filter->pins.begin(), filter->pins.end(),
                [](const PinData& p) { return (p.flags & kPinFlagOutput) != 0; }));
            hit.match.display = to_u16(L"@device:sw:" + cat + L"\\" + instance);
            hit.match.name = to_u16(query_sz(reg, key->handle, L"FriendlyName").value_or(L""));
            if (const auto text = query_sz(reg, key->handle, L"CLSID")) {
                hit.match.clsid = parse_guid_text(*text).value_or(kGuidNull);
            }
            hits.push_back(std::move(hit));
        }
    }
    std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        if (a.merit != b.merit) return a.merit > b.merit;
        return a.outputs < b.outputs;
    });
    std::vector<Match> out;
    out.reserve(hits.size());
    for (auto& h : hits) out.push_back(std::move(h.match));
    return out;
}

// --- objects -------------------------------------------------------------------

struct MapperObject {
    u32 refs = 1;            // the (inner) object's own count
    GuestAddr outer = 0;     // controlling IUnknown when aggregated
    GuestAddr devenum = 0;   // IFilterMapper3::GetICreateDevEnum's object (one reference)
};

struct EnumObject {
    u32 refs = 1;
    bool reg_filters = false;  // IEnumRegFilters (IFilterMapper) vs IEnumMoniker
    Query query;
    bool computed = false;
    std::vector<Match> matches;
    usize position = 0;
};

struct MapperState {
    std::mutex mutex;
    GuestAddr vtables[kInterfaceCount][2] = {};
    std::unordered_map<GuestAddr, MapperObject> mappers;       // keyed by block base
    std::unordered_map<GuestAddr, GuestAddr> mapper_ifaces;    // interface -> base
    std::unordered_map<GuestAddr, EnumObject> enums;           // keyed by block base
    std::unordered_map<GuestAddr, GuestAddr> enum_ifaces;      // interface -> base
};

MapperState& state_of(ComCoreManager& mgr) {
    static std::mutex slot_mutex;
    std::lock_guard lock(slot_mutex);
    auto& slot = mgr.filter_mapper_state_slot();
    if (!slot) slot = std::make_shared<MapperState>();
    return *std::static_pointer_cast<MapperState>(slot);
}

GuestAddr vtable_for(ComCoreManager& mgr, Marshaler& m, MapperState& st, FilterMapperInterface iface) {
    const usize i = static_cast<usize>(iface);
    const usize b = m.cpu_is_64bit() ? 1 : 0;
    {
        std::lock_guard lock(st.mutex);
        if (st.vtables[i][b] != 0) return st.vtables[i][b];
    }
    std::vector<std::string_view> names;
    for (const auto& row : kMethods) {
        if (row.iface == iface) names.push_back(row.export_name);
    }
    const GuestAddr holder = mgr.allocate_builtin_object(m, names);
    if (holder == 0) return 0;
    const GuestAddr vtable = static_cast<GuestAddr>(m.read_ptr(holder).value_or(0));
    std::lock_guard lock(st.mutex);
    if (st.vtables[i][b] == 0) st.vtables[i][b] = vtable;
    return st.vtables[i][b];
}

GuestAddr new_block(ComCoreManager& mgr, Marshaler& m, MapperState& st,
                    std::initializer_list<FilterMapperInterface> ifaces) {
    const GuestAddr ptr = layout_of(m).ptr;
    std::vector<GuestAddr> vtables;
    for (const auto iface : ifaces) {
        const GuestAddr v = vtable_for(mgr, m, st, iface);
        if (v == 0) return 0;
        vtables.push_back(v);
    }
    const GuestAddr block = mgr.co_task_mem_alloc_guest(ptr * vtables.size());
    if (block == 0) return 0;
    for (usize i = 0; i < vtables.size(); ++i) {
        if (m.write_ptr(block + i * ptr, vtables[i]).is_err()) {
            mgr.co_task_mem_free_guest(block);
            return 0;
        }
    }
    return block;
}

/// Mapper block: [0] non-delegating IUnknown, [1] IFilterMapper,
/// [2] IFilterMapper2/IFilterMapper3 (dshow_qi_census_probe: three identities).
GuestAddr new_mapper(ComCoreManager& mgr, Marshaler& m, MapperState& st, GuestAddr outer) {
    const GuestAddr block = new_block(mgr, m, st,
                                      {FilterMapperInterface::InnerUnknown,
                                       FilterMapperInterface::IFilterMapper,
                                       FilterMapperInterface::IFilterMapper3});
    if (block == 0) return 0;
    const GuestAddr ptr = layout_of(m).ptr;
    std::lock_guard lock(st.mutex);
    MapperObject obj;
    obj.outer = outer;
    st.mappers[block] = obj;
    for (GuestAddr i = 0; i < 3; ++i) st.mapper_ifaces[block + i * ptr] = block;
    return block;
}

/// Enumerator block: [0] IEnumRegFilters / IEnumMoniker, [1] its IUnknown
/// (measured: QueryInterface(IID_IUnknown) is a different pointer).
GuestAddr new_enum(ComCoreManager& mgr, Marshaler& m, MapperState& st, bool reg_filters, Query query) {
    const GuestAddr block = new_block(
        mgr, m, st,
        {reg_filters ? FilterMapperInterface::IEnumRegFilters : FilterMapperInterface::IEnumMoniker,
         FilterMapperInterface::InnerUnknown});
    if (block == 0) return 0;
    const GuestAddr ptr = layout_of(m).ptr;
    std::lock_guard lock(st.mutex);
    EnumObject e;
    e.reg_filters = reg_filters;
    e.query = std::move(query);
    st.enums[block] = std::move(e);
    st.enum_ifaces[block] = block;
    st.enum_ifaces[block + ptr] = block;
    return block;
}

void destroy_mapper(ComCoreManager& mgr, MapperState& st, GuestAddr base) {
    GuestAddr devenum = 0;
    {
        std::lock_guard lock(st.mutex);
        auto it = st.mappers.find(base);
        if (it == st.mappers.end()) return;
        devenum = it->second.devenum;
        st.mappers.erase(it);
        std::erase_if(st.mapper_ifaces, [&](const auto& kv) { return kv.second == base; });
    }
    if (devenum != 0) (void)devenum_release(mgr, devenum);
    mgr.co_task_mem_free_guest(base);
}

// Inner (non-delegating) IUnknown of the mapper.
u32 mapper_inner_add_ref(MapperState& st, GuestAddr base) {
    std::lock_guard lock(st.mutex);
    auto it = st.mappers.find(base);
    return it == st.mappers.end() ? 0 : ++it->second.refs;
}

u32 mapper_inner_release(ComCoreManager& mgr, MapperState& st, GuestAddr base) {
    u32 refs = 0;
    {
        std::lock_guard lock(st.mutex);
        auto it = st.mappers.find(base);
        if (it == st.mappers.end()) return 0;
        refs = it->second.refs > 0 ? --it->second.refs : 0;
    }
    if (refs == 0) destroy_mapper(mgr, st, base);
    return refs;
}

GuestAddr mapper_outer(MapperState& st, GuestAddr base) {
    std::lock_guard lock(st.mutex);
    auto it = st.mappers.find(base);
    return it == st.mappers.end() ? 0 : it->second.outer;
}

/// AddRef through an interface other than the inner IUnknown: the outer
/// object's when aggregated (measured: inner QueryInterface(IFilterMapper2)
/// AddRefs the outer once).
void mapper_iface_add_ref(ComCoreManager& mgr, Marshaler& m, MapperState& st, GuestAddr base) {
    const GuestAddr outer = mapper_outer(st, base);
    if (outer != 0) {
        const u64 args[1] = {outer};
        (void)mgr.call_guest_slot(m, outer, 1, args, 1);
        return;
    }
    (void)mapper_inner_add_ref(st, base);
}

u32 mapper_inner_query_interface(ComCoreManager& mgr, Marshaler& m, MapperState& st, GuestAddr base,
                                 GuestAddr iid_ptr, GuestAddr ppv) {
    if (ppv == 0) return kE_POINTER;
    const auto iid = read_guid(m, iid_ptr);
    if (!iid) {
        (void)m.write_ptr(ppv, 0);
        return kE_INVALIDARG;
    }
    const GuestAddr ptr = layout_of(m).ptr;
    if (guid_equal(*iid, IID_IUNKNOWN)) {
        (void)mapper_inner_add_ref(st, base);
        (void)m.write_ptr(ppv, base);
        return kS_OK;
    }
    GuestAddr out = 0;
    if (guid_equal(*iid, kIidFilterMapper)) out = base + ptr;
    else if (guid_equal(*iid, kIidFilterMapper2) || guid_equal(*iid, kIidFilterMapper3)) out = base + 2 * ptr;
    if (out == 0) {
        (void)m.write_ptr(ppv, 0);
        return kE_NOINTERFACE;
    }
    mapper_iface_add_ref(mgr, m, st, base);
    (void)m.write_ptr(ppv, out);
    return kS_OK;
}

/// IUnknown of IFilterMapper / IFilterMapper2 / IFilterMapper3: the outer
/// object's methods when aggregated, the object's own otherwise.
u32 mapper_delegating_unknown(ComCoreManager& mgr, Marshaler& m, MapperState& st, GuestAddr base,
                              u32 slot) {
    const GuestAddr outer = mapper_outer(st, base);
    if (outer != 0) {
        const u64 args[3] = {outer, m.arg(1), m.arg(2)};
        return mgr.call_guest_slot(m, outer, slot, args, slot == 0 ? 3 : 1);
    }
    switch (slot) {
    case 0: return mapper_inner_query_interface(mgr, m, st, base, m.arg_ptr(1), m.arg_ptr(2));
    case 1: return mapper_inner_add_ref(st, base);
    default: return mapper_inner_release(mgr, st, base);
    }
}

// --- reading the guest's REGFILTER2 ------------------------------------------

/// Reads @p count REGPINTYPES at @p at; false (with @p fault set) on a bad
/// pointer.
bool read_pin_types(Marshaler& m, const Layout& l, GuestAddr at, u32 count, std::vector<PinType>& out,
                    GuestAddr& fault) {
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr entry = at + i * l.rpt_size;
        auto major_ptr = m.read_ptr(entry);
        auto minor_ptr = m.read_ptr(entry + l.rpt_minor);
        if (major_ptr.is_err() || minor_ptr.is_err()) { fault = entry; return false; }
        PinType t;
        if (const GuestAddr p = static_cast<GuestAddr>(major_ptr.value()); p != 0) {
            t.major = read_guid(m, p);
            if (!t.major) { fault = p; return false; }
        }
        if (const GuestAddr p = static_cast<GuestAddr>(minor_ptr.value()); p != 0) {
            t.minor = read_guid(m, p);
            if (!t.minor) { fault = p; return false; }
        }
        out.push_back(t);
    }
    return true;
}

bool read_pins(Marshaler& m, u32 version, u32 count, GuestAddr pins, std::vector<PinData>& out,
               GuestAddr& fault) {
    const Layout& l = layout_of(m);
    for (u32 i = 0; i < count; ++i) {
        PinData pin;
        if (version == 1) {
            // REGFILTERPINS: the name and connects-to fields are not kept.
            const GuestAddr at = pins + i * l.rfp_size;
            auto rendered = m.read_u32(at + l.rfp_rendered);
            auto output = m.read_u32(at + l.rfp_output);
            auto zero = m.read_u32(at + l.rfp_zero);
            auto many = m.read_u32(at + l.rfp_many);
            auto ntypes = m.read_u32(at + l.rfp_ntypes);
            auto types = m.read_ptr(at + l.rfp_types);
            if (rendered.is_err() || output.is_err() || zero.is_err() || many.is_err() ||
                ntypes.is_err() || types.is_err()) {
                fault = at;
                return false;
            }
            pin.flags = (zero.value() != 0 ? kPinFlagZero : 0) |
                        (rendered.value() != 0 ? kPinFlagRenderer : 0) |
                        (many.value() != 0 ? kPinFlagMany : 0) |
                        (output.value() != 0 ? kPinFlagOutput : 0);
            if (!read_pin_types(m, l, static_cast<GuestAddr>(types.value()), ntypes.value(), pin.types, fault)) {
                return false;
            }
        } else {
            const GuestAddr at = pins + i * l.rfp2_size;
            auto flags = m.read_u32(at);
            auto instances = m.read_u32(at + 4);
            auto ntypes = m.read_u32(at + 8);
            auto types = m.read_ptr(at + l.rfp2_types);
            auto nmediums = m.read_u32(at + l.rfp2_nmediums);
            auto mediums = m.read_ptr(at + l.rfp2_mediums);
            auto category = m.read_ptr(at + l.rfp2_category);
            if (flags.is_err() || instances.is_err() || ntypes.is_err() || types.is_err() ||
                nmediums.is_err() || mediums.is_err() || category.is_err()) {
                fault = at;
                return false;
            }
            pin.flags = flags.value();
            pin.instances = instances.value();
            if (!read_pin_types(m, l, static_cast<GuestAddr>(types.value()), ntypes.value(), pin.types, fault)) {
                return false;
            }
            for (u32 j = 0; j < nmediums.value(); ++j) {
                const GuestAddr md_at = static_cast<GuestAddr>(mediums.value()) + j * 24u;
                Medium md;
                auto g = read_guid(m, md_at);
                auto d1 = m.read_u32(md_at + 16);
                auto d2 = m.read_u32(md_at + 20);
                if (!g || d1.is_err() || d2.is_err()) { fault = md_at; return false; }
                md.clsid = *g;
                md.dw1 = d1.value();
                md.dw2 = d2.value();
                pin.mediums.push_back(md);
            }
            if (const GuestAddr c = static_cast<GuestAddr>(category.value()); c != 0) {
                pin.category = read_guid(m, c);
                if (!pin.category) { fault = c; return false; }
            }
        }
        out.push_back(std::move(pin));
    }
    return true;
}

/// Reads @p count (major, minor) GUID pairs; false on a bad pointer.
bool read_type_pairs(Marshaler& m, GuestAddr at, u32 count, std::vector<std::pair<Guid, Guid>>& out,
                     GuestAddr& fault) {
    for (u32 i = 0; i < count; ++i) {
        const auto major = read_guid(m, at + i * 32u);
        const auto minor = read_guid(m, at + i * 32u + 16u);
        if (!major || !minor) { fault = at == 0 ? 0 : at + i * 32u; return false; }
        out.emplace_back(*major, *minor);
    }
    return true;
}

std::optional<Medium> read_medium(Marshaler& m, GuestAddr at, bool& ok) {
    ok = true;
    if (at == 0) return std::nullopt;
    const auto g = read_guid(m, at);
    auto d1 = m.read_u32(at + 16);
    auto d2 = m.read_u32(at + 20);
    if (!g || d1.is_err() || d2.is_err()) { ok = false; return std::nullopt; }
    return Medium{*g, d1.value(), d2.value()};
}

capsule::Registry* registry_or_report(ComCoreManager& mgr, const char* api) {
    capsule::Registry* reg = mgr.registry();
    if (reg == nullptr) unimplemented_once(std::string(api) + ": no capsule registry attached");
    return reg;
}

// --- IFilterMapper2 / IFilterMapper3 ---------------------------------------------

GuestAddr mapper_base(MapperState& st, GuestAddr self) {
    std::lock_guard lock(st.mutex);
    auto it = st.mapper_ifaces.find(self);
    return it == st.mapper_ifaces.end() ? 0 : it->second;
}

u32 create_category(ComCoreManager& mgr, Marshaler& m) {
    // CreateCategory(REFCLSID clsidCategory, DWORD dwCategoryMerit, LPCWSTR Description)
    const auto category = read_guid(m, m.arg_ptr(1));
    const u32 merit = m.arg32(2);
    const GuestAddr desc_ptr = m.arg_ptr(3);
    if (!category) {
        // Windows formats an uninitialized buffer as the key name (measured);
        // there is no Windows answer to reproduce.
        unimplemented_once("IFilterMapper2::CreateCategory: NULL clsidCategory");
        return kE_POINTER;
    }
    capsule::Registry* reg = registry_or_report(mgr, "IFilterMapper2::CreateCategory");
    if (reg == nullptr) return kE_NOTIMPL;
    // Measured: the key exists (empty) when a NULL Description then faults.
    auto key = open_key(*reg, capsule::HKEY_CLASSES_ROOT,
                        instance_path(kClsidActiveMovieCategories, guid_text(*category)), true);
    if (!key) return kE_UNEXPECTED;
    const auto description = guest_text::read_u16z(m.memory(), desc_ptr, kText);
    if (!description) {
        (void)m.raise_access_violation(false, desc_ptr);
        return kE_POINTER;
    }
    set_sz(*reg, key->handle, L"FriendlyName", to_wide(*description));
    set_sz(*reg, key->handle, L"CLSID", guid_text(*category));
    set_dword(*reg, key->handle, L"Merit", merit);
    return kS_OK;
}

u32 unregister_filter2(ComCoreManager& mgr, Marshaler& m) {
    // UnregisterFilter(const CLSID* pclsidCategory, LPCOLESTR szInstance, REFCLSID Filter)
    const GuestAddr cat_ptr = m.arg_ptr(1);
    const GuestAddr inst_ptr = m.arg_ptr(2);
    const GuestAddr filter_ptr = m.arg_ptr(3);
    const Guid category = cat_ptr == 0 ? kClsidLegacyAmFilterCategory
                                       : read_guid(m, cat_ptr).value_or(kClsidLegacyAmFilterCategory);
    std::wstring instance;
    if (inst_ptr != 0) {
        const auto text = guest_text::read_u16z(m.memory(), inst_ptr, kText);
        if (!text) return kE_POINTER;
        instance = to_wide(*text);
    } else {
        const auto filter = read_guid(m, filter_ptr);
        if (!filter) return kS_OK;  // measured: nothing named, nothing removed
        instance = guid_text(*filter);
    }
    capsule::Registry* reg = registry_or_report(mgr, "IFilterMapper2::UnregisterFilter");
    if (reg == nullptr) return kE_NOTIMPL;
    // Measured: S_OK whether or not the key exists, and whatever its CLSID.
    (void)delete_tree(*reg, capsule::HKEY_CLASSES_ROOT, instance_path(category, instance));
    return kS_OK;
}

u32 register_filter2(ComCoreManager& mgr, Marshaler& m) {
    // RegisterFilter(REFCLSID clsidFilter, LPCWSTR Name, IMoniker** ppMoniker,
    //                const CLSID* pclsidCategory, LPCOLESTR szInstance, const REGFILTER2* prf2)
    const auto clsid = read_guid(m, m.arg_ptr(1));
    const GuestAddr name_ptr = m.arg_ptr(2);
    const GuestAddr ppmk = m.arg_ptr(3);
    const GuestAddr cat_ptr = m.arg_ptr(4);
    const GuestAddr inst_ptr = m.arg_ptr(5);
    const GuestAddr prf2 = m.arg_ptr(6);
    if (!clsid) {
        // Windows formats an uninitialized buffer as the CLSID text (measured).
        unimplemented_once("IFilterMapper2::RegisterFilter: NULL clsidFilter");
        return kE_POINTER;
    }
    if (name_ptr == 0) return kE_POINTER;  // measured: nothing written
    const auto name = guest_text::read_u16z(m.memory(), name_ptr, kText);
    if (!name) return kE_POINTER;
    const Layout& l = layout_of(m);
    auto version = m.read_u32(prf2);
    auto merit = m.read_u32(prf2 + 4);
    auto cpins = m.read_u32(prf2 + 8);
    auto rgpins = m.read_ptr(prf2 + l.rf2_rgpins);
    if (prf2 == 0 || version.is_err() || merit.is_err() || cpins.is_err() || rgpins.is_err()) {
        (void)m.raise_access_violation(false, prf2);  // measured: NULL prf2 faults
        return kE_POINTER;
    }
    capsule::Registry* reg = registry_or_report(mgr, "IFilterMapper2::RegisterFilter");
    if (reg == nullptr) return kE_NOTIMPL;

    // The key: *ppMoniker's when one is passed in, else the category's instance.
    GuestAddr in_moniker = 0;
    if (ppmk != 0) in_moniker = static_cast<GuestAddr>(m.read_ptr(ppmk).value_or(0));
    capsule::RegHandle root = capsule::HKEY_CLASSES_ROOT;
    std::wstring path;
    Guid category = kClsidLegacyAmFilterCategory;
    std::wstring instance;
    if (in_moniker != 0) {
        if (!devenum_moniker_registry_key(mgr, in_moniker, root, path)) {
            unimplemented_once("IFilterMapper2::RegisterFilter: *ppMoniker that is not a device moniker");
            return kE_NOTIMPL;
        }
    } else {
        if (cat_ptr != 0) {
            const auto c = read_guid(m, cat_ptr);
            if (!c) {
                (void)m.raise_access_violation(false, cat_ptr);
                return kE_POINTER;
            }
            category = *c;
        }
        if (inst_ptr != 0) {
            const auto text = guest_text::read_u16z(m.memory(), inst_ptr, kText);
            if (!text) {
                (void)m.raise_access_violation(false, inst_ptr);
                return kE_POINTER;
            }
            instance = to_wide(*text);
        } else {
            instance = guid_text(*clsid);
        }
        path = instance_path(category, instance);
    }
    // Measured: *ppMoniker comes back NULL and the caller's reference is not
    // released (the moniker's count is unchanged).
    const auto finish_moniker_in = [&] {
        if (in_moniker != 0) (void)m.write_ptr(ppmk, 0);
    };
    {
        auto key = open_key(*reg, root, path, true);
        if (!key) return kE_UNEXPECTED;
        set_sz(*reg, key->handle, L"FriendlyName", to_wide(*name));
        set_sz(*reg, key->handle, L"CLSID", guid_text(*clsid));
        if (version.value() != 1 && version.value() != 2) {
            finish_moniker_in();
            return kE_INVALIDARG;  // measured: FriendlyName and CLSID are already written
        }
        FilterRecord filter;
        filter.merit = merit.value();
        GuestAddr fault = 0;
        if (!read_pins(m, version.value(), cpins.value(), static_cast<GuestAddr>(rgpins.value()),
                       filter.pins, fault)) {
            (void)m.raise_access_violation(false, fault);
            return kE_POINTER;
        }
        const std::vector<u8> data = encode_filter_data(filter);
        (void)reg->set_value(key->handle, L"FilterData",
                             capsule::RegValue{capsule::RegType::Binary, {data}});
    }
    if (in_moniker != 0) {
        finish_moniker_in();
    } else if (ppmk != 0) {
        const std::u16string display = to_u16(L"@device:sw:" + guid_text(category) + L"\\" + instance);
        u32 eaten = 0;
        GuestAddr moniker = 0;
        const u32 hr = devenum_parse_display_name(mgr, m, display, eaten, moniker);
        if (hr != kS_OK) return hr;
        (void)m.write_ptr(ppmk, moniker);
    }
    return kS_OK;
}

/// EnumMatchingFilters' arguments after ppEnum, shared by both interfaces.
u32 make_enum(ComCoreManager& mgr, Marshaler& m, MapperState& st, GuestAddr pp_enum, bool reg_filters,
              Query query) {
    const GuestAddr object = new_enum(mgr, m, st, reg_filters, std::move(query));
    if (object == 0) {
        (void)m.write_ptr(pp_enum, 0);
        return kE_OUTOFMEMORY;
    }
    (void)m.write_ptr(pp_enum, object);
    return kS_OK;
}

u32 enum_matching_filters2(ComCoreManager& mgr, Marshaler& m, MapperState& st) {
    const GuestAddr pp_enum = m.arg_ptr(1);
    if (pp_enum == 0) return kE_POINTER;
    Query q;
    // dwFlags (argument 2) is ignored (measured: 1 and 0x80000000 list the same).
    q.exact = m.arg32(3) != 0;
    q.merit = m.arg32(4);
    q.in_needed = m.arg32(5) != 0;
    const u32 cin = m.arg32(6);
    const GuestAddr in_types = m.arg_ptr(7);
    const GuestAddr med_in = m.arg_ptr(8);
    const GuestAddr cat_in = m.arg_ptr(9);
    q.render = m.arg32(10) != 0;
    q.out_needed = m.arg32(11) != 0;
    const u32 cout = m.arg32(12);
    const GuestAddr out_types = m.arg_ptr(13);
    const GuestAddr med_out = m.arg_ptr(14);
    const GuestAddr cat_out = m.arg_ptr(15);
    GuestAddr fault = 0;
    bool ok = true;
    if (q.in_needed) {
        if (!read_type_pairs(m, in_types, cin, q.in_types, fault)) {
            (void)m.raise_access_violation(false, fault);  // measured: cInputTypes 1, NULL types faults
            return kE_POINTER;
        }
        q.med_in = read_medium(m, med_in, ok);
        if (!ok) { (void)m.raise_access_violation(false, med_in); return kE_POINTER; }
        if (cat_in != 0) {
            q.cat_in = read_guid(m, cat_in);
            if (!q.cat_in) { (void)m.raise_access_violation(false, cat_in); return kE_POINTER; }
        }
    }
    if (q.out_needed) {
        if (!read_type_pairs(m, out_types, cout, q.out_types, fault)) {
            (void)m.raise_access_violation(false, fault);
            return kE_POINTER;
        }
        q.med_out = read_medium(m, med_out, ok);
        if (!ok) { (void)m.raise_access_violation(false, med_out); return kE_POINTER; }
        if (cat_out != 0) {
            q.cat_out = read_guid(m, cat_out);
            if (!q.cat_out) { (void)m.raise_access_violation(false, cat_out); return kE_POINTER; }
        }
    }
    return make_enum(mgr, m, st, pp_enum, false, std::move(q));
}

u32 get_icreate_dev_enum(ComCoreManager& mgr, Marshaler& m, MapperState& st, GuestAddr base) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) {
        (void)m.raise_access_violation(true, 0);  // measured: NULL faults
        return kE_POINTER;
    }
    GuestAddr devenum = 0;
    {
        std::lock_guard lock(st.mutex);
        devenum = st.mappers[base].devenum;
    }
    if (devenum == 0) {
        const GuestAddr slot = mgr.co_task_mem_alloc_guest(8);
        if (slot == 0) return kE_OUTOFMEMORY;
        (void)m.write_ptr(slot, 0);
        bool claimed = false;
        const u32 hr = devenum_co_create_instance(mgr, m, kClsidSystemDeviceEnum, kIidCreateDevEnum, 0,
                                                  slot, claimed);
        devenum = static_cast<GuestAddr>(m.read_ptr(slot).value_or(0));
        mgr.co_task_mem_free_guest(slot);
        if (!claimed || hr != kS_OK || devenum == 0) return claimed ? hr : kE_UNEXPECTED;
        std::lock_guard lock(st.mutex);
        auto& cached = st.mappers[base].devenum;
        if (cached == 0) {
            cached = devenum;
        } else {
            (void)devenum_release(mgr, devenum);
            devenum = cached;
        }
    }
    (void)devenum_add_ref(mgr, devenum);
    (void)m.write_ptr(out, devenum);
    return kS_OK;
}

// --- IFilterMapper -----------------------------------------------------------------

std::wstring filter_clsid_path(const Guid& clsid) { return L"CLSID\\" + guid_text(clsid); }

u32 register_filter1(ComCoreManager& mgr, Marshaler& m) {
    // RegisterFilter(CLSID clsid, LPCWSTR Name, DWORD dwMerit)
    ArgCursor a(m);
    const auto clsid = a.clsid();
    const GuestAddr name_ptr = a.ptr();
    const u32 merit = a.dword();
    if (!clsid) return kE_POINTER;
    if (name_ptr == 0) return kE_POINTER;  // measured: nothing written
    const auto name = guest_text::read_u16z(m.memory(), name_ptr, kText);
    if (!name) return kE_POINTER;
    capsule::Registry* reg = registry_or_report(mgr, "IFilterMapper::RegisterFilter");
    if (reg == nullptr) return kE_NOTIMPL;
    const RegHandle root = capsule::HKEY_CLASSES_ROOT;
    {
        auto key = open_key(*reg, root, L"Filter\\" + guid_text(*clsid), true);
        if (!key) return kE_UNEXPECTED;
        set_sz(*reg, key->handle, L"", to_wide(*name));
    }
    auto key = open_key(*reg, root, filter_clsid_path(*clsid), true);
    if (!key) return kE_UNEXPECTED;
    set_dword(*reg, key->handle, L"Merit", merit);
    if (!open_key(*reg, root, filter_clsid_path(*clsid) + L"\\Pins", true)) return kE_UNEXPECTED;
    return kS_OK;
}

/// "Pins\<name>" (an empty name is the Pins key itself, measured).
std::wstring pin_path(const Guid& clsid, const std::u16string& name) {
    std::wstring path = filter_clsid_path(clsid) + L"\\Pins";
    if (!name.empty()) path += L"\\" + to_wide(name);
    return path;
}

u32 register_pin(ComCoreManager& mgr, Marshaler& m) {
    // RegisterPin(CLSID Filter, LPCWSTR Name, BOOL bRendered, BOOL bOutput, BOOL bZero,
    //             BOOL bMany, CLSID ConnectsToFilter, LPCWSTR ConnectsToPin)
    ArgCursor a(m);
    const auto filter = a.clsid();
    const GuestAddr name_ptr = a.ptr();
    const bool rendered = a.dword() != 0;
    const bool output = a.dword() != 0;
    const bool zero = a.dword() != 0;
    const bool many = a.dword() != 0;
    const auto connects_filter = a.clsid();
    const GuestAddr connects_pin_ptr = a.ptr();
    if (!filter || !connects_filter) return kE_POINTER;
    if (name_ptr == 0) return kE_POINTER;
    const auto name = guest_text::read_u16z(m.memory(), name_ptr, kText);
    if (!name) return kE_POINTER;
    std::optional<std::u16string> connects_pin;
    if (connects_pin_ptr != 0) {
        connects_pin = guest_text::read_u16z(m.memory(), connects_pin_ptr, kText);
        if (!connects_pin) return kE_POINTER;
    }
    // Measured: a rendered output pin, and a connects-to filter without a
    // connects-to pin, are E_INVALIDARG.
    if (rendered && output) return kE_INVALIDARG;
    const bool has_filter = !guid_equal(*connects_filter, kGuidNull);
    if (has_filter && !connects_pin) return kE_INVALIDARG;
    capsule::Registry* reg = registry_or_report(mgr, "IFilterMapper::RegisterPin");
    if (reg == nullptr) return kE_NOTIMPL;
    const RegHandle root = capsule::HKEY_CLASSES_ROOT;
    if (!key_exists(*reg, root, filter_clsid_path(*filter))) return kVFW_E_BAD_KEY;
    const std::wstring path = pin_path(*filter, *name);
    auto key = open_key(*reg, root, path, true);
    if (!key) return kE_UNEXPECTED;
    set_dword(*reg, key->handle, L"Direction", output ? 1u : 0u);
    set_dword(*reg, key->handle, L"IsRendered", rendered ? 1u : 0u);
    set_dword(*reg, key->handle, L"AllowedZero", zero ? 1u : 0u);
    set_dword(*reg, key->handle, L"AllowedMany", many ? 1u : 0u);
    if (has_filter) set_sz(*reg, key->handle, L"ConnectsToFilter", guid_text(*connects_filter));
    if (connects_pin) set_sz(*reg, key->handle, L"ConnectsToPin", to_wide(*connects_pin));
    if (!open_key(*reg, root, path + L"\\Types", true)) return kE_UNEXPECTED;
    return kS_OK;
}

u32 register_pin_type(ComCoreManager& mgr, Marshaler& m) {
    // RegisterPinType(CLSID clsFilter, LPCWSTR strName, CLSID clsMajorType, CLSID clsSubType)
    ArgCursor a(m);
    const auto filter = a.clsid();
    const GuestAddr name_ptr = a.ptr();
    const auto major = a.clsid();
    const auto minor = a.clsid();
    if (!filter || !major || !minor) return kE_POINTER;
    if (name_ptr == 0) return kE_POINTER;
    const auto name = guest_text::read_u16z(m.memory(), name_ptr, kText);
    if (!name) return kE_POINTER;
    capsule::Registry* reg = registry_or_report(mgr, "IFilterMapper::RegisterPinType");
    if (reg == nullptr) return kE_NOTIMPL;
    const RegHandle root = capsule::HKEY_CLASSES_ROOT;
    const std::wstring path = pin_path(*filter, *name);
    if (!key_exists(*reg, root, path)) return kVFW_E_BAD_KEY;
    if (!open_key(*reg, root, path + L"\\Types\\" + guid_text(*major) + L"\\" + guid_text(*minor), true)) {
        return kE_UNEXPECTED;
    }
    return kS_OK;
}

u32 unregister_filter1(ComCoreManager& mgr, Marshaler& m) {
    // UnregisterFilter(CLSID Filter)
    ArgCursor a(m);
    const auto filter = a.clsid();
    if (!filter) return kE_POINTER;
    capsule::Registry* reg = registry_or_report(mgr, "IFilterMapper::UnregisterFilter");
    if (reg == nullptr) return kE_NOTIMPL;
    const RegHandle root = capsule::HKEY_CLASSES_ROOT;
    (void)delete_tree(*reg, root, L"Filter\\" + guid_text(*filter));
    // Measured: the CLSID key itself stays, emptied of Merit and Pins.
    (void)delete_tree(*reg, root, filter_clsid_path(*filter) + L"\\Pins");
    if (auto key = open_key(*reg, root, filter_clsid_path(*filter), false)) {
        (void)reg->delete_value(key->handle, L"Merit");
    }
    return kS_OK;
}

u32 unregister_pin(ComCoreManager& mgr, Marshaler& m) {
    // UnregisterPin(CLSID Filter, LPCWSTR Name)
    ArgCursor a(m);
    const auto filter = a.clsid();
    const GuestAddr name_ptr = a.ptr();
    if (!filter || name_ptr == 0) return kE_POINTER;
    const auto name = guest_text::read_u16z(m.memory(), name_ptr, kText);
    if (!name) return kE_POINTER;
    capsule::Registry* reg = registry_or_report(mgr, "IFilterMapper::UnregisterPin");
    if (reg == nullptr) return kE_NOTIMPL;
    (void)delete_tree(*reg, capsule::HKEY_CLASSES_ROOT, pin_path(*filter, *name));
    return kS_OK;  // measured: also for a pin or filter that is not registered
}

u32 enum_matching_filters1(ComCoreManager& mgr, Marshaler& m, MapperState& st) {
    // EnumMatchingFilters(IEnumRegFilters** ppEnum, DWORD dwMerit, BOOL bInputNeeded,
    //     CLSID clsInMaj, CLSID clsInSub, BOOL bRender, BOOL bOututNeeded,
    //     CLSID clsOutMaj, CLSID clsOutSub)
    ArgCursor a(m);
    const GuestAddr pp_enum = a.ptr();
    Query q;
    q.merit = a.dword();
    q.in_needed = a.dword() != 0;
    const auto in_major = a.clsid();
    const auto in_minor = a.clsid();
    q.render = a.dword() != 0;
    q.out_needed = a.dword() != 0;
    const auto out_major = a.clsid();
    const auto out_minor = a.clsid();
    if (pp_enum == 0) return kE_POINTER;
    if (!in_major || !in_minor || !out_major || !out_minor) return kE_POINTER;
    // Measured: IFilterMapper2's match with bExactMatch FALSE.
    q.in_types.emplace_back(*in_major, *in_minor);
    q.out_types.emplace_back(*out_major, *out_minor);
    return make_enum(mgr, m, st, pp_enum, true, std::move(q));
}

// --- the enumerators ---------------------------------------------------------------

u32 enum_add_ref(MapperState& st, GuestAddr base) {
    std::lock_guard lock(st.mutex);
    auto it = st.enums.find(base);
    return it == st.enums.end() ? 0 : ++it->second.refs;
}

u32 enum_release(ComCoreManager& mgr, MapperState& st, GuestAddr base) {
    {
        std::lock_guard lock(st.mutex);
        auto it = st.enums.find(base);
        if (it == st.enums.end()) return 0;
        if (it->second.refs > 1) return --it->second.refs;
        st.enums.erase(it);
        std::erase_if(st.enum_ifaces, [&](const auto& kv) { return kv.second == base; });
    }
    mgr.co_task_mem_free_guest(base);
    return 0;
}

u32 enum_query_interface(Marshaler& m, MapperState& st, GuestAddr base) {
    const GuestAddr ppv = m.arg_ptr(2);
    if (ppv == 0) return kE_POINTER;
    const auto iid = read_guid(m, m.arg_ptr(1));
    if (!iid) {
        (void)m.write_ptr(ppv, 0);
        return kE_INVALIDARG;
    }
    bool reg_filters = false;
    {
        std::lock_guard lock(st.mutex);
        auto it = st.enums.find(base);
        if (it == st.enums.end()) return kE_UNEXPECTED;
        reg_filters = it->second.reg_filters;
    }
    GuestAddr out = 0;
    if (guid_equal(*iid, IID_IUNKNOWN)) out = base + layout_of(m).ptr;
    else if (guid_equal(*iid, reg_filters ? kIidEnumRegFilters : kIidEnumMoniker)) out = base;
    if (out == 0) {
        (void)m.write_ptr(ppv, 0);
        return kE_NOINTERFACE;
    }
    (void)enum_add_ref(st, base);
    (void)m.write_ptr(ppv, out);
    return kS_OK;
}

/// One IEnumRegFilters element: a CoTaskMemAlloc'd REGFILTER with Name
/// pointing just past it (measured: Name at offset sizeof(REGFILTER)).
GuestAddr new_reg_filter(ComCoreManager& mgr, Marshaler& m, const Match& match) {
    const Layout& l = layout_of(m);
    const GuestAddr block = mgr.co_task_mem_alloc_guest(l.rf_size + (match.name.size() + 1) * 2);
    if (block == 0) return 0;
    (void)write_guid(m, block, match.clsid);
    const GuestAddr name = block + l.rf_size;
    (void)m.write_ptr(block + 16, name);
    for (usize i = 0; i < match.name.size(); ++i) (void)m.write_u16(name + i * 2, match.name[i]);
    (void)m.write_u16(name + match.name.size() * 2, 0);
    return block;
}

u32 enum_next(ComCoreManager& mgr, Marshaler& m, MapperState& st, GuestAddr base) {
    const u32 celt = m.arg32(1);
    const GuestAddr rgelt = m.arg_ptr(2);
    const GuestAddr fetched = m.arg_ptr(3);
    // The match list is built on first use (measured: a filter unregistered
    // after EnumMatchingFilters returned is not enumerated).
    bool reg_filters = false;
    bool computed = false;
    Query query;
    {
        std::lock_guard lock(st.mutex);
        auto it = st.enums.find(base);
        if (it == st.enums.end()) return kE_UNEXPECTED;
        reg_filters = it->second.reg_filters;
        computed = it->second.computed;
        if (!computed) query = it->second.query;
    }
    if (!computed) {
        capsule::Registry* reg = registry_or_report(mgr, "EnumMatchingFilters");
        std::vector<Match> matches = reg != nullptr ? run_query(*reg, query) : std::vector<Match>{};
        std::lock_guard lock(st.mutex);
        auto it = st.enums.find(base);
        if (it == st.enums.end()) return kE_UNEXPECTED;
        if (!it->second.computed) {
            it->second.matches = std::move(matches);
            it->second.computed = true;
        }
    }
    std::vector<Match> batch;
    {
        std::lock_guard lock(st.mutex);
        auto& e = st.enums[base];
        // Measured on IEnumRegFilters: an exhausted enumerator answers S_FALSE
        // before any argument check.
        if (e.position >= e.matches.size()) {
            if (fetched != 0) (void)m.write_u32(fetched, 0);
            return kS_FALSE;
        }
        if (celt > 1 && fetched == 0) return kE_INVALIDARG;
        if (rgelt == 0) return kE_POINTER;
        while (batch.size() < celt && e.position < e.matches.size()) {
            batch.push_back(e.matches[e.position++]);
        }
    }
    const GuestAddr ptr = layout_of(m).ptr;
    u32 n = 0;
    for (const auto& match : batch) {
        GuestAddr element = 0;
        if (reg_filters) {
            element = new_reg_filter(mgr, m, match);
        } else {
            u32 eaten = 0;
            if (devenum_parse_display_name(mgr, m, match.display, eaten, element) != kS_OK) element = 0;
        }
        if (element == 0) break;
        (void)m.write_ptr(rgelt + n * ptr, element);
        ++n;
    }
    if (n < batch.size()) {
        std::lock_guard lock(st.mutex);
        st.enums[base].position -= batch.size() - n;
    }
    if (fetched != 0) (void)m.write_u32(fetched, n);
    return n == celt ? kS_OK : kS_FALSE;
}

u32 enum_method(ComCoreManager& mgr, Marshaler& m, MapperState& st, GuestAddr base, u32 slot) {
    switch (slot) {
    case 0: return enum_query_interface(m, st, base);
    case 1: return enum_add_ref(st, base);
    case 2: return enum_release(mgr, st, base);
    case 3: return enum_next(mgr, m, st, base);
    case 4: return kE_NOTIMPL;  // Skip: measured E_NOTIMPL on both enumerators
    case 5: {
        std::lock_guard lock(st.mutex);
        st.enums[base].position = 0;
        return kS_OK;
    }
    case 6: return kE_NOTIMPL;  // Clone: measured E_NOTIMPL (also for a NULL out pointer)
    default: return kE_NOTIMPL;
    }
}

// --- dispatch --------------------------------------------------------------------------

u32 dispatch(ComCoreManager& mgr, Marshaler& m, FilterMapperInterface iface, u32 slot) {
    MapperState& st = state_of(mgr);
    const GuestAddr self = m.arg_ptr(0);
    if (iface == FilterMapperInterface::InnerUnknown) {
        GuestAddr base = 0;
        bool is_mapper = false;
        {
            std::lock_guard lock(st.mutex);
            if (st.mappers.contains(self)) {
                base = self;
                is_mapper = true;
            } else if (auto it = st.enum_ifaces.find(self); it != st.enum_ifaces.end()) {
                base = it->second;
            }
        }
        if (base == 0) return slot == 0 ? kE_UNEXPECTED : 0;
        if (!is_mapper) return enum_method(mgr, m, st, base, slot);
        switch (slot) {
        case 0: return mapper_inner_query_interface(mgr, m, st, base, m.arg_ptr(1), m.arg_ptr(2));
        case 1: return mapper_inner_add_ref(st, base);
        default: return mapper_inner_release(mgr, st, base);
        }
    }
    if (iface == FilterMapperInterface::IEnumRegFilters || iface == FilterMapperInterface::IEnumMoniker) {
        GuestAddr base = 0;
        {
            std::lock_guard lock(st.mutex);
            if (auto it = st.enum_ifaces.find(self); it != st.enum_ifaces.end()) base = it->second;
        }
        if (base == 0) return slot == 0 ? kE_UNEXPECTED : 0;
        return enum_method(mgr, m, st, base, slot);
    }
    const GuestAddr base = mapper_base(st, self);
    if (base == 0) return slot <= 2 && slot != 0 ? 0 : kE_UNEXPECTED;
    if (slot <= 2) return mapper_delegating_unknown(mgr, m, st, base, slot);
    if (iface == FilterMapperInterface::IFilterMapper) {
        switch (slot) {
        case 3: return register_filter1(mgr, m);
        case 4: return kE_NOTIMPL;  // RegisterFilterInstance: E_NOTIMPL on Windows, MRId untouched
        case 5: return register_pin(mgr, m);
        case 6: return register_pin_type(mgr, m);
        case 7: return unregister_filter1(mgr, m);
        case 8: return kE_NOTIMPL;  // UnregisterFilterInstance: E_NOTIMPL on Windows
        case 9: return unregister_pin(mgr, m);
        case 10: return enum_matching_filters1(mgr, m, st);
        default: return kE_NOTIMPL;
        }
    }
    switch (slot) {  // IFilterMapper2 / IFilterMapper3
    case 3: return create_category(mgr, m);
    case 4: return unregister_filter2(mgr, m);
    case 5: return register_filter2(mgr, m);
    case 6: return enum_matching_filters2(mgr, m, st);
    case 7: return get_icreate_dev_enum(mgr, m, st, base);
    default: return kE_NOTIMPL;
    }
}

} // namespace

bool filter_mapper_is_clsid(const Guid& clsid) {
    return guid_equal(clsid, kClsidFilterMapper2) || guid_equal(clsid, kClsidFilterMapper);
}

u32 filter_mapper_co_create_instance(ComCoreManager& mgr, Marshaler& m, const Guid& clsid,
                                     const Guid& iid, GuestAddr outer, GuestAddr ppv, bool& claimed) {
    claimed = filter_mapper_is_clsid(clsid);
    if (!claimed) return kE_UNEXPECTED;
    if (ppv == 0) return kE_POINTER;
    MapperState& st = state_of(mgr);
    if (outer != 0) {
        // Measured: an aggregating caller asking for anything but IUnknown is
        // E_NOINTERFACE with *ppv NULL.
        if (!guid_equal(iid, IID_IUNKNOWN)) {
            (void)m.write_ptr(ppv, 0);
            return kE_NOINTERFACE;
        }
        const GuestAddr object = new_mapper(mgr, m, st, outer);
        if (object == 0) {
            (void)m.write_ptr(ppv, 0);
            return kE_OUTOFMEMORY;
        }
        (void)m.write_ptr(ppv, object);
        return kS_OK;
    }
    const GuestAddr object = new_mapper(mgr, m, st, 0);
    if (object == 0) {
        (void)m.write_ptr(ppv, 0);
        return kE_OUTOFMEMORY;
    }
    const GuestAddr ptr = layout_of(m).ptr;
    GuestAddr out = 0;
    if (guid_equal(iid, IID_IUNKNOWN)) out = object;
    else if (guid_equal(iid, kIidFilterMapper)) out = object + ptr;
    else if (guid_equal(iid, kIidFilterMapper2) || guid_equal(iid, kIidFilterMapper3)) out = object + 2 * ptr;
    if (out == 0) {
        destroy_mapper(mgr, st, object);
        (void)m.write_ptr(ppv, 0);
        return kE_NOINTERFACE;
    }
    (void)m.write_ptr(ppv, out);
    return kS_OK;
}

u32 filter_mapper_create_aggregated(ComCoreManager& mgr, Marshaler& m, GuestAddr outer_unknown,
                                    GuestAddr& inner_unknown) {
    inner_unknown = 0;
    if (outer_unknown == 0) return kE_POINTER;
    const GuestAddr object = new_mapper(mgr, m, state_of(mgr), outer_unknown);
    if (object == 0) return kE_OUTOFMEMORY;
    inner_unknown = object;
    return kS_OK;
}

void filter_mapper_release_inner(ComCoreManager& mgr, Marshaler& m, GuestAddr inner_unknown) {
    (void)m;
    (void)mapper_inner_release(mgr, state_of(mgr), inner_unknown);
}

u32 filter_mapper_method(ComCoreManager& mgr, Marshaler& m, FilterMapperInterface iface, u32 slot) {
    return dispatch(mgr, m, iface, slot);
}

void append_filter_mapper_thunks(DllExports& exports, ComCoreManager& mgr) {
    for (const auto& row : kMethods) {
        exports.entries.push_back(ExportEntry{
            std::string(row.export_name), 0,
            [&mgr, iface = row.iface, slot = row.slot](Marshaler& m) {
                m.set_return(filter_mapper_method(mgr, m, iface, slot));
            },
            static_cast<u16>(row.stdcall_bytes)});
    }
}

} // namespace vitreo::winapi::ole32
