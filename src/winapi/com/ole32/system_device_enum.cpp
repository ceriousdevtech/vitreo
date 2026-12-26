// SPDX-License-Identifier: LGPL-2.1-only
/// @file system_device_enum.cpp
/// @brief CLSID_SystemDeviceEnum: ICreateDevEnum, IEnumMoniker and the device
/// moniker objects.
///
/// Measured on Windows 11, x64 and x86 identically
/// (tools/oracle_probe/devenum_probe, devenum_bag_probe,
/// dxdiag_devenum_edge_probe):
///   * CreateClassEnumerator(…, NULL, …) is E_POINTER. A category with no
///     devices, or an unknown one, is S_FALSE with *ppEnumMoniker NULL. A NULL
///     category faults on Windows (Vitreo raises the same read fault).
///   * AudioRendererCategory with no audio driver installed lists "Default
///     DirectSound Device" then "Default WaveOut Device". devenum caches such
///     class-manager categories under
///     HKCU\Software\Microsoft\ActiveMovie\devenum\{category}\<FriendlyName>,
///     rewriting the values on each enumeration; other categories are the
///     filters registered under HKCR\CLSID\{category}\Instance\<key>.
///   * The moniker is one object exposing IMoniker (IPersist, IPersistStream),
///     IPropertyBag and IParseDisplayName; its property bag IS that registry
///     key: names are case-insensitive, Write persists, a missing value is
///     HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) with the VARIANT untouched, a
///     typed read of another type is E_INVALIDARG, NULL name/VARIANT are
///     E_POINTER. REG_SZ reads as VT_BSTR, REG_DWORD as VT_I4, REG_BINARY as
///     VT_ARRAY|VT_UI1.
///   * BindToStorage(IID_IPropertyBag) gives the bag; another IID is
///     E_NOINTERFACE with *ppv NULL. GetClassID is CLSID_CDeviceMoniker,
///     IsDirty S_FALSE, IsSystemMoniker S_FALSE with MKSYS_NONE, Hash 0,
///     IsEqual(self) S_OK. GetDisplayName is
///     "@device:cm:{category}\<FriendlyName>" for a class-manager entry.
///   * IEnumMoniker::Next: celt 0 is E_INVALIDARG, celt > 1 with a NULL
///     pceltFetched is E_POINTER, fewer than celt is S_FALSE; Skip past the
///     end is S_FALSE; Clone keeps the position.

#include "winapi/com/ole32/system_device_enum.hpp"

#include "capsule/registry/registry.hpp"
#include "winapi/common/guid_text.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/guest_text.hpp"
#include "ole_guid_internal.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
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
constexpr u32 kCLASS_E_NOAGGREGATION = 0x80040110u;
constexpr u32 kREGDB_E_CLASSNOTREG = 0x80040154u;
constexpr u32 kFileNotFound = 0x80070002u;  // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
constexpr u32 kCLSCTX_INPROC_SERVER = 0x1u;
constexpr u32 kCDEF_CLASS_DEFAULT = 0x1u;    // strmif.h
constexpr u32 kMKSYS_NONE = 0;

constexpr u16 VT_EMPTY = 0, VT_I4 = 3, VT_BSTR = 8, VT_UI1 = 17, VT_ARRAY = 0x2000;

enum class DevEnumValueKind : u8 { Sz, Dword, Binary };
struct DevEnumDefaultValue {
    usize entry;
    std::u16string_view name;
    DevEnumValueKind kind;
    std::u16string_view text;
    u32 dword;
    std::span<const u8> binary;
};

#define DEVENUM_DATA
#include "winapi/com/ole32/devenum_tables_generated.inc"
#undef DEVENUM_DATA

struct MethodRow {
    DevEnumInterface iface;
    std::string_view export_name;
    u32 slot;
    u32 stdcall_bytes;
};
constexpr MethodRow kMethods[] = {
#define DEVENUM_METHOD(iface, method, slot, bytes) \
    {DevEnumInterface::iface, "Vitreo_" #iface "_" #method, slot, bytes},
#include "winapi/com/ole32/devenum_tables_generated.inc"
#undef DEVENUM_METHOD
};
constexpr usize kInterfaceCount = 5;

void unimplemented_once(const std::string& what) {
    static std::mutex mutex;
    static std::set<std::string> reported;
    std::lock_guard lock(mutex);
    if (reported.insert(what).second) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED devenum!%s\n", what.c_str());
    }
}

std::wstring guid_registry_text(const Guid& g) {
    const std::string text =
        format_guid_text(g, GuidTextForm::BracedUpper);
    return std::wstring(text.begin(), text.end());
}

std::wstring to_wide(std::u16string_view text) { return std::wstring(text.begin(), text.end()); }
std::u16string to_u16(std::wstring_view text) { return std::u16string(text.begin(), text.end()); }

/// One device: the registry key its property bag is.
struct DeviceEntry {
    capsule::RegHandle root = 0;
    std::wstring key_path;
    std::u16string display_name;
};

struct DevEnumObject { u32 refs = 1; };
struct EnumObject {
    u32 refs = 1;
    std::shared_ptr<const std::vector<DeviceEntry>> entries;
    usize position = 0;
};
struct MonikerObject {
    u32 refs = 1;
    DeviceEntry entry;
};

