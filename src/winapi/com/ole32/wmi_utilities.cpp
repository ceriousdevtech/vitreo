// SPDX-License-Identifier: LGPL-2.1-only
/// @file wmi_utilities.cpp
/// @brief WbemDefPath, WbemStatusCodeText, WbemContext, WbemClassObject,
///        WbemObjectTextSrc and the DllGetClassObject of the WMI client DLLs
///        (see wmi_utilities.hpp).
///
/// Measured on Windows 11, x64 and x86 identically
/// (tests/oracle_data/wmi_path_probe{,.x86}.expected):
///   * Each class object is an IClassFactory (IUnknown, IClassFactory only);
///     CreateInstance with an outer unknown is CLASS_E_NOAGGREGATION, an
///     interface the object lacks E_NOINTERFACE; DllGetClassObject for any
///     interface other than IUnknown / IClassFactory is E_NOINTERFACE.
///   * WbemDefPath answers IUnknown, IWbemPath and IMarshal; WbemContext
///     IUnknown, IWbemContext and IMarshal (both are free-threaded: the
///     IMarshal is the free-threaded marshaler's); WbemStatusCodeText and
///     WbemObjectTextSrc only their own interface.
///   * String outputs use the size protocol of every wmiutils getter: a NULL
///     length is WBEM_E_INVALID_PARAMETER, a NULL buffer reports the length
///     (characters with the terminator), a short buffer is
///     WBEM_E_BUFFER_TOO_SMALL with the needed length.
///   * IWbemContext: names are case-insensitive (the first spelling is
///     kept), kept in insertion order, "" is a name; GetValue of a missing
///     name is WBEM_E_NOT_FOUND with the VARIANT untouched; DeleteValue of a
///     missing name is WBEM_S_FALSE; Next outside BeginEnumeration /
///     EndEnumeration is WBEM_E_UNEXPECTED, past the end WBEM_S_NO_MORE_DATA;
///     Next with a NULL value pointer hands out the name and fails.
///   * IWbemStatusCodeText: the locale must be 0, the flags 0 (the text ends
///     with CRLF) or WBEMSTATUS_FORMAT_NO_NEWLINE (a space); a code with no
///     text is WBEM_E_FAILED. Facility names by facility code, "WMI" for a
///     code of wmiutils' own message table.
///   * IWbemObjectTextSrc::GetText: flags 0, formats WMI_OBJ_TEXT_CIM_DTD_2_0
///     and WMI_OBJ_TEXT_WMI_DTD_2_0 (identical CIM-XML), any other format
///     WBEM_E_NOT_FOUND; CreateFromText is WBEM_E_METHOD_NOT_IMPLEMENTED.

#include "winapi/com/ole32/wmi_utilities.hpp"

#include "winapi/com/ole32/ole_guid_internal.hpp"
#include "winapi/com/ole32/wmi_model.hpp"
#include "winapi/com/ole32/wmi_path.hpp"
#include "winapi/com/ole32/wmi_provider.hpp"
#include "winapi/core/guest_text.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>