struct DevEnumState {
    std::mutex mutex;
    GuestAddr vtables[kInterfaceCount][2] = {};
    std::unordered_map<GuestAddr, DevEnumObject> devenums;
    std::unordered_map<GuestAddr, EnumObject> enums;
    std::unordered_map<GuestAddr, MonikerObject> monikers;     // keyed by block base
    std::unordered_map<GuestAddr, GuestAddr> moniker_ifaces;   // any interface -> base
};

DevEnumState& state_of(ComCoreManager& mgr) {
    static std::mutex slot_mutex;
    std::lock_guard lock(slot_mutex);
    auto& slot = mgr.devenum_state_slot();
    if (!slot) slot = std::make_shared<DevEnumState>();
    return *std::static_pointer_cast<DevEnumState>(slot);
}

GuestAddr vtable_for(ComCoreManager& mgr, Marshaler& m, DevEnumState& st, DevEnumInterface iface) {
    const usize i = static_cast<usize>(iface);
    const usize b = m.cpu_is_64bit() ? 1 : 0;
    std::lock_guard lock(st.mutex);
    if (st.vtables[i][b] != 0) return st.vtables[i][b];
    std::vector<std::string_view> names;
    for (const auto& row : kMethods) {
        if (row.iface == iface) names.push_back(row.export_name);
    }
    const GuestAddr holder = mgr.allocate_builtin_object(m, names);
    if (holder == 0) return 0;
    st.vtables[i][b] = static_cast<GuestAddr>(m.read_ptr(holder).value_or(0));
    return st.vtables[i][b];
}

/// A block of @p ifaces.size() interface pointers, each set to its vtable.
GuestAddr new_block(ComCoreManager& mgr, Marshaler& m, DevEnumState& st,
                    std::initializer_list<DevEnumInterface> ifaces) {
    const GuestAddr ptr = m.cpu_is_64bit() ? 8u : 4u;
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

std::optional<Guid> read_guid(Marshaler& m, GuestAddr at) {
    if (at == 0) return std::nullopt;
    auto g = m.read_struct<Guid>(at);
    if (g.is_err()) return std::nullopt;
    return g.value();
}

constexpr guest_text::U16zLimits kNameText{32767, guest_text::OnFault::Fail, guest_text::OnCap::Truncate};

GuestAddr co_task_wide(ComCoreManager& mgr, Marshaler& m, std::u16string_view text) {
    const GuestAddr at = mgr.co_task_mem_alloc_guest((text.size() + 1) * 2);
    if (at == 0) return 0;
    for (usize i = 0; i < text.size(); ++i) (void)m.write_u16(at + i * 2, text[i]);
    (void)m.write_u16(at + text.size() * 2, 0);
    return at;
}

// --- categories ------------------------------------------------------------

/// Rewrite the class-manager cache for AudioRendererCategory and list it.
std::optional<std::vector<DeviceEntry>> audio_renderers(ComCoreManager& mgr,
                                                        capsule::Registry& reg) {
    if (mgr.audio_renderer() != nullptr) {
        unimplemented_once(
            "ICreateDevEnum::CreateClassEnumerator AudioRendererCategory: the per-endpoint "
            "\"DirectSound: <device>\" / \"<device>\" entries (only the defaults are listed)");
    }
    const std::wstring category = guid_registry_text(kAudioRendererCategory);
    const std::wstring base = L"Software\\Microsoft\\ActiveMovie\\devenum\\" + category + L"\\";
    std::vector<std::wstring> names(kAudioRendererCount);
    for (const auto& v : kAudioRendererValues) {
        if (v.name == u"FriendlyName") names[v.entry] = to_wide(v.text);
    }
    std::vector<DeviceEntry> entries;
    for (usize i = 0; i < kAudioRendererCount; ++i) {
        const std::wstring path = base + names[i];
        auto key = reg.open_key(capsule::HKEY_CURRENT_USER, path, true);
        if (key.is_err()) return std::nullopt;
        for (const auto& v : kAudioRendererValues) {
            if (v.entry != i) continue;
            capsule::RegValue value;
            if (v.kind == DevEnumValueKind::Sz) {
                value = capsule::RegValue{capsule::RegType::Sz, {to_wide(v.text)}};
            } else if (v.kind == DevEnumValueKind::Dword) {
                value = capsule::RegValue{capsule::RegType::Dword, {v.dword}};
            } else {
                value = capsule::RegValue{capsule::RegType::Binary,
                                          {std::vector<u8>(v.binary.begin(), v.binary.end())}};
            }
            (void)reg.set_value(key.value(), to_wide(v.name), value);
        }
        reg.close_key(key.value());
        entries.push_back(DeviceEntry{capsule::HKEY_CURRENT_USER, path,
                                      to_u16(L"@device:cm:" + category + L"\\" + names[i])});
    }
    return entries;
}

/// The filters registered under HKCR\CLSID\{category}\Instance.
std::vector<DeviceEntry> registered_filters(capsule::Registry& reg, const Guid& category) {
    const std::wstring cat = guid_registry_text(category);
    const std::wstring path = L"CLSID\\" + cat + L"\\Instance";
    std::vector<DeviceEntry> entries;
    auto key = reg.open_key(capsule::HKEY_CLASSES_ROOT, path, false);
    if (key.is_err()) return entries;
    auto names = reg.enum_keys(key.value());
    reg.close_key(key.value());
    if (names.is_err()) return entries;
    for (const auto& name : names.value()) {
        entries.push_back(DeviceEntry{capsule::HKEY_CLASSES_ROOT, path + L"\\" + name,
                                      to_u16(L"@device:sw:" + cat + L"\\" + name)});
    }
    return entries;
}

// --- IUnknown --------------------------------------------------------------

enum class Kind { None, DevEnum, Enum, Moniker };

Kind kind_of(DevEnumState& st, GuestAddr self, GuestAddr* base) {
    if (st.devenums.contains(self)) { *base = self; return Kind::DevEnum; }
    if (st.enums.contains(self)) { *base = self; return Kind::Enum; }
    if (auto it = st.moniker_ifaces.find(self); it != st.moniker_ifaces.end()) {
        *base = it->second;
        return Kind::Moniker;
    }
    return Kind::None;
}

u32* refs_of(DevEnumState& st, Kind kind, GuestAddr base) {
    switch (kind) {
    case Kind::DevEnum: return &st.devenums[base].refs;
    case Kind::Enum: return &st.enums[base].refs;
    case Kind::Moniker: return &st.monikers[base].refs;
    default: return nullptr;
    }
}

u32 query_interface(Marshaler& m, DevEnumState& st) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr ppv = m.arg_ptr(2);
    if (ppv == 0) return kE_POINTER;
    const auto iid = read_guid(m, m.arg_ptr(1));
    if (!iid) {
        (void)m.write_ptr(ppv, 0);
        return kE_INVALIDARG;
    }
    const GuestAddr ptr = m.cpu_is_64bit() ? 8u : 4u;
    GuestAddr out = 0;
    {
        std::lock_guard lock(st.mutex);
        GuestAddr base = 0;
        const Kind kind = kind_of(st, self, &base);
        const bool unknown = guid_equal(*iid, IID_IUNKNOWN);
        switch (kind) {
        case Kind::DevEnum:
            if (unknown || guid_equal(*iid, kIidCreateDevEnum)) out = base;
            break;
        case Kind::Enum:
            if (unknown || guid_equal(*iid, kIidEnumMoniker)) out = base;
            break;
        case Kind::Moniker:
            if (unknown || guid_equal(*iid, kIidMoniker) || guid_equal(*iid, kIidPersistStream) ||
                guid_equal(*iid, kIidPersist)) {
                out = base;
            } else if (guid_equal(*iid, kIidPropertyBag)) {
                out = base + ptr;
            } else if (guid_equal(*iid, kIidParseDisplayName)) {
                out = base + 2 * ptr;
            }
            break;
        case Kind::None:
            (void)m.write_ptr(ppv, 0);
            return kE_UNEXPECTED;
        }
        if (out != 0) ++*refs_of(st, kind, base);
    }
    (void)m.write_ptr(ppv, out);
    return out != 0 ? kS_OK : kE_NOINTERFACE;
}