namespace vitreo::winapi::inline ole32 {

namespace {

namespace wp = wmi_path;

constexpr u32 kS_OK = 0, kS_FALSE = 1;
constexpr u32 kE_NOINTERFACE = 0x80004002u, kE_POINTER = 0x80004003u,
              kE_OUTOFMEMORY = 0x8007000Eu;
constexpr u32 kCLASS_E_NOAGGREGATION = 0x80040110u, kCLASS_E_CLASSNOTAVAILABLE = 0x80040111u;
constexpr u32 kWBEM_S_NO_MORE_DATA = 0x00040005u, kWBEM_E_FAILED = 0x80041001u,
              kWBEM_E_NOT_FOUND = 0x80041002u, kWBEM_E_OUT_OF_MEMORY = 0x80041006u,
              kWBEM_E_INVALID_PARAMETER = 0x80041008u, kWBEM_E_NOT_SUPPORTED = 0x8004100Cu,
              kWBEM_E_UNEXPECTED = 0x8004101Du, kWBEM_E_BUFFER_TOO_SMALL = 0x8004103Cu,
              kWBEM_E_METHOD_NOT_IMPLEMENTED = 0x80041055u;
constexpr u16 VT_BSTR = 8, VT_I2 = 2, VT_I4 = 3, VT_BOOL = 11, VT_UI1 = 17;

constexpr Guid kClsidWbemLocator{0x4590F811u, 0x1D3Au, 0x11D0u, {0x89, 0x1F, 0x00, 0xAA, 0x00, 0x4B, 0x2E, 0x24}};
constexpr Guid kClsidWbemDefPath{0xCF4CC405u, 0xE2C5u, 0x4DDDu, {0xB3, 0xCE, 0x5E, 0x75, 0x82, 0xD8, 0xC9, 0xFA}};
constexpr Guid kClsidWbemContext{0x674B6698u, 0xEE92u, 0x11D0u, {0xAD, 0x71, 0x00, 0xC0, 0x4F, 0xD8, 0xFD, 0xFF}};
constexpr Guid kClsidWbemStatusCodeText{0xEB87E1BDu, 0x3233u, 0x11D2u, {0xAE, 0xC9, 0x00, 0xC0, 0x4F, 0xB6, 0x88, 0x20}};
constexpr Guid kClsidWbemClassObject{0x9A653086u, 0x174Fu, 0x11D2u, {0xB5, 0xF9, 0x00, 0x10, 0x4B, 0x70, 0x3E, 0xFD}};
constexpr Guid kClsidWbemObjectTextSrc{0x8D1C559Du, 0x84F0u, 0x4BB3u, {0xA7, 0xD5, 0x56, 0xA7, 0x43, 0x5A, 0x9B, 0xA6}};
constexpr Guid kIidClassFactory{0x00000001u, 0x0000u, 0x0000u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidMarshal{0x00000003u, 0x0000u, 0x0000u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidWbemPath{0x3BC15AF2u, 0x736Cu, 0x477Eu, {0x9E, 0x51, 0x23, 0x8A, 0xF8, 0x66, 0x7D, 0xCC}};
constexpr Guid kIidWbemPathKeyList{0x9AE62877u, 0x7544u, 0x4BB0u, {0xAA, 0x26, 0xA1, 0x38, 0x24, 0x65, 0x9E, 0xD6}};
constexpr Guid kIidWbemContext{0x44ACA674u, 0xE8FCu, 0x11D0u, {0xA0, 0x7C, 0x00, 0xC0, 0x4F, 0xB6, 0x88, 0x20}};
constexpr Guid kIidWbemStatusCodeText{0xEB87E1BCu, 0x3233u, 0x11D2u, {0xAE, 0xC9, 0x00, 0xC0, 0x4F, 0xB6, 0x88, 0x20}};
constexpr Guid kIidWbemObjectTextSrc{0xBFBF883Au, 0xCAD7u, 0x11D3u, {0xA1, 0x1B, 0x00, 0x10, 0x5A, 0x1F, 0x51, 0x5A}};

enum class Kind : u8 { Factory, Path, KeyList, Context, StatusCodeText, ObjectTextSrc, Count };

struct MethodRow {
    Kind kind;
    std::string_view export_name;
    u32 slot;
    u32 args;  ///< including this
};

#define ROW(kind, iface, method, slot, args) \
    {Kind::kind, "Vitreo_WmiUtil_" #iface "_" #method, slot, args}
constexpr MethodRow kMethods[] = {
    ROW(Factory, ClassFactory, QueryInterface, 0, 3),
    ROW(Factory, ClassFactory, AddRef, 1, 1),
    ROW(Factory, ClassFactory, Release, 2, 1),
    ROW(Factory, ClassFactory, CreateInstance, 3, 4),
    ROW(Factory, ClassFactory, LockServer, 4, 2),
    ROW(Path, WbemPath, QueryInterface, 0, 3),
    ROW(Path, WbemPath, AddRef, 1, 1),
    ROW(Path, WbemPath, Release, 2, 1),
    ROW(Path, WbemPath, SetText, 3, 3),
    ROW(Path, WbemPath, GetText, 4, 4),
    ROW(Path, WbemPath, GetInfo, 5, 3),
    ROW(Path, WbemPath, SetServer, 6, 2),
    ROW(Path, WbemPath, GetServer, 7, 3),
    ROW(Path, WbemPath, GetNamespaceCount, 8, 2),
    ROW(Path, WbemPath, SetNamespaceAt, 9, 3),
    ROW(Path, WbemPath, GetNamespaceAt, 10, 4),
    ROW(Path, WbemPath, RemoveNamespaceAt, 11, 2),
    ROW(Path, WbemPath, RemoveAllNamespaces, 12, 1),
    ROW(Path, WbemPath, GetScopeCount, 13, 2),
    ROW(Path, WbemPath, SetScope, 14, 3),
    ROW(Path, WbemPath, SetScopeFromText, 15, 3),
    ROW(Path, WbemPath, GetScope, 16, 5),
    ROW(Path, WbemPath, GetScopeAsText, 17, 4),
    ROW(Path, WbemPath, RemoveScope, 18, 2),
    ROW(Path, WbemPath, RemoveAllScopes, 19, 1),
    ROW(Path, WbemPath, SetClassName, 20, 2),
    ROW(Path, WbemPath, GetClassName, 21, 3),
    ROW(Path, WbemPath, GetKeyList, 22, 2),
    ROW(Path, WbemPath, CreateClassPart, 23, 3),
    ROW(Path, WbemPath, DeleteClassPart, 24, 2),
    ROW(Path, WbemPath, IsRelative, 25, 3),
    ROW(Path, WbemPath, IsRelativeOrChild, 26, 4),
    ROW(Path, WbemPath, IsLocal, 27, 2),
    ROW(Path, WbemPath, IsSameClassName, 28, 2),
    ROW(KeyList, WbemPathKeyList, QueryInterface, 0, 3),
    ROW(KeyList, WbemPathKeyList, AddRef, 1, 1),
    ROW(KeyList, WbemPathKeyList, Release, 2, 1),
    ROW(KeyList, WbemPathKeyList, GetCount, 3, 2),
    ROW(KeyList, WbemPathKeyList, SetKey, 4, 5),
    ROW(KeyList, WbemPathKeyList, SetKey2, 5, 5),
    ROW(KeyList, WbemPathKeyList, GetKey, 6, 8),
    ROW(KeyList, WbemPathKeyList, GetKey2, 7, 7),
    ROW(KeyList, WbemPathKeyList, RemoveKey, 8, 3),
    ROW(KeyList, WbemPathKeyList, RemoveAllKeys, 9, 2),
    ROW(KeyList, WbemPathKeyList, MakeSingleton, 10, 2),
    ROW(KeyList, WbemPathKeyList, GetInfo, 11, 3),
    ROW(KeyList, WbemPathKeyList, GetText, 12, 4),
    ROW(Context, WbemContext, QueryInterface, 0, 3),
    ROW(Context, WbemContext, AddRef, 1, 1),
    ROW(Context, WbemContext, Release, 2, 1),
    ROW(Context, WbemContext, Clone, 3, 2),
    ROW(Context, WbemContext, GetNames, 4, 3),
    ROW(Context, WbemContext, BeginEnumeration, 5, 2),
    ROW(Context, WbemContext, Next, 6, 4),
    ROW(Context, WbemContext, EndEnumeration, 7, 1),
    ROW(Context, WbemContext, SetValue, 8, 4),
    ROW(Context, WbemContext, GetValue, 9, 4),
    ROW(Context, WbemContext, DeleteValue, 10, 3),
    ROW(Context, WbemContext, DeleteAll, 11, 1),
    ROW(StatusCodeText, WbemStatusCodeText, QueryInterface, 0, 3),
    ROW(StatusCodeText, WbemStatusCodeText, AddRef, 1, 1),
    ROW(StatusCodeText, WbemStatusCodeText, Release, 2, 1),
    ROW(StatusCodeText, WbemStatusCodeText, GetErrorCodeText, 3, 5),
    ROW(StatusCodeText, WbemStatusCodeText, GetFacilityCodeText, 4, 5),
    ROW(ObjectTextSrc, WbemObjectTextSrc, QueryInterface, 0, 3),
    ROW(ObjectTextSrc, WbemObjectTextSrc, AddRef, 1, 1),
    ROW(ObjectTextSrc, WbemObjectTextSrc, Release, 2, 1),
    ROW(ObjectTextSrc, WbemObjectTextSrc, GetText, 3, 6),
    ROW(ObjectTextSrc, WbemObjectTextSrc, CreateFromText, 4, 6),
};
#undef ROW

struct ContextData {
    std::vector<std::pair<std::u16string, GuestAddr>> items;  ///< name, guest VARIANT
    bool enumerating = false;
    usize pos = 0;
};

struct Obj {
    Kind kind = Kind::Factory;
    u32 refs = 1;
    Guid clsid{};                            ///< factory
    std::shared_ptr<wp::Path> path;          ///< path
    std::shared_ptr<wp::Scope> scope;        ///< key list
    std::shared_ptr<ContextData> context;    ///< context
    GuestAddr ftm_inner = 0;                 ///< free-threaded marshaler aggregated by this object
};

struct State {
    std::recursive_mutex mutex;
    GuestAddr vtables[static_cast<usize>(Kind::Count)][2] = {};
    std::unordered_map<GuestAddr, Obj> objects;
};

State& state_of(ComCoreManager& mgr) {
    static std::mutex slots_mutex;
    static std::unordered_map<ComCoreManager*, std::unique_ptr<State>> slots;
    std::lock_guard lock(slots_mutex);
    auto& slot = slots[&mgr];
    if (!slot) slot = std::make_unique<State>();
    return *slot;
}

GuestAddr vtable_for(ComCoreManager& mgr, Marshaler& m, State& st, Kind kind) {
    const usize k = static_cast<usize>(kind);
    const usize b = m.cpu_is_64bit() ? 1 : 0;
    std::lock_guard lock(st.mutex);
    if (st.vtables[k][b] != 0) return st.vtables[k][b];
    std::vector<std::string_view> names;
    for (const auto& row : kMethods) {
        if (row.kind == kind) names.push_back(row.export_name);
    }
    const GuestAddr holder = mgr.allocate_builtin_object(m, names);
    if (holder == 0) return 0;
    st.vtables[k][b] = static_cast<GuestAddr>(m.read_ptr(holder).value_or(0));
    return st.vtables[k][b];
}

GuestAddr new_object(ComCoreManager& mgr, Marshaler& m, State& st, Obj obj) {
    const GuestAddr vtable = vtable_for(mgr, m, st, obj.kind);
    if (vtable == 0) return 0;
    const GuestAddr object = mgr.co_task_mem_alloc_guest(m.cpu_is_64bit() ? 8u : 4u);
    if (object == 0) return 0;
    if (m.write_ptr(object, vtable).is_err()) {
        mgr.co_task_mem_free_guest(object);
        return 0;
    }
    std::lock_guard lock(st.mutex);
    st.objects[object] = std::move(obj);
    return object;
}

void destroy(ComCoreManager& mgr, Marshaler& m, State& st, GuestAddr self);

/// Hand out a new object through @p out (refs 1); E_OUTOFMEMORY when it
/// cannot be built.
u32 hand_out(ComCoreManager& mgr, Marshaler& m, State& st, Obj obj, GuestAddr out) {
    const GuestAddr object = new_object(mgr, m, st, std::move(obj));
    if (object == 0) return kWBEM_E_OUT_OF_MEMORY;
    if (m.write_ptr(out, object).is_err()) {
        destroy(mgr, m, st, object);
        return kWBEM_E_INVALID_PARAMETER;
    }
    return kS_OK;
}

constexpr guest_text::U16zLimits kText{65536, guest_text::OnFault::Fail, guest_text::OnCap::Truncate};

std::optional<std::u16string> read_text(Marshaler& m, GuestAddr at) {
    if (at == 0) return std::nullopt;
    return guest_text::read_u16z(m.memory(), at, kText);
}

std::optional<Guid> read_guid(Marshaler& m, GuestAddr at) {
    if (at == 0) return std::nullopt;
    auto g = m.read_struct<Guid>(at);
    if (g.is_err()) return std::nullopt;
    return g.value();
}

bool write_chars(Marshaler& m, GuestAddr at, std::u16string_view text) {
    for (usize i = 0; i < text.size(); ++i) {
        if (m.write_u16(at + i * 2, text[i]).is_err()) return false;
    }
    return m.write_u16(at + text.size() * 2, 0).is_ok();
}

/// The wmiutils size protocol for a string [out] (length in characters,
/// terminator included).
u32 put_text(Marshaler& m, GuestAddr len_ptr, GuestAddr buf, std::u16string_view text) {
    if (len_ptr == 0) return kWBEM_E_INVALID_PARAMETER;
    const u32 needed = static_cast<u32>(text.size() + 1);
    if (buf != 0) {
        const u32 cap = m.read_u32(len_ptr).value_or(0);
        if (cap < needed) {
            (void)m.write_u32(len_ptr, needed);
            return kWBEM_E_BUFFER_TOO_SMALL;
        }
        if (!write_chars(m, buf, text)) return kWBEM_E_INVALID_PARAMETER;
    }
    (void)m.write_u32(len_ptr, needed);
    return kS_OK;
}

u32 variant_size(Marshaler& m) { return m.cpu_is_64bit() ? 24u : 16u; }

void variant_init(Marshaler& m, GuestAddr at) {
    const u8 zeros[24] = {};
    (void)m.memory().write_bytes(at, reinterpret_cast<const Byte*>(zeros), variant_size(m));
}

/// A guest copy of the VARIANT at @p src (VariantCopy), or 0 with @p hr.
GuestAddr copy_variant(ComCoreManager& mgr, Marshaler& m, GuestAddr src, u32& hr) {
    const GuestAddr dst = mgr.co_task_mem_alloc_guest(variant_size(m));
    if (dst == 0) {
        hr = kWBEM_E_OUT_OF_MEMORY;
        return 0;
    }
    variant_init(m, dst);
    hr = static_cast<u32>(mgr.call_oleaut32(m, "VariantCopy", {dst, src}));
    if (hr != kS_OK) {
        mgr.co_task_mem_free_guest(dst);
        return 0;
    }
    return dst;
}

void free_variant(ComCoreManager& mgr, Marshaler& m, GuestAddr v) {
    if (v == 0) return;
    (void)mgr.call_oleaut32(m, "VariantClear", {v});
    mgr.co_task_mem_free_guest(v);
}

GuestAddr bstr_array(ComCoreManager& mgr, Marshaler& m, const std::vector<std::u16string>& items) {
    const GuestAddr psa = static_cast<GuestAddr>(
        mgr.call_oleaut32(m, "SafeArrayCreateVector", {VT_BSTR, 0, items.size()}));
    if (psa == 0) return 0;
    if (items.empty()) return psa;
    const GuestAddr slot = mgr.co_task_mem_alloc_guest(8);
    if (slot == 0) return psa;
    (void)m.write_u64(slot, 0);
    const u32 hr = static_cast<u32>(mgr.call_oleaut32(m, "SafeArrayAccessData", {psa, slot}));
    const GuestAddr data = static_cast<GuestAddr>(m.read_ptr(slot).value_or(0));
    mgr.co_task_mem_free_guest(slot);
    if (hr != kS_OK || data == 0) return psa;
    const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;
    for (usize i = 0; i < items.size(); ++i) (void)m.write_ptr(data + i * ptr, mgr.allocate_bstr(m, items[i]));
    (void)mgr.call_oleaut32(m, "SafeArrayUnaccessData", {psa});
    return psa;
}

bool same_name(std::u16string_view a, std::u16string_view b) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i) {
        const auto f = [](char16_t c) { return c >= u'A' && c <= u'Z' ? char16_t(c + 32) : c; };
        if (f(a[i]) != f(b[i])) return false;
    }
    return true;
}

void unimplemented_once(const std::string& what) {
    static std::mutex mutex;
    static std::set<std::string> seen;
    std::lock_guard lock(mutex);
    if (seen.insert(what).second) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED %s\n", what.c_str());
}

// --- lifetime and interfaces ------------------------------------------------------

void destroy(ComCoreManager& mgr, Marshaler& m, State& st, GuestAddr self) {
    Obj obj;
    {
        std::lock_guard lock(st.mutex);
        auto it = st.objects.find(self);
        if (it == st.objects.end()) return;
        obj = std::move(it->second);
        st.objects.erase(it);
    }
    if (obj.ftm_inner != 0) mgr.guest_iunknown_release(m, obj.ftm_inner);
    if (obj.context) {
        for (auto& [name, v] : obj.context->items) free_variant(mgr, m, v);
    }
    mgr.co_task_mem_free_guest(self);
}

u32 add_ref(State& st, GuestAddr self) {
    std::lock_guard lock(st.mutex);
    auto it = st.objects.find(self);
    if (it == st.objects.end()) return 0;
    return ++it->second.refs;
}

u32 release(ComCoreManager& mgr, Marshaler& m, State& st, GuestAddr self) {
    u32 left = 0;
    {
        std::lock_guard lock(st.mutex);
        auto it = st.objects.find(self);
        if (it == st.objects.end()) return 0;
        left = --it->second.refs;
    }
    if (left == 0) destroy(mgr, m, st, self);
    return left;
}

bool interface_of(Kind kind, const Guid& iid) {
    if (guid_equal(iid, IID_IUNKNOWN)) return true;
    switch (kind) {
    case Kind::Factory: return guid_equal(iid, kIidClassFactory);
    case Kind::Path: return guid_equal(iid, kIidWbemPath);
    case Kind::KeyList: return guid_equal(iid, kIidWbemPathKeyList);
    case Kind::Context: return guid_equal(iid, kIidWbemContext);
    case Kind::StatusCodeText: return guid_equal(iid, kIidWbemStatusCodeText);
    case Kind::ObjectTextSrc: return guid_equal(iid, kIidWbemObjectTextSrc);
    default: return false;
    }
}

u32 query_interface(ComCoreManager& mgr, Marshaler& m, State& st) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr riid = m.arg_ptr(1);
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) return kE_POINTER;
    (void)m.write_ptr(out, 0);
    const auto iid = read_guid(m, riid);
    if (!iid) return kE_POINTER;
    Kind kind;
    GuestAddr inner = 0;
    {
        std::lock_guard lock(st.mutex);
        auto it = st.objects.find(self);
        if (it == st.objects.end()) return kE_NOINTERFACE;
        kind = it->second.kind;
        inner = it->second.ftm_inner;
    }
    if (interface_of(kind, *iid)) {
        (void)add_ref(st, self);
        (void)m.write_ptr(out, self);
        return kS_OK;
    }
    if ((kind == Kind::Path || kind == Kind::Context) && guid_equal(*iid, kIidMarshal)) {
        // Free-threaded: IMarshal is the free-threaded marshaler this object
        // aggregates (Learn CoCreateFreeThreadedMarshaler).
        if (inner == 0) {
            inner = mgr.ftm_create_inner(m, self);
            if (inner == 0) return kE_NOINTERFACE;
            std::lock_guard lock(st.mutex);
            auto it = st.objects.find(self);
            if (it == st.objects.end()) return kE_NOINTERFACE;
            if (it->second.ftm_inner == 0) it->second.ftm_inner = inner;
            else {
                mgr.guest_iunknown_release(m, inner);
                inner = it->second.ftm_inner;
            }
        }
        const u64 args[3] = {inner, riid, out};
        return mgr.call_guest_slot(m, inner, 0, args, 3);
    }
    return kE_NOINTERFACE;
}

// --- class factories --------------------------------------------------------------

bool class_served_by(WmiServerDll dll, const Guid& clsid) {
    switch (dll) {
    case WmiServerDll::Wbemprox: return guid_equal(clsid, kClsidWbemLocator);
    case WmiServerDll::Wmiutils:
        return guid_equal(clsid, kClsidWbemDefPath) || guid_equal(clsid, kClsidWbemStatusCodeText);
    case WmiServerDll::Fastprox:
        return guid_equal(clsid, kClsidWbemContext) || guid_equal(clsid, kClsidWbemClassObject) ||
               guid_equal(clsid, kClsidWbemObjectTextSrc);
    }
    return false;
}

/// Create an instance of @p clsid for @p iid (no aggregation).
u32 create_instance(ComCoreManager& mgr, Marshaler& m, State& st, const Guid& clsid, GuestAddr riid,
                    GuestAddr ppv) {
    const auto iid = read_guid(m, riid);
    if (!iid) return kE_POINTER;
    if (guid_equal(clsid, kClsidWbemLocator)) {
        bool claimed = false;
        return wmi_co_create_instance(mgr, m, clsid, *iid, 0, ppv, claimed);
    }
    if (guid_equal(clsid, kClsidWbemClassObject)) return wmi_create_empty_class(mgr, m, *iid, ppv);
    Obj obj;
    if (guid_equal(clsid, kClsidWbemDefPath)) {
        obj.kind = Kind::Path;
        obj.path = std::make_shared<wp::Path>();
    } else if (guid_equal(clsid, kClsidWbemContext)) {
        obj.kind = Kind::Context;
        obj.context = std::make_shared<ContextData>();
    } else if (guid_equal(clsid, kClsidWbemStatusCodeText)) {
        obj.kind = Kind::StatusCodeText;
    } else if (guid_equal(clsid, kClsidWbemObjectTextSrc)) {
        obj.kind = Kind::ObjectTextSrc;
    } else {
        return kCLASS_E_CLASSNOTAVAILABLE;
    }
    const Kind kind = obj.kind;
    const GuestAddr object = new_object(mgr, m, st, std::move(obj));
    if (object == 0) return kE_OUTOFMEMORY;
    if (interface_of(kind, *iid)) {
        (void)m.write_ptr(ppv, object);
        return kS_OK;
    }
    // IMarshal (free-threaded objects) through QueryInterface, else none.
    u32 hr = kE_NOINTERFACE;
    if ((kind == Kind::Path || kind == Kind::Context) && guid_equal(*iid, kIidMarshal)) {
        GuestAddr inner = mgr.ftm_create_inner(m, object);
        if (inner != 0) {
            {
                std::lock_guard lock(st.mutex);
                st.objects[object].ftm_inner = inner;
            }
            const u64 args[3] = {inner, riid, ppv};
            hr = mgr.call_guest_slot(m, inner, 0, args, 3);
        }
    }
    (void)release(mgr, m, st, object);
    return hr;
}

u32 factory_method(ComCoreManager& mgr, Marshaler& m, State& st, u32 slot) {
    const GuestAddr self = m.arg_ptr(0);
    if (slot == 4) return kS_OK;  // LockServer: built-in modules never unload
    // CreateInstance(pUnkOuter, riid, ppvObject)
    const GuestAddr outer = m.arg_ptr(1);
    const GuestAddr riid = m.arg_ptr(2);
    const GuestAddr ppv = m.arg_ptr(3);
    if (ppv == 0) return kE_POINTER;
    (void)m.write_ptr(ppv, 0);
    Guid clsid;
    {
        std::lock_guard lock(st.mutex);
        auto it = st.objects.find(self);
        if (it == st.objects.end()) return kCLASS_E_CLASSNOTAVAILABLE;
        clsid = it->second.clsid;
    }
    if (outer != 0) return kCLASS_E_NOAGGREGATION;
    return create_instance(mgr, m, st, clsid, riid, ppv);
}

// --- IWbemPath --------------------------------------------------------------------

std::shared_ptr<wp::Path> path_of(State& st, GuestAddr self) {
    std::lock_guard lock(st.mutex);
    auto it = st.objects.find(self);
    return it == st.objects.end() ? nullptr : it->second.path;
}

std::shared_ptr<wp::Scope> scope_of(State& st, GuestAddr self) {
    std::lock_guard lock(st.mutex);
    auto it = st.objects.find(self);
    return it == st.objects.end() ? nullptr : it->second.scope;
}

/// An optional guest string argument (nullptr when the pointer is NULL).
struct TextArg {
    std::optional<std::u16string> text;
    [[nodiscard]] const char16_t* get() const { return text ? text->c_str() : nullptr; }
};
TextArg text_arg(Marshaler& m, GuestAddr at) { return TextArg{read_text(m, at)}; }

u32 new_key_list(ComCoreManager& mgr, Marshaler& m, State& st, std::shared_ptr<wp::Scope> scope,
                 GuestAddr out) {
    Obj kl;
    kl.kind = Kind::KeyList;
    kl.scope = std::move(scope);
    return hand_out(mgr, m, st, std::move(kl), out);
}

u32 path_method(ComCoreManager& mgr, Marshaler& m, State& st, u32 slot) {
    const auto path = path_of(st, m.arg_ptr(0));
    if (!path) return kWBEM_E_INVALID_PARAMETER;
    std::lock_guard lock(st.mutex);
    wp::Path& p = *path;
    std::u16string text;
    switch (slot) {
    case 3: return p.set_text(m.arg32(1), text_arg(m, m.arg_ptr(2)).get());
    case 4: {
        const u32 hr = p.get_text(static_cast<i32>(m.arg32(1)), text);
        return hr != kS_OK ? hr : put_text(m, m.arg_ptr(2), m.arg_ptr(3), text);
    }
    case 5: {
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return kWBEM_E_INVALID_PARAMETER;
        u64 info = 0;
        const u32 hr = p.get_info(m.arg32(1), info);
        (void)m.write_u64(out, info);
        return hr;
    }
    case 6: return p.set_server(text_arg(m, m.arg_ptr(1)).get());
    case 7: {
        if (m.arg_ptr(1) == 0) return kWBEM_E_INVALID_PARAMETER;
        const u32 hr = p.get_server(text);
        return hr != kS_OK ? hr : put_text(m, m.arg_ptr(1), m.arg_ptr(2), text);
    }
    case 8: {
        if (m.arg_ptr(1) == 0) return kWBEM_E_INVALID_PARAMETER;
        (void)m.write_u32(m.arg_ptr(1), static_cast<u32>(p.namespace_count()));
        return kS_OK;
    }
    case 9: return p.set_namespace_at(m.arg32(1), text_arg(m, m.arg_ptr(2)).get());
    case 10: {
        if (m.arg_ptr(2) == 0) return kWBEM_E_INVALID_PARAMETER;
        const u32 hr = p.get_namespace_at(m.arg32(1), text);
        return hr != kS_OK ? hr : put_text(m, m.arg_ptr(2), m.arg_ptr(3), text);
    }
    case 11: return p.remove_namespace_at(m.arg32(1));
    case 12: p.remove_all_namespaces(); return kS_OK;
    case 13: {
        if (m.arg_ptr(1) == 0) return kWBEM_E_INVALID_PARAMETER;
        (void)m.write_u32(m.arg_ptr(1), static_cast<u32>(p.scope_count()));
        return kS_OK;
    }
    case 14: return p.set_scope(m.arg32(1), text_arg(m, m.arg_ptr(2)).get());
    case 15: return wp::kNotAvailable;  // SetScopeFromText: not implemented by Windows either
    case 16: {  // GetScope(uIndex, puClassNameBufSize, pszClass, pKeyList)
        const auto scope = p.scope_at(m.arg32(1));
        if (!scope) return kWBEM_E_INVALID_PARAMETER;
        if (m.arg_ptr(2) != 0) {
            const u32 hr = put_text(m, m.arg_ptr(2), m.arg_ptr(3), scope->class_name);
            if (hr != kS_OK) return hr;
        }
        if (m.arg_ptr(4) != 0) return new_key_list(mgr, m, st, scope, m.arg_ptr(4));
        return kS_OK;
    }
    case 17: {  // GetScopeAsText(uIndex, puTextBufSize, pszText)
        if (m.arg_ptr(2) == 0) return kWBEM_E_INVALID_PARAMETER;
        const auto scope = p.scope_at(m.arg32(1));
        if (!scope) return kWBEM_E_INVALID_PARAMETER;
        return put_text(m, m.arg_ptr(2), m.arg_ptr(3), wp::scope_text(*scope));
    }
    case 18: return p.remove_scope(m.arg32(1));
    case 19: p.remove_all_scopes(); return kS_OK;
    case 20: return p.set_class_name(text_arg(m, m.arg_ptr(1)).get());
    case 21: {
        if (m.arg_ptr(1) == 0) return kWBEM_E_INVALID_PARAMETER;
        const u32 hr = p.get_class_name(text);
        return hr != kS_OK ? hr : put_text(m, m.arg_ptr(1), m.arg_ptr(2), text);
    }
    case 22: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return kWBEM_E_INVALID_PARAMETER;
        auto scope = p.last_scope();
        if (!scope) return kWBEM_E_INVALID_PARAMETER;
        return new_key_list(mgr, m, st, std::move(scope), out);
    }
    case 23: return p.create_class_part(static_cast<i32>(m.arg32(1)), text_arg(m, m.arg_ptr(2)).get());
    case 24: return p.delete_class_part(static_cast<i32>(m.arg32(1)));
    case 25: return p.is_relative(text_arg(m, m.arg_ptr(1)).get(), text_arg(m, m.arg_ptr(2)).get()) ? 1 : 0;
    case 26:
        return p.is_relative_or_child(text_arg(m, m.arg_ptr(1)).get(), text_arg(m, m.arg_ptr(2)).get(),
                                      static_cast<i32>(m.arg32(3)))
                   ? 1
                   : 0;
    case 27: return p.is_local(text_arg(m, m.arg_ptr(1)).get()) ? 1 : 0;
    case 28: return p.is_same_class_name(text_arg(m, m.arg_ptr(1)).get()) ? 1 : 0;
    default: return kWBEM_E_NOT_SUPPORTED;
    }
}