u32 add_ref(Marshaler& m, DevEnumState& st) {
    std::lock_guard lock(st.mutex);
    GuestAddr base = 0;
    const Kind kind = kind_of(st, m.arg_ptr(0), &base);
    if (kind == Kind::None) return 0;
    return ++*refs_of(st, kind, base);
}

u32 release(ComCoreManager& mgr, Marshaler& m, DevEnumState& st) {
    GuestAddr base = 0;
    u32 refs = 0;
    bool free_it = false;
    {
        std::lock_guard lock(st.mutex);
        const Kind kind = kind_of(st, m.arg_ptr(0), &base);
        if (kind == Kind::None) return 0;
        u32* count = refs_of(st, kind, base);
        refs = *count > 0 ? --*count : 0;
        if (refs == 0) {
            free_it = true;
            if (kind == Kind::DevEnum) st.devenums.erase(base);
            if (kind == Kind::Enum) st.enums.erase(base);
            if (kind == Kind::Moniker) {
                st.monikers.erase(base);
                std::erase_if(st.moniker_ifaces, [&](const auto& kv) { return kv.second == base; });
            }
        }
    }
    if (free_it) mgr.co_task_mem_free_guest(base);
    return refs;
}

// --- ICreateDevEnum ----------------------------------------------------------

GuestAddr new_enum(ComCoreManager& mgr, Marshaler& m, DevEnumState& st,
                   std::shared_ptr<const std::vector<DeviceEntry>> entries, usize position) {
    const GuestAddr object = new_block(mgr, m, st, {DevEnumInterface::IEnumMoniker});
    if (object == 0) return 0;
    std::lock_guard lock(st.mutex);
    st.enums[object] = EnumObject{1, std::move(entries), position};
    return object;
}

u32 create_class_enumerator(ComCoreManager& mgr, Marshaler& m, DevEnumState& st) {
    const GuestAddr clsid_ptr = m.arg_ptr(1);
    const GuestAddr out = m.arg_ptr(2);
    const u32 flags = static_cast<u32>(m.arg(3));
    if (out == 0) return kE_POINTER;
    const auto category = read_guid(m, clsid_ptr);
    if (!category) {
        // REFCLSID is dereferenced unchecked on Windows.
        (void)m.raise_access_violation(false, clsid_ptr);
        return kE_POINTER;
    }
    (void)m.write_ptr(out, 0);
    if ((flags & ~kCDEF_CLASS_DEFAULT) != 0) {
        unimplemented_once("ICreateDevEnum::CreateClassEnumerator: dwFlags 0x" +
                           [&] { char b[16]; std::snprintf(b, sizeof(b), "%X", flags); return std::string(b); }());
        return kE_NOTIMPL;
    }
    capsule::Registry* reg = mgr.registry();
    if (reg == nullptr) {
        unimplemented_once("ICreateDevEnum::CreateClassEnumerator: no registry attached");
        return kE_NOTIMPL;
    }
    std::vector<DeviceEntry> entries;
    if (guid_equal(*category, kAudioRendererCategory)) {
        auto listed = audio_renderers(mgr, *reg);
        if (!listed) return kE_OUTOFMEMORY;
        entries = std::move(*listed);
    } else if (guid_equal(*category, kVideoInputDeviceCategory) ||
               guid_equal(*category, kAudioInputDeviceCategory)) {
        unimplemented_once("ICreateDevEnum::CreateClassEnumerator: capture device categories "
                           "(no capture filters)");
        return kS_FALSE;
    } else {
        if (guid_equal(*category, kMidiRendererCategory)) {
            unimplemented_once("ICreateDevEnum::CreateClassEnumerator MidiRendererCategory: "
                               "midiOut device entries");
        } else if (guid_equal(*category, kVideoCompressorCategory)) {
            unimplemented_once("ICreateDevEnum::CreateClassEnumerator VideoCompressorCategory: "
                               "ICM codec and DMO entries");
        } else if (guid_equal(*category, kAudioCompressorCategory)) {
            unimplemented_once("ICreateDevEnum::CreateClassEnumerator AudioCompressorCategory: "
                               "ACM codec and DMO entries");
        }
        entries = registered_filters(*reg, *category);
    }
    if (entries.empty()) return kS_FALSE;
    const GuestAddr object = new_enum(
        mgr, m, st, std::make_shared<const std::vector<DeviceEntry>>(std::move(entries)), 0);
    if (object == 0) return kE_OUTOFMEMORY;
    (void)m.write_ptr(out, object);
    return kS_OK;
}

// --- IEnumMoniker ------------------------------------------------------------

GuestAddr new_moniker(ComCoreManager& mgr, Marshaler& m, DevEnumState& st,
                      const DeviceEntry& entry) {
    const GuestAddr block = new_block(mgr, m, st,
                                      {DevEnumInterface::IMoniker, DevEnumInterface::IPropertyBag,
                                       DevEnumInterface::IParseDisplayName});
    if (block == 0) return 0;
    const GuestAddr ptr = m.cpu_is_64bit() ? 8u : 4u;
    std::lock_guard lock(st.mutex);
    st.monikers[block] = MonikerObject{1, entry};
    for (GuestAddr i = 0; i < 3; ++i) st.moniker_ifaces[block + i * ptr] = block;
    return block;
}

u32 enum_method(ComCoreManager& mgr, Marshaler& m, DevEnumState& st, u32 slot) {
    const GuestAddr self = m.arg_ptr(0);
    std::shared_ptr<const std::vector<DeviceEntry>> entries;
    usize position = 0;
    {
        std::lock_guard lock(st.mutex);
        auto it = st.enums.find(self);
        if (it == st.enums.end()) return kE_UNEXPECTED;
        entries = it->second.entries;
        position = it->second.position;
    }
    const auto set_position = [&](usize p) {
        std::lock_guard lock(st.mutex);
        if (auto it = st.enums.find(self); it != st.enums.end()) it->second.position = p;
    };
    switch (slot) {
    case 3: {  // Next(ULONG celt, IMoniker** rgelt, ULONG* pceltFetched)
        const u32 celt = static_cast<u32>(m.arg(1));
        const GuestAddr rgelt = m.arg_ptr(2);
        const GuestAddr fetched = m.arg_ptr(3);
        if (celt == 0) return kE_INVALIDARG;
        if (rgelt == 0 || (celt > 1 && fetched == 0)) return kE_POINTER;
        const GuestAddr ptr = m.cpu_is_64bit() ? 8u : 4u;
        u32 n = 0;
        while (n < celt && position < entries->size()) {
            const GuestAddr moniker = new_moniker(mgr, m, st, (*entries)[position]);
            if (moniker == 0) break;
            (void)m.write_ptr(rgelt + n * ptr, moniker);
            ++n;
            ++position;
        }
        set_position(position);
        if (fetched != 0) (void)m.write_u32(fetched, n);
        return n == celt ? kS_OK : kS_FALSE;
    }
    case 4: {  // Skip(ULONG celt)
        const u64 celt = static_cast<u32>(m.arg(1));
        const usize remaining = entries->size() - position;
        set_position(position + static_cast<usize>(std::min<u64>(celt, remaining)));
        return celt <= remaining ? kS_OK : kS_FALSE;
    }
    case 5:  // Reset()
        set_position(0);
        return kS_OK;
    case 6: {  // Clone(IEnumMoniker**)
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return kE_POINTER;
        const GuestAddr clone = new_enum(mgr, m, st, entries, position);
        if (clone == 0) return kE_OUTOFMEMORY;
        (void)m.write_ptr(out, clone);
        return kS_OK;
    }
    default:
        return kE_NOTIMPL;
    }
}

// --- the property bag (the entry's registry key) ---------------------------

std::optional<DeviceEntry> moniker_entry(Marshaler& m, DevEnumState& st, GuestAddr* base_out) {
    std::lock_guard lock(st.mutex);
    auto it = st.moniker_ifaces.find(m.arg_ptr(0));
    if (it == st.moniker_ifaces.end()) return std::nullopt;
    if (base_out != nullptr) *base_out = it->second;
    return st.monikers[it->second].entry;
}

/// SAFEARRAY field offsets (oaidl.h): pvData after cDims/fFeatures/cbElements/
/// cLocks, then rgsabound[0].cElements.
GuestAddr safearray_data_offset(bool is64) { return is64 ? 16u : 12u; }
GuestAddr safearray_bound_offset(bool is64) { return is64 ? 24u : 16u; }