// --- IWbemPathKeyList ---------------------------------------------------------------

/// SetKey's pKeyVal: the string or the fixed-size value for @p cimtype.
std::optional<std::vector<u8>> read_key_value(Marshaler& m, u32 cimtype, GuestAddr at) {
    if (at == 0) return std::nullopt;
    const usize size = wp::key_value_size(cimtype);
    if (size == 0) {
        const auto text = read_text(m, at);
        if (!text) return std::nullopt;
        std::vector<u8> out((text->size() + 1) * 2, 0);
        for (usize i = 0; i < text->size(); ++i) {
            out[i * 2] = static_cast<u8>((*text)[i]);
            out[i * 2 + 1] = static_cast<u8>((*text)[i] >> 8);
        }
        return out;
    }
    std::vector<u8> out(size);
    for (usize i = 0; i < size; ++i) {
        const auto b = m.read_u8(at + i);
        if (b.is_err()) return std::nullopt;
        out[i] = b.value();
    }
    return out;
}

u32 set_key(Marshaler& m, wp::Scope& scope, const TextArg& name, u32 flags, u32 cimtype, GuestAddr value) {
    if (flags != 0 || !wp::key_type_supported(cimtype)) return kWBEM_E_INVALID_PARAMETER;
    auto bytes = read_key_value(m, cimtype, value);
    if (!bytes) return kWBEM_E_INVALID_PARAMETER;
    return wp::scope_set_key(scope, name.get(), flags, cimtype, std::move(*bytes));
}

/// GetKey2's VARIANT for a key (VT by CIM type, as Windows hands it out).
u32 key_variant(ComCoreManager& mgr, Marshaler& m, const wp::Key& key, GuestAddr at) {
    u64 raw = 0;
    for (usize i = 0; i < key.data.size() && i < 8; ++i) raw |= static_cast<u64>(key.data[i]) << (8 * i);
    variant_init(m, at);
    u16 vt = VT_I4;
    switch (key.cimtype) {
    case wp::kCimSint8: case wp::kCimUint8: vt = VT_UI1; (void)m.write_u8(at + 8, static_cast<u8>(raw)); break;
    case wp::kCimSint16: case wp::kCimChar16: vt = VT_I2; (void)m.write_u16(at + 8, static_cast<u16>(raw)); break;
    case wp::kCimUint16: vt = VT_I4; (void)m.write_u32(at + 8, static_cast<u16>(raw)); break;
    case wp::kCimSint32: case wp::kCimUint32: vt = VT_I4; (void)m.write_u32(at + 8, static_cast<u32>(raw)); break;
    case wp::kCimBoolean: vt = VT_BOOL; (void)m.write_u16(at + 8, static_cast<u16>(raw)); break;
    default: {
        // Strings, references, datetimes and the 64-bit integers are text.
        std::u16string text;
        if (key.cimtype == wp::kCimSint64 || key.cimtype == wp::kCimUint64) {
            text = wp::key_value_text(key, false);
        } else {
            for (usize i = 0; i + 1 < key.data.size(); i += 2) {
                const char16_t c = static_cast<char16_t>(key.data[i] | (key.data[i + 1] << 8));
                if (c == 0) break;
                text.push_back(c);
            }
        }
        const GuestAddr b = mgr.allocate_bstr(m, text);
        if (b == 0) return kWBEM_E_OUT_OF_MEMORY;
        vt = VT_BSTR;
        (void)m.write_ptr(at + 8, b);
        break;
    }
    }
    (void)m.write_u16(at, vt);
    return kS_OK;
}