u32 bag_read(ComCoreManager& mgr, Marshaler& m, const DeviceEntry& entry) {
    const GuestAddr name_ptr = m.arg_ptr(1);
    const GuestAddr variant = m.arg_ptr(2);
    if (name_ptr == 0 || variant == 0) return kE_POINTER;
    const auto name = guest_text::read_u16z(m.memory(), name_ptr, kNameText);
    if (!name) return kE_POINTER;
    capsule::Registry* reg = mgr.registry();
    if (reg == nullptr) return kFileNotFound;
    auto key = reg->open_key(entry.root, entry.key_path, false);
    if (key.is_err()) return kFileNotFound;
    auto value = reg->query_value(key.value(), to_wide(*name));
    reg->close_key(key.value());
    if (value.is_err()) return kFileNotFound;
    const capsule::RegValue& v = value.value();
    u16 natural = 0;
    switch (v.type) {
    case capsule::RegType::Sz:
    case capsule::RegType::ExpandSz: natural = VT_BSTR; break;
    case capsule::RegType::Dword: natural = VT_I4; break;
    case capsule::RegType::Binary: natural = VT_ARRAY | VT_UI1; break;
    default:
        unimplemented_once("IPropertyBag::Read: registry value type " +
                           std::to_string(static_cast<int>(v.type)));
        return kE_NOTIMPL;
    }
    const u16 requested = m.read_u16(variant).value_or(VT_EMPTY);
    if (requested != VT_EMPTY && requested != natural) return kE_INVALIDARG;
    const bool is64 = m.cpu_is_64bit();
    if (natural == VT_BSTR) {
        const auto& text = std::get<std::wstring>(v.data);
        const GuestAddr bstr = mgr.allocate_bstr(m, to_u16(text));
        if (bstr == 0) return kE_OUTOFMEMORY;
        (void)m.write_u16(variant, VT_BSTR);
        (void)m.write_ptr(variant + 8, bstr);
    } else if (natural == VT_I4) {
        (void)m.write_u16(variant, VT_I4);
        (void)m.write_u32(variant + 8, std::get<u32>(v.data));
    } else {
        const auto& bytes = std::get<std::vector<u8>>(v.data);
        if (!mgr.guest_call()) {
            unimplemented_once("IPropertyBag::Read: REG_BINARY without oleaut32 SAFEARRAY calls");
            return kE_NOTIMPL;
        }
        const GuestAddr array = static_cast<GuestAddr>(mgr.call_oleaut32(
            m, "SafeArrayCreateVector", {VT_UI1, 0, static_cast<u64>(bytes.size())}));
        // A 32-bit caller's SAFEARRAY* comes back in EAX alone.
        const GuestAddr array_addr = is64 ? array : (array & 0xFFFFFFFFull);
        if (array_addr == 0) return kE_OUTOFMEMORY;
        const GuestAddr data =
            static_cast<GuestAddr>(m.read_ptr(array_addr + safearray_data_offset(is64)).value_or(0));
        if (data == 0 && !bytes.empty()) return kE_OUTOFMEMORY;
        if (!bytes.empty() &&
            m.memory().write_bytes(data, reinterpret_cast<const Byte*>(bytes.data()), bytes.size())
                .is_err()) {
            return kE_OUTOFMEMORY;
        }
        (void)m.write_u16(variant, VT_ARRAY | VT_UI1);
        (void)m.write_ptr(variant + 8, array_addr);
    }
    return kS_OK;
}

u32 bag_write(ComCoreManager& mgr, Marshaler& m, const DeviceEntry& entry) {
    const GuestAddr name_ptr = m.arg_ptr(1);
    const GuestAddr variant = m.arg_ptr(2);
    if (name_ptr == 0 || variant == 0) return kE_POINTER;
    const auto name = guest_text::read_u16z(m.memory(), name_ptr, kNameText);
    if (!name) return kE_POINTER;
    const bool is64 = m.cpu_is_64bit();
    const u16 vt = m.read_u16(variant).value_or(VT_EMPTY);
    capsule::RegValue value;
    if (vt == VT_BSTR) {
        const auto text = guest_text::read_u16z(m.memory(), static_cast<GuestAddr>(m.read_ptr(variant + 8).value_or(0)), kNameText);
        value = capsule::RegValue{capsule::RegType::Sz, {to_wide(text.value_or(u""))}};
    } else if (vt == VT_I4) {
        value = capsule::RegValue{capsule::RegType::Dword, {m.read_u32(variant + 8).value_or(0)}};
    } else if (vt == (VT_ARRAY | VT_UI1)) {
        const GuestAddr array = static_cast<GuestAddr>(m.read_ptr(variant + 8).value_or(0));
        if (array == 0) return kE_POINTER;
        const GuestAddr data =
            static_cast<GuestAddr>(m.read_ptr(array + safearray_data_offset(is64)).value_or(0));
        const u32 count = m.read_u32(array + safearray_bound_offset(is64)).value_or(0);
        std::vector<u8> bytes(count);
        if (count != 0 &&
            m.memory().read_bytes(data, reinterpret_cast<Byte*>(bytes.data()), count).is_err()) {
            return kE_POINTER;
        }
        value = capsule::RegValue{capsule::RegType::Binary, {std::move(bytes)}};
    } else {
        unimplemented_once("IPropertyBag::Write: VARIANT type " + std::to_string(vt));
        return kE_NOTIMPL;
    }
    capsule::Registry* reg = mgr.registry();
    if (reg == nullptr) return kE_UNEXPECTED;
    auto key = reg->open_key(entry.root, entry.key_path, true);
    if (key.is_err()) return kFileNotFound;
    const bool ok = reg->set_value(key.value(), to_wide(*name), value).is_ok();
    reg->close_key(key.value());
    return ok ? kS_OK : kE_UNEXPECTED;
}