u32 key_list_method(ComCoreManager& mgr, Marshaler& m, State& st, u32 slot) {
    const auto scope = scope_of(st, m.arg_ptr(0));
    if (!scope) return kWBEM_E_INVALID_PARAMETER;
    std::lock_guard lock(st.mutex);
    wp::Scope& s = *scope;
    switch (slot) {
    case 3:
        if (m.arg_ptr(1) == 0) return kWBEM_E_INVALID_PARAMETER;
        (void)m.write_u32(m.arg_ptr(1), static_cast<u32>(s.keys.size()));
        return kS_OK;
    case 4: return set_key(m, s, text_arg(m, m.arg_ptr(1)), m.arg32(2), m.arg32(3), m.arg_ptr(4));
    case 5: {  // SetKey2(wszName, uFlags, uCimType, pKeyVal): the VARIANT's data as SetKey's value
        const GuestAddr var = m.arg_ptr(4);
        if (var == 0) return kWBEM_E_INVALID_PARAMETER;
        const u16 vt = m.read_u16(var).value_or(0);
        const GuestAddr value = vt == VT_BSTR ? static_cast<GuestAddr>(m.read_ptr(var + 8).value_or(0)) : var + 8;
        return set_key(m, s, text_arg(m, m.arg_ptr(1)), m.arg32(2), m.arg32(3), value);
    }
    case 6: {  // GetKey(uKeyIx, uFlags, puNameBufSize, pszKeyName, puKeyValBufSize, pKeyVal, puApparentCimType)
        const u32 index = m.arg32(1);
        const u32 flags = m.arg32(2);
        if (index >= s.keys.size() || flags > 2) return kWBEM_E_INVALID_PARAMETER;
        const wp::Key& key = s.keys[index];
        if (m.arg_ptr(3) != 0) {
            const u32 hr = put_text(m, m.arg_ptr(3), m.arg_ptr(4), key.name);
            if (hr != kS_OK) return hr;
        }
        if (m.arg_ptr(5) != 0) {
            std::vector<u8> bytes = key.data;
            if (flags != 0) {
                const std::u16string text = wp::key_value_text(key, flags == 2);
                bytes.assign((text.size() + 1) * 2, 0);
                for (usize i = 0; i < text.size(); ++i) {
                    bytes[i * 2] = static_cast<u8>(text[i]);
                    bytes[i * 2 + 1] = static_cast<u8>(text[i] >> 8);
                }
            }
            const GuestAddr buf = m.arg_ptr(6);
            if (buf != 0) {
                const u32 cap = m.read_u32(m.arg_ptr(5)).value_or(0);
                if (cap < bytes.size()) {
                    (void)m.write_u32(m.arg_ptr(5), static_cast<u32>(bytes.size()));
                    return kWBEM_E_BUFFER_TOO_SMALL;
                }
                (void)m.memory().write_bytes(buf, reinterpret_cast<const Byte*>(bytes.data()), bytes.size());
            }
            (void)m.write_u32(m.arg_ptr(5), static_cast<u32>(bytes.size()));
        }
        if (m.arg_ptr(7) != 0) (void)m.write_u32(m.arg_ptr(7), key.cimtype);
        return kS_OK;
    }
    case 7: {  // GetKey2(uKeyIx, uFlags, puNameBufSize, pszKeyName, pKeyValue, puApparentCimType)
        const u32 index = m.arg32(1);
        if (index >= s.keys.size() || m.arg32(2) != 0) return kWBEM_E_INVALID_PARAMETER;
        const wp::Key key = s.keys[index];
        if (m.arg_ptr(3) != 0) {
            const u32 hr = put_text(m, m.arg_ptr(3), m.arg_ptr(4), key.name);
            if (hr != kS_OK) return hr;
        }
        if (m.arg_ptr(5) != 0) {
            const u32 hr = key_variant(mgr, m, key, m.arg_ptr(5));
            if (hr != kS_OK) return hr;
        }
        if (m.arg_ptr(6) != 0) (void)m.write_u32(m.arg_ptr(6), key.cimtype);
        return kS_OK;
    }
    case 8: return wp::scope_remove_key(s, text_arg(m, m.arg_ptr(1)).get(), m.arg32(2));
    case 9: return wp::scope_remove_all_keys(s, m.arg32(1));
    case 10: wp::scope_make_singleton(s, (m.arg32(1) & 0xFF) != 0); return kS_OK;
    case 11: {
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return kWBEM_E_INVALID_PARAMETER;
        (void)m.write_u64(out, wp::scope_key_info(s));
        return m.arg32(1) == 0 ? kS_OK : kWBEM_E_INVALID_PARAMETER;
    }
    case 12: {
        if (m.arg_ptr(2) == 0) return kWBEM_E_INVALID_PARAMETER;
        std::u16string text;
        const u32 hr = wp::scope_keys_text(s, static_cast<i32>(m.arg32(1)), text);
        return hr != kS_OK ? hr : put_text(m, m.arg_ptr(2), m.arg_ptr(3), text);
    }
    default: return kWBEM_E_NOT_SUPPORTED;
    }
}

// --- IWbemContext -----------------------------------------------------------------

std::shared_ptr<ContextData> context_of(State& st, GuestAddr self) {
    std::lock_guard lock(st.mutex);
    auto it = st.objects.find(self);
    return it == st.objects.end() ? nullptr : it->second.context;
}

u32 context_method(ComCoreManager& mgr, Marshaler& m, State& st, u32 slot) {
    const auto ctx = context_of(st, m.arg_ptr(0));
    if (!ctx) return kWBEM_E_INVALID_PARAMETER;
    // VariantCopy / VariantClear call back into the guest (an AddRef or
    // Release of a stored interface), so the state lock is recursive.
    std::lock_guard lock(st.mutex);
    ContextData& c = *ctx;
    const auto find = [&c](std::u16string_view name) {
        return std::find_if(c.items.begin(), c.items.end(),
                            [&](const auto& item) { return same_name(item.first, name); });
    };
    switch (slot) {
    case 3: {  // Clone(ppNewCopy)
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return kWBEM_E_INVALID_PARAMETER;
        auto copy = std::make_shared<ContextData>();
        for (const auto& [name, v] : c.items) {
            u32 hr = kS_OK;
            const GuestAddr dup = copy_variant(mgr, m, v, hr);
            if (dup == 0) {
                for (auto& [n, x] : copy->items) free_variant(mgr, m, x);
                return hr;
            }
            copy->items.emplace_back(name, dup);
        }
        Obj o;
        o.kind = Kind::Context;
        o.context = std::move(copy);
        return hand_out(mgr, m, st, std::move(o), out);
    }
    case 4: {  // GetNames(lFlags, pNames)
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0 || m.arg32(1) != 0) return kWBEM_E_INVALID_PARAMETER;
        std::vector<std::u16string> names;
        for (const auto& item : c.items) names.push_back(item.first);
        const GuestAddr psa = bstr_array(mgr, m, names);
        if (psa == 0) return kWBEM_E_OUT_OF_MEMORY;
        (void)m.write_ptr(out, psa);
        return kS_OK;
    }
    case 5:  // BeginEnumeration(lFlags)
        if (m.arg32(1) != 0) return kWBEM_E_INVALID_PARAMETER;
        c.enumerating = true;
        c.pos = 0;
        return kS_OK;
    case 6: {  // Next(lFlags, pstrName, pValue)
        if (m.arg32(1) != 0) return kWBEM_E_INVALID_PARAMETER;
        if (!c.enumerating) return kWBEM_E_UNEXPECTED;
        if (c.pos >= c.items.size()) return kWBEM_S_NO_MORE_DATA;
        const GuestAddr name_out = m.arg_ptr(2);
        const GuestAddr value_out = m.arg_ptr(3);
        if (name_out == 0) return kWBEM_E_INVALID_PARAMETER;
        const GuestAddr b = mgr.allocate_bstr(m, c.items[c.pos].first);
        if (b == 0) return kWBEM_E_OUT_OF_MEMORY;
        (void)m.write_ptr(name_out, b);
        if (value_out == 0) return kWBEM_E_INVALID_PARAMETER;
        variant_init(m, value_out);
        const u32 hr = static_cast<u32>(mgr.call_oleaut32(m, "VariantCopy", {value_out, c.items[c.pos].second}));
        if (hr != kS_OK) return hr;
        ++c.pos;
        return kS_OK;
    }
    case 7:  // EndEnumeration
        if (!c.enumerating) return kWBEM_E_UNEXPECTED;
        c.enumerating = false;
        return kS_OK;
    case 8: {  // SetValue(wszName, lFlags, pValue)
        const auto name = read_text(m, m.arg_ptr(1));
        const GuestAddr value = m.arg_ptr(3);
        if (!name || value == 0 || m.arg32(2) != 0) return kWBEM_E_INVALID_PARAMETER;
        u32 hr = kS_OK;
        const GuestAddr dup = copy_variant(mgr, m, value, hr);
        if (dup == 0) return hr;
        auto it = find(*name);
        if (it != c.items.end()) {
            const GuestAddr old = it->second;
            it->second = dup;
            free_variant(mgr, m, old);
        } else {
            c.items.emplace_back(*name, dup);
        }
        return kS_OK;
    }
    case 9: {  // GetValue(wszName, lFlags, pValue)
        const auto name = read_text(m, m.arg_ptr(1));
        const GuestAddr out = m.arg_ptr(3);
        if (!name || out == 0 || m.arg32(2) != 0) return kWBEM_E_INVALID_PARAMETER;
        auto it = find(*name);
        if (it == c.items.end()) return kWBEM_E_NOT_FOUND;
        variant_init(m, out);
        return static_cast<u32>(mgr.call_oleaut32(m, "VariantCopy", {out, it->second}));
    }
    case 10: {  // DeleteValue(wszName, lFlags)
        const auto name = read_text(m, m.arg_ptr(1));
        if (!name || m.arg32(2) != 0) return kWBEM_E_INVALID_PARAMETER;
        auto it = find(*name);
        if (it == c.items.end()) return kS_FALSE;
        const GuestAddr old = it->second;
        const usize index = static_cast<usize>(it - c.items.begin());
        c.items.erase(it);
        if (c.pos > index) --c.pos;
        free_variant(mgr, m, old);
        return kS_OK;
    }
    case 11: {  // DeleteAll
        auto items = std::move(c.items);
        c.items.clear();
        c.pos = 0;
        for (auto& [name, v] : items) free_variant(mgr, m, v);
        return kS_OK;
    }
    default: return kWBEM_E_NOT_SUPPORTED;
    }
}