// --- IMoniker -----------------------------------------------------------------

std::optional<Guid> entry_clsid(ComCoreManager& mgr, const DeviceEntry& entry) {
    capsule::Registry* reg = mgr.registry();
    if (reg == nullptr) return std::nullopt;
    auto key = reg->open_key(entry.root, entry.key_path, false);
    if (key.is_err()) return std::nullopt;
    auto value = reg->query_value(key.value(), L"CLSID");
    reg->close_key(key.value());
    if (value.is_err() || value.value().type != capsule::RegType::Sz) return std::nullopt;
    const auto& text = std::get<std::wstring>(value.value().data);
    unsigned d1 = 0, d2 = 0, d3 = 0, b[8] = {};
    const std::string s(text.begin(), text.end());
    if (std::sscanf(s.c_str(), "{%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x}", &d1, &d2, &d3, &b[0],
                    &b[1], &b[2], &b[3], &b[4], &b[5], &b[6], &b[7]) != 11) {
        return std::nullopt;
    }
    Guid g{d1, static_cast<u16>(d2), static_cast<u16>(d3), {}};
    for (int i = 0; i < 8; ++i) g.data4[i] = static_cast<u8>(b[i]);
    return g;
}

/// CoCreateInstance(clsid, NULL, CLSCTX_INPROC_SERVER, riid, ppv), then the
/// filter's IPersistPropertyBag::Load(bag) when it has one (devenum hands
/// each device's registry values to the filter it binds).
u32 bind_to_object(ComCoreManager& mgr, Marshaler& m, DevEnumState& st, const DeviceEntry& entry,
                   GuestAddr base) {
    const GuestAddr riid = m.arg_ptr(3);
    const GuestAddr ppv = m.arg_ptr(4);
    if (ppv == 0) return kE_POINTER;
    (void)m.write_ptr(ppv, 0);
    const auto iid = read_guid(m, riid);
    if (!iid) return kE_INVALIDARG;
    const auto clsid = entry_clsid(mgr, entry);
    if (!clsid) return kFileNotFound;
    u32 hr = kREGDB_E_CLASSNOTREG;
    if (mgr.guest_call()) {
        const GuestAddr clsid_mem = mgr.co_task_mem_alloc_guest(16);
        if (clsid_mem == 0) return kE_OUTOFMEMORY;
        (void)m.memory().write_bytes(clsid_mem, reinterpret_cast<const Byte*>(&*clsid), 16);
        hr = static_cast<u32>(mgr.call_guest_export(
            m, "ole32.dll", "CoCreateInstance",
            {clsid_mem, 0, kCLSCTX_INPROC_SERVER, riid, ppv}));
        mgr.co_task_mem_free_guest(clsid_mem);
    } else {
        bool claimed = false;
        hr = mgr.dshow_co_create_instance(m, *clsid, *iid, 0, ppv, claimed);
        if (!claimed) hr = kREGDB_E_CLASSNOTREG;
    }
    if ((hr & 0x80000000u) != 0) return hr;
    const GuestAddr object = static_cast<GuestAddr>(m.read_ptr(ppv).value_or(0));
    if (object == 0 || !mgr.guest_call()) return hr;
    // IPersistPropertyBag::Load(bag, NULL).
    const GuestAddr scratch = mgr.co_task_mem_alloc_guest(32);
    if (scratch == 0) return hr;
    (void)m.memory().write_bytes(scratch, reinterpret_cast<const Byte*>(&kIidPersistPropertyBag), 16);
    (void)m.write_ptr(scratch + 16, 0);
    const GuestAddr ptr = m.cpu_is_64bit() ? 8u : 4u;
    const GuestAddr vtbl = static_cast<GuestAddr>(m.read_ptr(object).value_or(0));
    const GuestAddr qi = vtbl == 0 ? 0 : static_cast<GuestAddr>(m.read_ptr(vtbl).value_or(0));
    u32 load_hr = kS_OK;
    if (qi != 0 && static_cast<u32>(mgr.call_guest_function(m, qi, {object, scratch, scratch + 16})) == kS_OK) {
        const GuestAddr persist = static_cast<GuestAddr>(m.read_ptr(scratch + 16).value_or(0));
        const GuestAddr pvtbl = persist == 0 ? 0 : static_cast<GuestAddr>(m.read_ptr(persist).value_or(0));
        const GuestAddr load = pvtbl == 0 ? 0
            : static_cast<GuestAddr>(m.read_ptr(pvtbl + kPersistPropertyBagLoadSlot * ptr).value_or(0));
        if (load != 0) {
            load_hr = static_cast<u32>(mgr.call_guest_function(m, load, {persist, base + ptr, 0}));
        }
        if (persist != 0) mgr.guest_iunknown_release(m, persist);
    }
    mgr.co_task_mem_free_guest(scratch);
    if ((load_hr & 0x80000000u) != 0) {
        mgr.guest_iunknown_release(m, object);
        (void)m.write_ptr(ppv, 0);
        return load_hr;
    }
    (void)st;
    return hr;
}