// --- IWbemStatusCodeText ------------------------------------------------------------

struct MessageRow {
    u32 code;
    const char16_t* text;
};
constexpr MessageRow kWmiMessages[] = {
#define WMI_STATUS_MESSAGE(code, text) {code, text},
#include "winapi/com/ole32/wmi_status_messages.inc"
#undef WMI_STATUS_MESSAGE
};
constexpr MessageRow kSystemMessages[] = {
#define WMI_SYSTEM_MESSAGE(code, text) {code, text},
#include "winapi/com/ole32/wmi_status_messages.inc"
#undef WMI_SYSTEM_MESSAGE
};

const char16_t* table_message(std::span<const MessageRow> table, u32 code) {
    for (const auto& row : table) {
        if (row.code == code) return row.text;
    }
    return nullptr;
}

u32 status_method(ComCoreManager& mgr, Marshaler& m, u32 slot) {
    // (hRes, LocaleId, lFlags, MessageText)
    const u32 code = m.arg32(1);
    const u32 locale = m.arg32(2);
    const u32 flags = m.arg32(3);
    const GuestAddr out = m.arg_ptr(4);
    if (out == 0 || locale != 0) return kWBEM_E_INVALID_PARAMETER;
    std::u16string text;
    if (slot == 3) {
        if (flags > 1) return kWBEM_E_INVALID_PARAMETER;
        const auto message = wmi_status_message(code);
        if (!message) return kWBEM_E_FAILED;
        text = *message + (flags == 1 ? u" " : u"\r\n");
    } else {
        if (flags != 0) return kWBEM_E_INVALID_PARAMETER;
        text = wmi_facility_name(code);
    }
    const GuestAddr b = mgr.allocate_bstr(m, text);
    if (b == 0) return kWBEM_E_OUT_OF_MEMORY;
    (void)m.write_ptr(out, b);
    return kS_OK;
}

// --- IWbemObjectTextSrc -------------------------------------------------------------

std::u16string cim_type_name(u16 cimtype) {
    switch (cimtype & ~wmi::CIM_FLAG_ARRAY) {
    case wmi::CIM_SINT8: return u"sint8";
    case wmi::CIM_UINT8: return u"uint8";
    case wmi::CIM_SINT16: return u"sint16";
    case wmi::CIM_UINT16: return u"uint16";
    case wmi::CIM_SINT32: return u"sint32";
    case wmi::CIM_UINT32: return u"uint32";
    case wmi::CIM_SINT64: return u"sint64";
    case wmi::CIM_UINT64: return u"uint64";
    case wmi::CIM_REAL32: return u"real32";
    case wmi::CIM_REAL64: return u"real64";
    case wmi::CIM_BOOLEAN: return u"boolean";
    case wmi::CIM_DATETIME: return u"datetime";
    case wmi::CIM_REFERENCE: return u"reference";
    case wmi::CIM_CHAR16: return u"char16";
    case wmi::CIM_OBJECT: return u"object";
    default: return u"string";
    }
}

/// A VALUE's content: as is, or a CDATA section when it holds markup.
std::u16string xml_text(const std::u16string& s) {
    if (s.find_first_of(u"<>&\"'") == std::u16string::npos) return s;
    return u"<![CDATA[" + s + u"]]>";
}

std::u16string xml_scalar(const wmi::CimValue& v) {
    struct V {
        std::u16string operator()(bool b) const { return b ? u"TRUE" : u"FALSE"; }
        std::u16string operator()(i64 i) const { return wmi::widen(std::to_string(i)); }
        std::u16string operator()(u64 u) const { return wmi::widen(std::to_string(u)); }
        std::u16string operator()(double d) const {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.17g", d);
            return wmi::widen(buf);
        }
        std::u16string operator()(const std::u16string& s) const { return xml_text(s); }
        std::u16string operator()(const std::vector<std::u16string>&) const { return {}; }
        std::u16string operator()(const std::vector<i64>&) const { return {}; }
    };
    return std::visit(V{}, v.v);
}

std::u16string xml_property(std::u16string_view name, std::u16string_view origin, bool propagated,
                            u16 cimtype, const std::optional<wmi::CimValue>& value) {
    const bool array = (cimtype & wmi::CIM_FLAG_ARRAY) != 0;
    const std::u16string tag = array ? u"PROPERTY.ARRAY" : u"PROPERTY";
    std::u16string out = u"<" + tag + u" NAME=\"" + std::u16string(name) + u"\" CLASSORIGIN=\"" +
                         std::u16string(origin) + u"\"";
    if (propagated) out += u" PROPAGATED=\"true\"";
    out += u" TYPE=\"" + cim_type_name(cimtype) + u"\">";
    if (value) {
        if (array) {
            out += u"<VALUE.ARRAY>";
            if (const auto* s = std::get_if<std::vector<std::u16string>>(&value->v)) {
                for (const auto& item : *s) out += u"<VALUE>" + xml_text(item) + u"</VALUE>";
            } else if (const auto* n = std::get_if<std::vector<i64>>(&value->v)) {
                for (i64 item : *n) out += u"<VALUE>" + wmi::widen(std::to_string(item)) + u"</VALUE>";
            }
            out += u"</VALUE.ARRAY>";
        } else {
            out += u"<VALUE>" + xml_scalar(*value) + u"</VALUE>";
        }
    }
    return out + u"</" + tag + u">";
}