u32 moniker_method(ComCoreManager& mgr, Marshaler& m, DevEnumState& st, u32 slot) {
    GuestAddr base = 0;
    const auto entry = moniker_entry(m, st, &base);
    if (!entry) return kE_UNEXPECTED;
    const GuestAddr ptr = m.cpu_is_64bit() ? 8u : 4u;
    switch (slot) {
    case 3: {  // IPersist::GetClassID(CLSID*)
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return kE_POINTER;
        (void)m.memory().write_bytes(out, reinterpret_cast<const Byte*>(&kClsidDeviceMoniker), 16);
        return kS_OK;
    }
    case 4:  // IPersistStream::IsDirty
        return kS_FALSE;
    case 8:  // BindToObject(IBindCtx*, IMoniker*, REFIID, void**)
        return bind_to_object(mgr, m, st, *entry, base);
    case 9: {  // BindToStorage(IBindCtx*, IMoniker*, REFIID, void**)
        const GuestAddr ppv = m.arg_ptr(4);
        if (ppv == 0) return kE_POINTER;
        const auto iid = read_guid(m, m.arg_ptr(3));
        if (!iid || !guid_equal(*iid, kIidPropertyBag)) {
            (void)m.write_ptr(ppv, 0);
            return iid ? kE_NOINTERFACE : kE_INVALIDARG;
        }
        {
            std::lock_guard lock(st.mutex);
            ++st.monikers[base].refs;
        }
        (void)m.write_ptr(ppv, base + ptr);
        return kS_OK;
    }
    case 13: {  // IsEqual(IMoniker*)
        const GuestAddr other = m.arg_ptr(1);
        std::lock_guard lock(st.mutex);
        auto it = st.moniker_ifaces.find(other);
        if (it == st.moniker_ifaces.end()) return kS_FALSE;
        const auto& o = st.monikers[it->second].entry;
        return o.root == entry->root && o.key_path == entry->key_path ? kS_OK : kS_FALSE;
    }
    case 14: {  // Hash(DWORD*)
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return kE_POINTER;
        (void)m.write_u32(out, 0);
        return kS_OK;
    }
    case 20: {  // GetDisplayName(IBindCtx*, IMoniker*, LPOLESTR*)
        const GuestAddr out = m.arg_ptr(3);
        if (out == 0) return kE_POINTER;
        const GuestAddr text = co_task_wide(mgr, m, entry->display_name);
        if (text == 0) return kE_OUTOFMEMORY;
        (void)m.write_ptr(out, text);
        return kS_OK;
    }
    case 22: {  // IsSystemMoniker(DWORD*)
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return kE_POINTER;
        (void)m.write_u32(out, kMKSYS_NONE);
        return kS_FALSE;
    }
    default: {
        for (const auto& row : kMethods) {
            if (row.iface == DevEnumInterface::IMoniker && row.slot == slot) {
                unimplemented_once(std::string(row.export_name.substr(7)));
            }
        }
        return kE_NOTIMPL;
    }
    }
}

} // namespace

bool devenum_is_system_device_enum_clsid(const Guid& clsid) {
    return guid_equal(clsid, kClsidSystemDeviceEnum);
}

u32 devenum_co_create_instance(ComCoreManager& mgr, Marshaler& m, const Guid& clsid,
                               const Guid& iid, GuestAddr outer, GuestAddr ppv, bool& claimed) {
    claimed = devenum_is_system_device_enum_clsid(clsid);
    if (!claimed) return kE_UNEXPECTED;
    if (outer != 0) return kCLASS_E_NOAGGREGATION;
    if (!guid_equal(iid, IID_IUNKNOWN) && !guid_equal(iid, kIidCreateDevEnum)) {
        return kE_NOINTERFACE;
    }
    DevEnumState& st = state_of(mgr);
    const GuestAddr object = new_block(mgr, m, st, {DevEnumInterface::ICreateDevEnum});
    if (object == 0) return kE_OUTOFMEMORY;
    {
        std::lock_guard lock(st.mutex);
        st.devenums[object] = DevEnumObject{};
    }
    if (m.write_ptr(ppv, object).is_err()) {
        std::lock_guard lock(st.mutex);
        st.devenums.erase(object);
        mgr.co_task_mem_free_guest(object);
        return kE_INVALIDARG;
    }
    return kS_OK;
}

u32 devenum_method(ComCoreManager& mgr, Marshaler& m, DevEnumInterface iface, u32 slot) {
    DevEnumState& st = state_of(mgr);
    switch (slot) {
    case 0: return query_interface(m, st);
    case 1: return add_ref(m, st);
    case 2: return release(mgr, m, st);
    default: break;
    }
    switch (iface) {
    case DevEnumInterface::ICreateDevEnum:
        return slot == 3 ? create_class_enumerator(mgr, m, st) : kE_NOTIMPL;
    case DevEnumInterface::IEnumMoniker:
        return enum_method(mgr, m, st, slot);
    case DevEnumInterface::IMoniker:
        return moniker_method(mgr, m, st, slot);
    case DevEnumInterface::IPropertyBag: {
        const auto entry = moniker_entry(m, st, nullptr);
        if (!entry) return kE_UNEXPECTED;
        if (slot == 3) return bag_read(mgr, m, *entry);
        if (slot == 4) return bag_write(mgr, m, *entry);
        return kE_NOTIMPL;
    }
    case DevEnumInterface::IParseDisplayName: {
        if (slot != 3) return kE_NOTIMPL;
        // ParseDisplayName(pbc, pszDisplayName, pchEaten, ppmkOut)
        const GuestAddr name = m.arg_ptr(2);
        const GuestAddr eaten_ptr = m.arg_ptr(3);
        const GuestAddr out = m.arg_ptr(4);
        if (name == 0 || eaten_ptr == 0 || out == 0) return 0x80070057u;  // E_INVALIDARG
        auto text = guest_text::read_u16z(m.memory(), name, kNameText);
        if (!text) return 0x80004003u;  // E_POINTER
        u32 eaten = 0;
        GuestAddr moniker = 0;
        const u32 hr = devenum_parse_display_name(mgr, m, *text, eaten, moniker);
        (void)m.write_u32(eaten_ptr, eaten);
        (void)m.write_ptr(out, moniker);
        return hr;
    }
    }
    return kE_NOTIMPL;
}