/// The class that defines property @p index of @p cls (CLASSORIGIN).
std::u16string property_origin(const wmi::WmiClassSpec& cls, u32 index) {
    const char16_t* name = cls.props[index].name;
    if (cls.props[index].local) return cls.name;
    std::u16string origin = cls.name;
    for (u32 i = 0; i < cls.derivation_count; ++i) {
        const wmi::WmiClassSpec* ancestor = wmi::find_class(cls.ns, cls.derivation[i]);
        if (ancestor == nullptr) break;
        const int at = wmi::find_property(*ancestor, name);
        if (at < 0) break;
        origin = ancestor->name;
        if (ancestor->props[at].local) break;
    }
    return origin;
}

/// CIM-XML (DSP0201) of an object as Windows writes it with lFlags 0: the
/// system properties in reverse order, then the class properties by name,
/// no qualifiers.
std::u16string object_xml(const wmi::WmiObject& obj) {
    const std::u16string class_name = obj.cls != nullptr ? obj.cls->name : u"";
    std::u16string out = obj.is_class ? u"<CLASS NAME=\"" + class_name + u"\">"
                                      : u"<INSTANCE CLASSNAME=\"" + class_name + u"\">";
    for (usize k = std::size(wmi::kSystemProperties); k-- > 0;) {
        const auto name = wmi::kSystemProperties[k];
        out += xml_property(name, u"___SYSTEM", false, wmi::system_cimtype(name), wmi::system_value(obj, name));
    }
    if (obj.cls != nullptr) {
        std::vector<u32> order;
        for (u32 i = 0; i < obj.cls->prop_count; ++i) {
            if (i < obj.present.size() && !obj.present[i]) continue;
            order.push_back(i);
        }
        std::sort(order.begin(), order.end(), [&](u32 a, u32 b) {
            const std::u16string_view x = obj.cls->props[a].name, y = obj.cls->props[b].name;
            for (usize i = 0; i < x.size() && i < y.size(); ++i) {
                const auto f = [](char16_t c) { return c >= u'A' && c <= u'Z' ? char16_t(c + 32) : c; };
                if (f(x[i]) != f(y[i])) return f(x[i]) < f(y[i]);
            }
            return x.size() < y.size();
        });
        for (u32 i : order) {
            const auto& value = i < obj.values.size() ? obj.values[i] : std::nullopt;
            const bool propagated = !obj.is_class && !value;
            out += xml_property(obj.cls->props[i].name, property_origin(*obj.cls, i), propagated,
                                obj.cls->props[i].cimtype, value);
        }
    }
    out += obj.is_class ? u"</CLASS>" : u"</INSTANCE>";
    return out;
}

u32 text_src_method(ComCoreManager& mgr, Marshaler& m, u32 slot) {
    if (slot == 4) return kWBEM_E_METHOD_NOT_IMPLEMENTED;  // CreateFromText, as on Windows
    // GetText(lFlags, pObj, uObjTextFormat, pCtx, strText)
    const u32 flags = m.arg32(1);
    const GuestAddr object = m.arg_ptr(2);
    const u32 format = m.arg32(3);
    const GuestAddr out = m.arg_ptr(5);
    if (flags != 0 || object == 0 || out == 0) return kWBEM_E_INVALID_PARAMETER;
    if (format != 1 && format != 2) return kWBEM_E_NOT_FOUND;
    const auto obj = wmi_object_of(mgr, object);
    if (!obj) {
        unimplemented_once("fastprox!IWbemObjectTextSrc::GetText of an IWbemClassObject Vitreo did not create");
        return kWBEM_E_NOT_SUPPORTED;
    }
    const GuestAddr b = mgr.allocate_bstr(m, object_xml(*obj));
    if (b == 0) return kWBEM_E_OUT_OF_MEMORY;
    (void)m.write_ptr(out, b);
    return kS_OK;
}

u32 dispatch(ComCoreManager& mgr, Marshaler& m, Kind kind, u32 slot) {
    State& st = state_of(mgr);
    switch (slot) {
    case 0: return query_interface(mgr, m, st);
    case 1: return add_ref(st, m.arg_ptr(0));
    case 2: return release(mgr, m, st, m.arg_ptr(0));
    default: break;
    }
    switch (kind) {
    case Kind::Factory: return factory_method(mgr, m, st, slot);
    case Kind::Path: return path_method(mgr, m, st, slot);
    case Kind::KeyList: return key_list_method(mgr, m, st, slot);
    case Kind::Context: return context_method(mgr, m, st, slot);
    case Kind::StatusCodeText: return status_method(mgr, m, slot);
    case Kind::ObjectTextSrc: return text_src_method(mgr, m, slot);
    default: return kWBEM_E_NOT_SUPPORTED;
    }
}

}  // namespace

std::optional<std::u16string> wmi_status_message(u32 code) {
    if (const char16_t* text = table_message(kWmiMessages, code)) return std::u16string(text);
    // Any other code: the system message table, as FormatMessage gives it.
    const char* system = lookup_error_message(code);
    if (system == nullptr && (code & 0xFFFF0000u) == 0x80070000u) system = lookup_error_message(code & 0xFFFFu);
    if (system != nullptr) return wmi::widen(system);
    if (const char16_t* text = table_message(kSystemMessages, code)) return std::u16string(text);
    return std::nullopt;
}

std::u16string wmi_facility_name(u32 code) {
    switch ((code >> 16) & 0x1FFFu) {
    case 0: return u"<Null>";
    case 1: return u"RPC";
    case 2: return u"Dispatch";
    case 3: return u"Storage";
    case 4: return table_message(kWmiMessages, code) != nullptr ? u"WMI" : u"Interface";
    case 7: return u"Win32";
    case 8: return u"Windows";
    case 9: return u"SSPI";
    case 10: return u"Control";
    case 11: return u"Cert";
    case 12: return u"Internet";
    default: return u"General";
    }
}

DllExports create_wmi_server_thunks(ComCoreManager& mgr, WmiServerDll dll) {
    DllExports exports;
    exports.entries.push_back(ExportEntry{
        "DllGetClassObject", 0,
        [&mgr, dll](Marshaler& m) {
            // HRESULT DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv)
            const GuestAddr ppv = m.arg_ptr(2);
            if (ppv == 0) {
                m.set_return(kE_POINTER);
                return;
            }
            (void)m.write_ptr(ppv, 0);
            const auto clsid = read_guid(m, m.arg_ptr(0));
            const auto iid = read_guid(m, m.arg_ptr(1));
            if (!clsid || !iid) {
                m.set_return(kE_POINTER);
                return;
            }
            if (!class_served_by(dll, *clsid)) {
                m.set_return(kCLASS_E_CLASSNOTAVAILABLE);
                return;
            }
            if (!guid_equal(*iid, IID_IUNKNOWN) && !guid_equal(*iid, kIidClassFactory)) {
                m.set_return(kE_NOINTERFACE);
                return;
            }
            State& st = state_of(mgr);
            Obj factory;
            factory.kind = Kind::Factory;
            factory.clsid = *clsid;
            const u32 hr = hand_out(mgr, m, st, std::move(factory), ppv);
            m.set_return(hr == kS_OK ? kS_OK : kE_OUTOFMEMORY);
        },
        12});
    exports.entries.push_back(ExportEntry{
        "DllCanUnloadNow", 0, [](Marshaler& m) { m.set_return(kS_FALSE); }, 0});
    return exports;
}

void append_wmi_utility_thunks(DllExports& exports, ComCoreManager& mgr) {
    for (const auto& row : kMethods) {
        exports.entries.push_back(ExportEntry{
            std::string(row.export_name), 0,
            [&mgr, kind = row.kind, slot = row.slot](Marshaler& m) {
                m.set_return(dispatch(mgr, m, kind, slot));
            },
            static_cast<u16>(row.args * 4)});
    }
}

} // namespace vitreo::winapi::ole32