u32 devenum_parse_display_name(ComCoreManager& mgr, Marshaler& m, std::u16string_view text, u32& eaten,
                               GuestAddr& moniker) {
    constexpr u32 kMkESyntax = 0x800401E4u;
    eaten = 0;
    moniker = 0;
    std::u16string_view rest = text;
    if (!rest.empty() && rest.front() == u'@') rest.remove_prefix(1);
    const auto starts = [](std::u16string_view s, std::u16string_view p) {
        if (s.size() < p.size()) return false;
        for (usize i = 0; i < p.size(); ++i) {
            char16_t c = s[i];
            if (c >= u'A' && c <= u'Z') c = static_cast<char16_t>(c + 32);
            if (c != p[i]) return false;
        }
        return true;
    };
    if (!starts(rest, u"device:")) return kMkESyntax;
    rest.remove_prefix(7);
    const bool software = starts(rest, u"sw:");
    const bool class_manager = starts(rest, u"cm:");
    if (!software && !class_manager) {
        if (starts(rest, u"dmo:") || starts(rest, u"pnp:"))
            unimplemented_once("MkParseDisplayName: \"@device:dmo:\" and \"@device:pnp:\" device monikers");
        return kMkESyntax;
    }
    rest.remove_prefix(3);
    // "{category}\<instance>"
    if (rest.size() < 40 || rest[0] != u'{' || rest[37] != u'}' || rest[38] != u'\\') return kMkESyntax;
    Guid category{};
    if (!parse_guid_string(std::string(rest.begin(), rest.begin() + 38), category)) return kMkESyntax;
    const std::u16string_view instance = rest.substr(39);
    if (instance.empty()) return kMkESyntax;
    const std::wstring cat = guid_registry_text(category);
    DeviceEntry entry;
    if (software) {
        entry.root = capsule::HKEY_CLASSES_ROOT;
        entry.key_path = L"CLSID\\" + cat + L"\\Instance\\" + to_wide(instance);
    } else {
        entry.root = capsule::HKEY_CURRENT_USER;
        entry.key_path = L"Software\\Microsoft\\ActiveMovie\\devenum\\" + cat + L"\\" + to_wide(instance);
    }
    entry.display_name = std::u16string(text);
    DevEnumState& st = state_of(mgr);
    moniker = new_moniker(mgr, m, st, entry);
    if (moniker == 0) return kE_OUTOFMEMORY;
    eaten = static_cast<u32>(text.size());
    return kS_OK;
}

u32 devenum_add_ref(ComCoreManager& mgr, GuestAddr iface) {
    DevEnumState& st = state_of(mgr);
    std::lock_guard lock(st.mutex);
    GuestAddr base = 0;
    const Kind kind = kind_of(st, iface, &base);
    if (kind == Kind::None) return 0;
    return ++*refs_of(st, kind, base);
}

u32 devenum_release(ComCoreManager& mgr, GuestAddr iface) {
    DevEnumState& st = state_of(mgr);
    GuestAddr base = 0;
    u32 refs = 0;
    {
        std::lock_guard lock(st.mutex);
        const Kind kind = kind_of(st, iface, &base);
        if (kind == Kind::None) return 0;
        u32* count = refs_of(st, kind, base);
        refs = *count > 0 ? --*count : 0;
        if (refs != 0) return refs;
        if (kind == Kind::DevEnum) st.devenums.erase(base);
        if (kind == Kind::Enum) st.enums.erase(base);
        if (kind == Kind::Moniker) {
            st.monikers.erase(base);
            std::erase_if(st.moniker_ifaces, [&](const auto& kv) { return kv.second == base; });
        }
    }
    mgr.co_task_mem_free_guest(base);
    return 0;
}

bool devenum_moniker_registry_key(ComCoreManager& mgr, GuestAddr iface, capsule::RegHandle& root,
                                  std::wstring& key_path) {
    DevEnumState& st = state_of(mgr);
    std::lock_guard lock(st.mutex);
    auto it = st.moniker_ifaces.find(iface);
    if (it == st.moniker_ifaces.end()) return false;
    const DeviceEntry& entry = st.monikers[it->second].entry;
    root = entry.root;
    key_path = entry.key_path;
    return true;
}

void append_devenum_thunks(DllExports& exports, ComCoreManager& mgr) {
    for (const auto& row : kMethods) {
        exports.entries.push_back(ExportEntry{
            std::string(row.export_name), 0,
            [&mgr, iface = row.iface, slot = row.slot](Marshaler& m) {
                m.set_return(devenum_method(mgr, m, iface, slot));
            },
            static_cast<u16>(row.stdcall_bytes)});
    }
}

} // namespace vitreo::winapi::ole32
