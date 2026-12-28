// SPDX-License-Identifier: LGPL-2.1-only
/// @file wmi_provider.cpp
/// @brief WMI's client objects (see wmi_provider.hpp).
///
/// Measured on Windows 11, x64 and x86 identically
/// (tests/oracle_data/wmi_contract_probe{,.x86}.expected):
///   * CoCreateInstance(CLSID_WbemLocator) with an outer unknown is
///     CLASS_E_NOAGGREGATION.
///   * ConnectServer: NULL resource, NULL ppNamespace and security flags other
///     than 0 / WBEM_FLAG_CONNECT_USE_MAX_WAIT are WBEM_E_INVALID_PARAMETER;
///     "ROOT\CIMV2", any case, "\\.\", "//./" and "\\localhost\" prefixes
///     connect; a trailing '\', an empty string, "CIMV2" or a namespace that
///     does not exist is WBEM_E_INVALID_NAMESPACE; "ROOT" connects.
///   * IWbemServices answers QueryInterface(IID_IClientSecurity) (the proxy's).
///   * ExecQuery: NULL language, NULL or empty query are
///     WBEM_E_INVALID_PARAMETER; a language other than "WQL" (any case) is
///     WBEM_E_INVALID_QUERY_TYPE; a malformed query, an unknown property in the
///     select list or WHERE clause, or trailing text is WBEM_E_INVALID_QUERY;
///     an unknown class is WBEM_E_INVALID_CLASS. With
///     WBEM_FLAG_RETURN_IMMEDIATELY the last three come from the first Next
///     instead (ExecQuery returns S_OK and an enumerator).
///   * Next: fewer objects than asked is WBEM_S_FALSE with the rest of the
///     array NULL; past the end WBEM_S_FALSE, *puReturned 0 and the array
///     untouched; uCount 0 is S_OK; a NULL array or NULL puReturned is
///     WBEM_E_INVALID_PARAMETER. Skip past the end is WBEM_S_FALSE. On a
///     WBEM_FLAG_FORWARD_ONLY enumerator Reset and Clone are
///     WBEM_E_INVALID_OPERATION.
///   * IWbemClassObject::Get: a missing property is WBEM_E_NOT_FOUND with the
///     outputs untouched; names are case-insensitive; a NULL VARIANT is
///     allowed; a NULL name or lFlags != 0 is WBEM_E_INVALID_PARAMETER.
///     System properties carry flavor WBEM_FLAVOR_ORIGIN_SYSTEM; a property
///     with a value of its own WBEM_FLAVOR_ORIGIN_LOCAL, one left at its class
///     default WBEM_FLAVOR_ORIGIN_PROPAGATED.
///   * BeginEnumeration accepts 0, KEYS_ONLY, REFS_ONLY, LOCAL_ONLY,
///     PROPAGATED_ONLY, SYSTEM_ONLY, NONSYSTEM_ONLY (otherwise
///     WBEM_E_INVALID_PARAMETER); Next yields the system properties in reverse
///     of their GetNames order, then the class properties, then
///     WBEM_S_NO_MORE_DATA; Next without BeginEnumeration is WBEM_E_UNEXPECTED.
///   * GetObject: NULL path is an empty class (__GENUS 1, nothing else set);
///     an unknown class is WBEM_E_NOT_FOUND. CreateInstanceEnum of an unknown
///     class is WBEM_E_INVALID_CLASS.
///
/// Not modeled, each failing where it is called with WBEM_E_NOT_SUPPORTED and
/// a one-time UNIMPLEMENTED line: remote servers (RPC_S_SERVER_UNAVAILABLE),
/// the asynchronous and notification methods, writes to the repository
/// (Put/Delete Class/Instance), methods (ExecMethod, GetMethod, ...), class
/// and method qualifiers other than the property "key" and "CIMTYPE"
/// qualifiers, class enumeration, and class MOF text.

#include "winapi/com/ole32/wmi_provider.hpp"
#include "winapi/com/ole32/wmi_instances.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/core/guest_text.hpp"
#include "ole_guid_internal.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <variant>

namespace vitreo::winapi::inline ole32 {

namespace {

using namespace wmi;

#include "winapi/com/ole32/wmi_interfaces_generated.inc"

constexpr u32 kS_OK = 0;
constexpr u32 kE_NOINTERFACE = 0x80004002u;
constexpr u32 kE_POINTER = 0x80004003u;
constexpr u32 kE_OUTOFMEMORY = 0x8007000Eu;
constexpr u32 kE_INVALIDARG = 0x80070057u;
constexpr u32 kCLASS_E_NOAGGREGATION = 0x80040110u;
constexpr u32 kRPC_S_SERVER_UNAVAILABLE = 0x800706BAu;
constexpr Guid kIidMarshal{0x00000003u, 0x0000u, 0x0000u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};  // IID_IMarshal
// WbemCli.h WBEMSTATUS.
constexpr u32 kWBEM_S_SAME = 0;
constexpr u32 kWBEM_S_RESET_TO_DEFAULT = 0x40002u;
constexpr u32 kWBEM_S_DIFFERENT = 0x40003u;
constexpr u32 kWBEM_E_SYSTEM_PROPERTY = 0x80041030u;

constexpr i32 kWBEM_INFINITE = -1;
constexpr u32 kFLAG_RETURN_IMMEDIATELY = 0x10;
constexpr u32 kFLAG_FORWARD_ONLY = 0x20;
constexpr u32 kFLAG_SHALLOW = 0x1;
constexpr u32 kFLAG_PROTOTYPE = 0x2;
constexpr u32 kFLAG_USE_AMENDED_QUALIFIERS = 0x20000;
constexpr u32 kFLAG_DIRECT_READ = 0x200;
constexpr u32 kFLAG_ENSURE_LOCATABLE = 0x100;
constexpr u32 kFLAG_CONNECT_USE_MAX_WAIT = 0x80;
// WBEM_CONDITION_FLAG_TYPE
constexpr u32 kONLY_IF_TRUE = 1, kONLY_IF_FALSE = 2, kONLY_IF_IDENTICAL = 3, kKEYS_ONLY = 4,
              kREFS_ONLY = 8, kLOCAL_ONLY = 0x10, kPROPAGATED_ONLY = 0x20, kSYSTEM_ONLY = 0x30,
              kNONSYSTEM_ONLY = 0x40;
// WBEM_FLAVOR_TYPE origins
constexpr u32 kFLAVOR_LOCAL = 0, kFLAVOR_PROPAGATED = 0x20, kFLAVOR_SYSTEM = 0x40;

constexpr u16 VT_EMPTY = 0, VT_NULL = 1, VT_I2 = 2, VT_I4 = 3, VT_R4 = 4, VT_R8 = 5,
              VT_BSTR = 8, VT_BOOL = 11, VT_UI1 = 17, VT_ARRAY = 0x2000;

void unimplemented_once(const std::string& what) {
    static std::mutex mutex;
    static std::set<std::string> reported;
    std::lock_guard lock(mutex);
    if (reported.insert(what).second) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED wbemprox!%s\n", what.c_str());
    }
}

struct MethodRow {
    WmiInterface iface;
    std::string_view export_name;
    u32 slot;
    u32 args;
};
constexpr MethodRow kMethods[] = {
#define WMI_METHOD(iface, method, slot, args) \
    {WmiInterface::iface, "Vitreo_" #iface "_" #method, slot, args},
#include "winapi/com/ole32/wmi_interfaces_generated.inc"
#undef WMI_METHOD
};

// --- objects -------------------------------------------------------------------

struct EnumData {
    std::vector<WmiObject> rows;
    usize pos = 0;
    bool forward_only = false;
    u32 deferred_hr = kS_OK;  ///< reported by the first Next (RETURN_IMMEDIATELY)
    std::u16string ns;
};

struct ObjectData {
    WmiObject obj;
    bool enumerating = false;
    std::vector<std::u16string> enum_names;
    usize enum_pos = 0;
};

struct QualifierData {
    std::vector<std::pair<std::u16string, CimValue>> items;  ///< name, value
    bool enumerating = false;
    usize enum_pos = 0;
};

struct SecurityData {
    u32 authn = 10, authz = 0, level = 2, imp = 3, caps = 0;  // RPC_C_AUTHN_WINNT, ...
};

struct Obj {
    WmiInterface iface = WmiInterface::WbemLocator;
    u32 refs = 1;
    std::u16string ns;                     ///< services
    std::shared_ptr<SecurityData> security;  ///< services / enumerator (shared with tear-offs)
    std::shared_ptr<EnumData> enumeration;
    std::shared_ptr<ObjectData> object;
    std::shared_ptr<QualifierData> qualifiers;
    GuestAddr owner = 0;  ///< IClientSecurity tear-off: the object it secures
    GuestAddr tear_off = 0;  ///< the owner's IClientSecurity, once created
    GuestAddr ftm_inner = 0;  ///< class object: the free-threaded marshaler it aggregates
};

struct WmiState {
    std::mutex mutex;
    GuestAddr vtables[static_cast<usize>(WmiInterface::Count)][2] = {};
    std::unordered_map<GuestAddr, Obj> objects;
};

WmiState& state_of(ComCoreManager& mgr) {
    static std::mutex slot_mutex;
    std::lock_guard lock(slot_mutex);
    auto& slot = mgr.wmi_state_slot();
    if (!slot) slot = std::make_shared<WmiState>();
    return *std::static_pointer_cast<WmiState>(slot);
}

GuestAddr vtable_for(ComCoreManager& mgr, Marshaler& m, WmiState& st, WmiInterface iface) {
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
    const GuestAddr vtable = static_cast<GuestAddr>(m.read_ptr(holder).value_or(0));
    st.vtables[i][b] = vtable;
    return vtable;
}

GuestAddr new_object(ComCoreManager& mgr, Marshaler& m, WmiState& st, Obj obj) {
    const GuestAddr vtable = vtable_for(mgr, m, st, obj.iface);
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

Obj* find(WmiState& st, GuestAddr self) {
    auto it = st.objects.find(self);
    return it == st.objects.end() ? nullptr : &it->second;
}

/// Create an object and store it through @p out; on a bad out pointer the
/// object is destroyed and WBEM_E_INVALID_PARAMETER returned.
u32 hand_out(ComCoreManager& mgr, Marshaler& m, WmiState& st, Obj obj, GuestAddr out) {
    const GuestAddr object = new_object(mgr, m, st, std::move(obj));
    if (object == 0) return kWBEM_E_OUT_OF_MEMORY;
    if (m.write_ptr(out, object).is_err()) {
        std::lock_guard lock(st.mutex);
        st.objects.erase(object);
        mgr.co_task_mem_free_guest(object);
        return kWBEM_E_INVALID_PARAMETER;
    }
    return kS_OK;
}

constexpr guest_text::U16zLimits kWmiText{65536, guest_text::OnFault::Fail, guest_text::OnCap::Truncate};

std::optional<Guid> read_guid(Marshaler& m, GuestAddr at) {
    if (at == 0) return std::nullopt;
    auto g = m.read_struct<Guid>(at);
    if (g.is_err()) return std::nullopt;
    return g.value();
}

// --- VARIANT / SAFEARRAY ----------------------------------------------------------

/// A guest SAFEARRAY of @p count elements of @p vt, its data pointer in @p data.
GuestAddr new_safearray(ComCoreManager& mgr, Marshaler& m, u16 vt, u32 count, GuestAddr& data) {
    if (!mgr.guest_call()) return 0;
    const GuestAddr psa =
        static_cast<GuestAddr>(mgr.call_oleaut32(m, "SafeArrayCreateVector", {vt, 0, count}));
    if (psa == 0) return 0;
    const GuestAddr slot = mgr.co_task_mem_alloc_guest(8);
    if (slot == 0) return 0;
    (void)m.write_u64(slot, 0);
    const u32 hr = static_cast<u32>(mgr.call_oleaut32(m, "SafeArrayAccessData", {psa, slot}));
    data = static_cast<GuestAddr>(m.read_ptr(slot).value_or(0));
    mgr.co_task_mem_free_guest(slot);
    if (hr != kS_OK) {
        (void)mgr.call_oleaut32(m, "SafeArrayDestroy", {psa});
        return 0;
    }
    return psa;
}

void close_safearray(ComCoreManager& mgr, Marshaler& m, GuestAddr psa) {
    (void)mgr.call_oleaut32(m, "SafeArrayUnaccessData", {psa});
}

GuestAddr bstr_array(ComCoreManager& mgr, Marshaler& m, const std::vector<std::u16string>& items) {
    GuestAddr data = 0;
    const GuestAddr psa = new_safearray(mgr, m, VT_BSTR, static_cast<u32>(items.size()), data);
    if (psa == 0) return 0;
    const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;
    for (usize i = 0; i < items.size(); ++i) {
        const GuestAddr b = mgr.allocate_bstr(m, items[i]);
        (void)m.write_ptr(data + i * ptr, b);
    }
    close_safearray(mgr, m, psa);
    return psa;
}

/// Fill the guest [out] VARIANT at @p at with @p value of @p cimtype, or
/// VT_NULL. Learn IWbemClassObject::Get / ::Next and IWbemQualifierSet::Get:
/// the method calls VariantInit on pVal (it is an [out], typically an
/// uninitialized stack VARIANT, so it is never VariantClear'ed), and "if there
/// is an error, the value that pVal points to is not modified" -- so the
/// VARIANT is only initialized once every allocation behind it succeeded.
u32 write_variant(ComCoreManager& mgr, Marshaler& m, GuestAddr at, const std::optional<CimValue>& value,
                  u16 cimtype) {
    const auto variant_init = [&] {
        const u8 zeros[16] = {};
        (void)m.memory().write_bytes(at, reinterpret_cast<const Byte*>(zeros), sizeof(zeros));
    };
    if (!value) {
        variant_init();
        (void)m.write_u16(at, VT_NULL);
        return kS_OK;
    }
    const u16 vt = variant_type_for(cimtype);
    const auto& v = value->v;
    if ((vt & VT_ARRAY) != 0) {
        const u16 elem = static_cast<u16>(vt & ~VT_ARRAY);
        GuestAddr psa = 0;
        if (const auto* strings = std::get_if<std::vector<std::u16string>>(&v)) {
            psa = bstr_array(mgr, m, *strings);
        } else if (const auto* ints = std::get_if<std::vector<i64>>(&v)) {
            if (elem == VT_BSTR) {
                std::vector<std::u16string> text;
                for (i64 x : *ints) text.push_back(widen(std::to_string(x)));
                psa = bstr_array(mgr, m, text);
            } else {
                GuestAddr data = 0;
                psa = new_safearray(mgr, m, elem, static_cast<u32>(ints->size()), data);
                if (psa != 0) {
                    for (usize i = 0; i < ints->size(); ++i) {
                        const i64 x = (*ints)[i];
                        if (elem == VT_I4) (void)m.write_u32(data + i * 4, static_cast<u32>(x));
                        else if (elem == VT_I2) (void)m.write_u16(data + i * 2, static_cast<u16>(x));
                        else if (elem == VT_UI1) (void)m.write_u8(data + i, static_cast<u8>(x));
                        else if (elem == VT_BOOL) (void)m.write_u16(data + i * 2, x ? 0xFFFFu : 0u);
                    }
                    close_safearray(mgr, m, psa);
                }
            }
        }
        if (psa == 0) return kWBEM_E_OUT_OF_MEMORY;
        variant_init();
        (void)m.write_u16(at, vt);
        (void)m.write_ptr(at + 8, psa);
        return kS_OK;
    }
    switch (vt) {
    case VT_BSTR: {
        std::u16string text;
        if (const auto* s = std::get_if<std::u16string>(&v)) text = *s;
        else if (const auto* i = std::get_if<i64>(&v)) text = widen(std::to_string(*i));
        else if (const auto* u = std::get_if<u64>(&v)) text = widen(std::to_string(*u));
        const GuestAddr b = mgr.allocate_bstr(m, text);
        if (b == 0) return kWBEM_E_OUT_OF_MEMORY;
        variant_init();
        (void)m.write_u16(at, VT_BSTR);
        (void)m.write_ptr(at + 8, b);
        return kS_OK;
    }
    case VT_BOOL: {
        const bool b = std::holds_alternative<bool>(v) ? std::get<bool>(v) : false;
        variant_init();
        (void)m.write_u16(at, VT_BOOL);
        (void)m.write_u16(at + 8, b ? 0xFFFFu : 0u);
        return kS_OK;
    }
    case VT_R4: case VT_R8: {
        const double d = std::holds_alternative<double>(v) ? std::get<double>(v) : 0.0;
        variant_init();
        (void)m.write_u16(at, vt);
        if (vt == VT_R4) {
            const float f = static_cast<float>(d);
            u32 bits;
            std::memcpy(&bits, &f, 4);
            (void)m.write_u32(at + 8, bits);
        } else {
            u64 bits;
            std::memcpy(&bits, &d, 8);
            (void)m.write_u64(at + 8, bits);
        }
        return kS_OK;
    }
    default: {
        i64 x = 0;
        if (const auto* i = std::get_if<i64>(&v)) x = *i;
        else if (const auto* u = std::get_if<u64>(&v)) x = static_cast<i64>(*u);
        else if (const auto* b = std::get_if<bool>(&v)) x = *b ? 1 : 0;
        variant_init();
        (void)m.write_u16(at, vt);
        if (vt == VT_UI1) (void)m.write_u8(at + 8, static_cast<u8>(x));
        else if (vt == VT_I2) (void)m.write_u16(at + 8, static_cast<u16>(x));
        else (void)m.write_u32(at + 8, static_cast<u32>(x));
        return kS_OK;
    }
    }
}

/// Read a guest VARIANT as a value for a property of @p cimtype (Put).
/// nullopt + ok for VT_NULL / VT_EMPTY; ok false for a type that does not fit.
struct ReadVariant {
    bool ok = false;
    std::optional<CimValue> value;
};
ReadVariant read_variant(ComCoreManager& mgr, Marshaler& m, GuestAddr at, u16 cimtype) {
    ReadVariant r;
    if (at == 0) { r.ok = true; return r; }
    const u16 vt = m.read_u16(at).value_or(0xFFFF);
    if (vt == VT_NULL || vt == VT_EMPTY) { r.ok = true; return r; }
    const bool want_array = (cimtype & CIM_FLAG_ARRAY) != 0;
    if (((vt & VT_ARRAY) != 0) != want_array) return r;
    if (want_array) {
        const GuestAddr psa = static_cast<GuestAddr>(m.read_ptr(at + 8).value_or(0));
        if (psa == 0 || !mgr.guest_call()) return r;
        const GuestAddr slot = mgr.co_task_mem_alloc_guest(8);
        if (slot == 0) return r;
        (void)m.write_u64(slot, 0);
        (void)mgr.call_oleaut32(m, "SafeArrayGetLBound", {psa, 1, slot});
        const i32 lo = static_cast<i32>(m.read_u32(slot).value_or(0));
        (void)mgr.call_oleaut32(m, "SafeArrayGetUBound", {psa, 1, slot});
        const i32 hi = static_cast<i32>(m.read_u32(slot).value_or(0));
        (void)mgr.call_oleaut32(m, "SafeArrayAccessData", {psa, slot});
        const GuestAddr data = static_cast<GuestAddr>(m.read_ptr(slot).value_or(0));
        mgr.co_task_mem_free_guest(slot);
        const u16 elem = static_cast<u16>(vt & ~VT_ARRAY);
        const usize count = hi >= lo ? static_cast<usize>(hi - lo + 1) : 0;
        const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;
        if (elem == VT_BSTR) {
            std::vector<std::u16string> items;
            for (usize i = 0; i < count; ++i) {
                items.push_back(guest_text::read_u16z(m.memory(), static_cast<GuestAddr>(m.read_ptr(data + i * ptr).value_or(0)), kWmiText).value_or(u""));
            }
            r.value = cim_is_integer(cimtype) ? std::nullopt : std::optional<CimValue>(CimValue::strings(std::move(items)));
            r.ok = r.value.has_value();
        } else {
            std::vector<i64> items;
            for (usize i = 0; i < count; ++i) {
                if (elem == VT_I4) items.push_back(static_cast<i32>(m.read_u32(data + i * 4).value_or(0)));
                else if (elem == VT_I2) items.push_back(static_cast<i16>(m.read_u16(data + i * 2).value_or(0)));
                else if (elem == VT_UI1) items.push_back(m.read_u8(data + i).value_or(0));
                else if (elem == VT_BOOL) items.push_back(m.read_u16(data + i * 2).value_or(0) != 0);
            }
            r.value = CimValue::integers(std::move(items));
            r.ok = elem == VT_I4 || elem == VT_I2 || elem == VT_UI1 || elem == VT_BOOL;
        }
        (void)mgr.call_oleaut32(m, "SafeArrayUnaccessData", {psa});
        return r;
    }
    switch (vt) {
    case VT_BSTR: {
        auto text = guest_text::read_u16z(m.memory(), static_cast<GuestAddr>(m.read_ptr(at + 8).value_or(0)), kWmiText).value_or(u"");
        if (cim_is_integer(cimtype)) {
            const std::string s = narrow(text);
            char* end = nullptr;
            const long long x = std::strtoll(s.c_str(), &end, 10);
            if (end == nullptr || *end != 0 || s.empty()) return r;
            r.value = CimValue::integer(x);
        } else if (cimtype == CIM_BOOLEAN || cimtype == CIM_REAL32 || cimtype == CIM_REAL64) {
            return r;
        } else {
            r.value = CimValue::string(std::move(text));
        }
        r.ok = true;
        return r;
    }
    case VT_BOOL:
        if (cimtype != CIM_BOOLEAN) return r;
        r.value = CimValue::boolean(m.read_u16(at + 8).value_or(0) != 0);
        r.ok = true;
        return r;
    case VT_R4: case VT_R8: {
        if (cimtype != CIM_REAL32 && cimtype != CIM_REAL64) return r;
        double d = 0;
        if (vt == VT_R4) { u32 bits = m.read_u32(at + 8).value_or(0); float f; std::memcpy(&f, &bits, 4); d = f; }
        else { u64 bits = m.read_u64(at + 8).value_or(0); std::memcpy(&d, &bits, 8); }
        r.value = CimValue::real(d);
        r.ok = true;
        return r;
    }
    case VT_I4: case VT_I2: case VT_UI1: {
        if (!cim_is_integer(cimtype)) return r;
        i64 x = vt == VT_I4 ? static_cast<i32>(m.read_u32(at + 8).value_or(0))
              : vt == VT_I2 ? static_cast<i16>(m.read_u16(at + 8).value_or(0))
                            : m.read_u8(at + 8).value_or(0);
        r.value = CimValue::integer(x);
        r.ok = true;
        return r;
    }
    default:
        return r;
    }
}

// --- snapshots -------------------------------------------------------------------

bool snapshot(ComCoreManager& mgr, Marshaler& m, std::u16string_view ns, WmiSnapshot& out) {
    const auto& provider = mgr.wmi_instances_provider();
    if (!provider) {
        unimplemented_once("no WMI instance source installed");
        return false;
    }
    return provider(m, ns, out);
}

// --- IUnknown --------------------------------------------------------------------

const Guid& own_iid(WmiInterface iface) {
    switch (iface) {
    case WmiInterface::WbemLocator: return kIidWbemLocator;
    case WmiInterface::WbemServices: return kIidWbemServices;
    case WmiInterface::EnumWbemClassObject: return kIidEnumWbemClassObject;
    case WmiInterface::WbemClassObject: return kIidWbemClassObject;
    case WmiInterface::WbemQualifierSet: return kIidWbemQualifierSet;
    default: return kIidClientSecurity;
    }
}

u32 add_ref_locked(WmiState& st, GuestAddr self) {
    Obj* o = find(st, self);
    return o ? ++o->refs : 0;
}

u32 release(ComCoreManager& mgr, Marshaler& m, WmiState& st) {
    const GuestAddr self = m.arg_ptr(0);
    GuestAddr free_self = 0, release_owner = 0, release_ftm = 0;
    u32 refs = 0;
    {
        std::lock_guard lock(st.mutex);
        Obj* o = find(st, self);
        if (o == nullptr) return 0;
        refs = o->refs > 0 ? --o->refs : 0;
        if (refs == 0) {
            if (o->iface == WmiInterface::ClientSecurity) release_owner = o->owner;
            release_ftm = o->ftm_inner;
            if (o->tear_off != 0) {
                if (Obj* t = find(st, o->tear_off)) t->owner = 0;
            }
            st.objects.erase(self);
            free_self = self;
        }
    }
    if (release_ftm != 0) mgr.guest_iunknown_release(m, release_ftm);
    if (free_self) mgr.co_task_mem_free_guest(free_self);
    if (release_owner != 0) {
        bool free_owner = false;
        {
            std::lock_guard lock(st.mutex);
            if (Obj* owner = find(st, release_owner)) {
                if (owner->tear_off == self) owner->tear_off = 0;
                if (owner->refs > 0 && --owner->refs == 0) {
                    st.objects.erase(release_owner);
                    free_owner = true;
                }
            }
        }
        if (free_owner) mgr.co_task_mem_free_guest(release_owner);
    }
    return refs;
}

u32 query_interface(ComCoreManager& mgr, Marshaler& m, WmiState& st, WmiInterface iface) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr ppv = m.arg_ptr(2);
    if (ppv == 0) return kE_POINTER;
    const auto iid = read_guid(m, m.arg_ptr(1));
    if (!iid) {
        (void)m.write_ptr(ppv, 0);
        return kE_INVALIDARG;
    }
    if (iface == WmiInterface::ClientSecurity) {
        GuestAddr owner = 0;
        {
            std::lock_guard lock(st.mutex);
            if (Obj* o = find(st, self)) owner = o->owner;
        }
        if (guid_equal(*iid, kIidClientSecurity)) {
            std::lock_guard lock(st.mutex);
            add_ref_locked(st, self);
            (void)m.write_ptr(ppv, self);
            return kS_OK;
        }
        if (owner == 0) {
            (void)m.write_ptr(ppv, 0);
            return kE_NOINTERFACE;
        }
        // Every other interface is the owner's (COM identity).
        WmiInterface owner_iface;
        {
            std::lock_guard lock(st.mutex);
            Obj* o = find(st, owner);
            if (o == nullptr) { (void)m.write_ptr(ppv, 0); return kE_NOINTERFACE; }
            owner_iface = o->iface;
        }
        if (!guid_equal(*iid, IID_IUNKNOWN) && !guid_equal(*iid, own_iid(owner_iface))) {
            (void)m.write_ptr(ppv, 0);
            return kE_NOINTERFACE;
        }
        std::lock_guard lock(st.mutex);
        add_ref_locked(st, owner);
        (void)m.write_ptr(ppv, owner);
        return kS_OK;
    }
    if (guid_equal(*iid, IID_IUNKNOWN) || guid_equal(*iid, own_iid(iface))) {
        std::lock_guard lock(st.mutex);
        add_ref_locked(st, self);
        (void)m.write_ptr(ppv, self);
        return kS_OK;
    }
    // A class object is free-threaded within the process (Windows 11 answers
    // IMarshal, tests/oracle_data/wmi_path_probe.expected): the IMarshal of
    // the free-threaded marshaler it aggregates.
    if (iface == WmiInterface::WbemClassObject && guid_equal(*iid, kIidMarshal)) {
        GuestAddr inner = 0;
        {
            std::lock_guard lock(st.mutex);
            Obj* o = find(st, self);
            if (o == nullptr) return kE_NOINTERFACE;
            inner = o->ftm_inner;
        }
        if (inner == 0) {
            inner = mgr.ftm_create_inner(m, self);
            if (inner == 0) {
                (void)m.write_ptr(ppv, 0);
                return kE_NOINTERFACE;
            }
            std::lock_guard lock(st.mutex);
            Obj* o = find(st, self);
            if (o != nullptr) o->ftm_inner = inner;
        }
        const u64 args[3] = {inner, m.arg_ptr(1), ppv};
        return mgr.call_guest_slot(m, inner, 0, args, 3);
    }
    const bool secured = iface == WmiInterface::WbemServices || iface == WmiInterface::EnumWbemClassObject;
    if (secured && guid_equal(*iid, kIidClientSecurity)) {
        GuestAddr existing = 0;
        std::shared_ptr<SecurityData> security;
        {
            std::lock_guard lock(st.mutex);
            Obj* o = find(st, self);
            if (o == nullptr) return kE_NOINTERFACE;
            existing = o->tear_off;
            security = o->security;
            if (existing != 0) {
                add_ref_locked(st, existing);
            }
        }
        if (existing != 0) {
            (void)m.write_ptr(ppv, existing);
            return kS_OK;
        }
        Obj t;
        t.iface = WmiInterface::ClientSecurity;
        t.owner = self;
        t.security = security;
        const GuestAddr tear = new_object(mgr, m, st, std::move(t));
        if (tear == 0) return kE_OUTOFMEMORY;
        {
            std::lock_guard lock(st.mutex);
            if (Obj* o = find(st, self)) { o->tear_off = tear; ++o->refs; }
        }
        (void)m.write_ptr(ppv, tear);
        return kS_OK;
    }
    (void)m.write_ptr(ppv, 0);
    return kE_NOINTERFACE;
}

// --- IWbemLocator / IWbemServices -----------------------------------------------------

/// The namespace a resource string names on this machine, or the failure.
u32 resolve_namespace(std::u16string text, const std::u16string& computer, std::u16string& ns) {
    for (auto& c : text) if (c == u'/') c = u'\\';
    if (text.size() >= 2 && text[0] == u'\\' && text[1] == u'\\') {
        const usize sep = text.find(u'\\', 2);
        if (sep == std::u16string::npos) return kWBEM_E_INVALID_NAMESPACE;
        const std::u16string server = text.substr(2, sep - 2);
        if (!(server == u"." || ascii_iequals(server, u"localhost") || ascii_iequals(server, computer) ||
              server == u"127.0.0.1" || server == u"::1")) {
            unimplemented_once("ConnectServer: remote server " + narrow(server));
            return kRPC_S_SERVER_UNAVAILABLE;
        }
        text = text.substr(sep + 1);
    }
    if (text.empty() || text.back() == u'\\' || !namespace_exists(text)) {
        return kWBEM_E_INVALID_NAMESPACE;
    }
    // The namespace's own spelling (__NAMESPACE reads "ROOT\CIMV2").
    if (ascii_iequals(text, u"ROOT")) ns = u"ROOT";
    else if (const auto classes = classes_in(text); !classes.empty()) ns = classes.front()->ns;
    else ns = text;
    return kS_OK;
}

u32 new_services(ComCoreManager& mgr, Marshaler& m, WmiState& st, std::u16string ns, GuestAddr out) {
    Obj s;
    s.iface = WmiInterface::WbemServices;
    s.ns = std::move(ns);
    s.security = std::make_shared<SecurityData>();
    return hand_out(mgr, m, st, std::move(s), out);
}

std::u16string computer_name(ComCoreManager& mgr, Marshaler& m) {
    WmiSnapshot snap;
    if (snapshot(mgr, m, u"ROOT", snap)) return snap.server;
    return {};
}

u32 connect_server(ComCoreManager& mgr, Marshaler& m, WmiState& st) {
    const GuestAddr resource = m.arg_ptr(1);
    const GuestAddr user = m.arg_ptr(2);
    const GuestAddr password = m.arg_ptr(3);
    const GuestAddr locale = m.arg_ptr(4);
    const u32 flags = static_cast<u32>(m.arg(5));
    const GuestAddr authority = m.arg_ptr(6);
    const GuestAddr out = m.arg_ptr(8);
    if (resource == 0 || out == 0) return kWBEM_E_INVALID_PARAMETER;
    if ((flags & ~kFLAG_CONNECT_USE_MAX_WAIT) != 0) return kWBEM_E_INVALID_PARAMETER;
    if (locale != 0) {
        // Learn ConnectServer: "MS_xxx", xxx the hexadecimal LCID.
        const auto text = guest_text::read_u16z(m.memory(), locale, kWmiText).value_or(u"");
        if (!text.empty()) {
            bool ok = text.size() > 3 && (text[0] == u'M' || text[0] == u'm') &&
                      (text[1] == u'S' || text[1] == u's') && text[2] == u'_';
            for (usize i = 3; ok && i < text.size(); ++i) {
                const char16_t c = text[i];
                ok = (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f') || (c >= u'A' && c <= u'F');
            }
            if (!ok) return kWBEM_E_INVALID_PARAMETER;
        }
    }
    const auto text = guest_text::read_u16z(m.memory(), resource, kWmiText);
    if (!text) return kWBEM_E_INVALID_PARAMETER;
    std::u16string ns;
    const u32 hr = resolve_namespace(*text, computer_name(mgr, m), ns);
    if (hr != kS_OK) return hr;
    // Learn ConnectServer: user credentials cannot be used for a local connection.
    const bool has_credentials = (user != 0 && !guest_text::read_u16z(m.memory(), user, kWmiText).value_or(u"").empty()) ||
                                 (password != 0 && !guest_text::read_u16z(m.memory(), password, kWmiText).value_or(u"").empty()) ||
                                 (authority != 0 && !guest_text::read_u16z(m.memory(), authority, kWmiText).value_or(u"").empty());
    if (has_credentials) return kWBEM_E_LOCAL_CREDENTIALS;
    return new_services(mgr, m, st, std::move(ns), out);
}

u32 new_enum(ComCoreManager& mgr, Marshaler& m, WmiState& st, std::shared_ptr<EnumData> data,
             std::shared_ptr<SecurityData> security, GuestAddr out) {
    Obj e;
    e.iface = WmiInterface::EnumWbemClassObject;
    e.enumeration = std::move(data);
    e.security = security ? std::make_shared<SecurityData>(*security) : std::make_shared<SecurityData>();
    return hand_out(mgr, m, st, std::move(e), out);
}

u32 new_class_object(ComCoreManager& mgr, Marshaler& m, WmiState& st, WmiObject obj, GuestAddr out) {
    Obj o;
    o.iface = WmiInterface::WbemClassObject;
    o.object = std::make_shared<ObjectData>();
    o.object->obj = std::move(obj);
    return hand_out(mgr, m, st, std::move(o), out);
}

struct ServicesView {
    std::u16string ns;
    std::shared_ptr<SecurityData> security;
};
std::optional<ServicesView> services_of(WmiState& st, GuestAddr self) {
    std::lock_guard lock(st.mutex);
    Obj* o = find(st, self);
    if (o == nullptr) return std::nullopt;
    return ServicesView{o->ns, o->security};
}

/// Run @p query and hand out an enumerator (ExecQuery and CreateInstanceEnum).
u32 query_to_enum(ComCoreManager& mgr, Marshaler& m, WmiState& st, const ServicesView& sv,
                  const WqlParseResult& parsed, u32 flags, GuestAddr out) {
    auto data = std::make_shared<EnumData>();
    data->forward_only = (flags & kFLAG_FORWARD_ONLY) != 0;
    data->ns = sv.ns;
    u32 hr = parsed.hr;
    if (hr == kWBEM_E_NOT_SUPPORTED) {
        unimplemented_once("ExecQuery: " + parsed.unimplemented);
    } else if (hr == kWBEM_E_INVALID_CLASS) {
        unimplemented_once("ExecQuery: class " + narrow(parsed.query.from) +
                           " (not one of the classes Vitreo models in " + narrow(sv.ns) + ")");
    }
    if (hr == kS_OK) {
        const std::u16string& from = parsed.query.kind == WqlQuery::Kind::Select
                                         ? parsed.query.from : parsed.query.source.class_name;
        for (const auto* cls : classes_in(sv.ns)) {
            if (wmi_class_unmodeled(cls->name) &&
                (class_is_a(*cls, from) || parsed.query.kind != WqlQuery::Kind::Select)) {
                unimplemented_once(std::string("instances of ") + narrow(cls->name) +
                                   " (queries find none)");
            }
            if (const auto missing = wmi_class_null_properties(cls->name);
                !missing.empty() && ascii_iequals(cls->name, from)) {
                unimplemented_once(narrow(cls->name) + ": " + std::string(missing) + " (NULL)");
            }
        }
        WmiSnapshot snap;
        if (!snapshot(mgr, m, sv.ns, snap)) {
            hr = kWBEM_E_FAILED;
        } else {
            auto result = run_wql(parsed.query, sv.ns, snap.instances, snap.server);
            hr = result.hr;
            data->rows = std::move(result.objects);
        }
    }
    if (hr != kS_OK) {
        if ((flags & kFLAG_RETURN_IMMEDIATELY) == 0) return hr;
        data->deferred_hr = hr;
        data->rows.clear();
    }
    return new_enum(mgr, m, st, std::move(data), sv.security, out);
}

u32 check_query_flags(u32 flags) {
    const u32 allowed = kFLAG_RETURN_IMMEDIATELY | kFLAG_FORWARD_ONLY | kFLAG_ENSURE_LOCATABLE |
                        kFLAG_DIRECT_READ | kFLAG_USE_AMENDED_QUALIFIERS | kFLAG_PROTOTYPE;
    if ((flags & ~allowed) != 0) return kWBEM_E_INVALID_PARAMETER;
    if ((flags & kFLAG_PROTOTYPE) != 0) {
        unimplemented_once("ExecQuery: WBEM_FLAG_PROTOTYPE");
        return kWBEM_E_NOT_SUPPORTED;
    }
    if ((flags & kFLAG_USE_AMENDED_QUALIFIERS) != 0) {
        unimplemented_once("WBEM_FLAG_USE_AMENDED_QUALIFIERS (localized qualifiers)");
        return kWBEM_E_NOT_SUPPORTED;
    }
    return kS_OK;
}

u32 exec_query(ComCoreManager& mgr, Marshaler& m, WmiState& st) {
    const auto sv = services_of(st, m.arg_ptr(0));
    if (!sv) return kWBEM_E_FAILED;
    const GuestAddr lang = m.arg_ptr(1);
    const GuestAddr query = m.arg_ptr(2);
    const u32 flags = static_cast<u32>(m.arg(3));
    const GuestAddr out = m.arg_ptr(5);
    if (lang == 0 || query == 0 || out == 0) return kWBEM_E_INVALID_PARAMETER;
    const auto language = guest_text::read_u16z(m.memory(), lang, kWmiText);
    const auto text = guest_text::read_u16z(m.memory(), query, kWmiText);
    if (!language || !text || text->empty()) return kWBEM_E_INVALID_PARAMETER;
    if (!ascii_iequals(*language, u"WQL")) return kWBEM_E_INVALID_QUERY_TYPE;
    if (const u32 hr = check_query_flags(flags); hr != kS_OK) return hr;
    const auto parsed = parse_wql(*text, sv->ns);
    return query_to_enum(mgr, m, st, *sv, parsed, flags, out);
}

u32 create_instance_enum(ComCoreManager& mgr, Marshaler& m, WmiState& st) {
    const auto sv = services_of(st, m.arg_ptr(0));
    if (!sv) return kWBEM_E_FAILED;
    const auto cls = guest_text::read_u16z(m.memory(), m.arg_ptr(1), kWmiText);
    const u32 flags = static_cast<u32>(m.arg(2));
    const GuestAddr out = m.arg_ptr(4);
    if (!cls || cls->empty() || out == 0) return kWBEM_E_INVALID_PARAMETER;
    if (const u32 hr = check_query_flags(flags & ~kFLAG_SHALLOW); hr != kS_OK) return hr;
    WqlParseResult parsed;
    parsed.query.from = *cls;
    const WmiClassSpec* spec = find_class(sv->ns, *cls);
    if (spec == nullptr) {
        parsed.hr = kWBEM_E_INVALID_CLASS;
        return query_to_enum(mgr, m, st, *sv, parsed, flags, out);
    }
    if ((flags & kFLAG_SHALLOW) == 0) return query_to_enum(mgr, m, st, *sv, parsed, flags, out);
    // Shallow: the class's own instances only.
    auto data = std::make_shared<EnumData>();
    data->forward_only = (flags & kFLAG_FORWARD_ONLY) != 0;
    WmiSnapshot snap;
    if (!snapshot(mgr, m, sv->ns, snap)) return kWBEM_E_FAILED;
    for (const auto& inst : snap.instances) {
        if (inst.cls == spec) data->rows.push_back(object_from_instance(inst, snap.server));
    }
    return new_enum(mgr, m, st, std::move(data), sv->security, out);
}

u32 get_object(ComCoreManager& mgr, Marshaler& m, WmiState& st) {
    const auto sv = services_of(st, m.arg_ptr(0));
    if (!sv) return kWBEM_E_FAILED;
    const GuestAddr path_ptr = m.arg_ptr(1);
    const u32 flags = static_cast<u32>(m.arg(2));
    const GuestAddr out = m.arg_ptr(4);
    const GuestAddr call_result = m.arg_ptr(5);
    if ((flags & kFLAG_RETURN_IMMEDIATELY) != 0) {
        unimplemented_once("GetObject: WBEM_FLAG_RETURN_IMMEDIATELY (IWbemCallResult)");
        return kWBEM_E_NOT_SUPPORTED;
    }
    if (call_result != 0) (void)m.write_ptr(call_result, 0);
    if (out == 0) return kWBEM_E_INVALID_PARAMETER;
    const auto text = path_ptr != 0 ? guest_text::read_u16z(m.memory(), path_ptr, kWmiText) : std::optional<std::u16string>(u"");
    WmiSnapshot snap;
    if (!snapshot(mgr, m, sv->ns, snap)) return kWBEM_E_FAILED;
    if (!text || text->empty()) {
        WmiObject empty;
        empty.is_class = true;
        empty.full = false;
        empty.locatable = false;
        return new_class_object(mgr, m, st, std::move(empty), out);
    }
    const auto path = parse_object_path(*text);
    if (!path) return kWBEM_E_INVALID_PARAMETER;
    if (!path->ns.empty()) {
        std::u16string ns;
        if (resolve_namespace(u"\\\\.\\" + path->ns, snap.server, ns) != kS_OK || !ascii_iequals(ns, sv->ns)) {
            unimplemented_once("GetObject: a path into another namespace");
            return kWBEM_E_NOT_SUPPORTED;
        }
    }
    const WmiClassSpec* spec = find_class(sv->ns, path->class_name);
    if (spec == nullptr) return kWBEM_E_NOT_FOUND;
    if (path->keys.empty() && !path->singleton) {
        return new_class_object(mgr, m, st, class_object(*spec, snap.server), out);
    }
    const WmiInstance* inst = resolve_path(*path, snap.instances);
    if (inst == nullptr) return kWBEM_E_NOT_FOUND;
    return new_class_object(mgr, m, st, object_from_instance(*inst, snap.server), out);
}

u32 open_namespace(ComCoreManager& mgr, Marshaler& m, WmiState& st) {
    const auto sv = services_of(st, m.arg_ptr(0));
    if (!sv) return kWBEM_E_FAILED;
    const auto rel = guest_text::read_u16z(m.memory(), m.arg_ptr(1), kWmiText);
    const u32 flags = static_cast<u32>(m.arg(2));
    const GuestAddr out = m.arg_ptr(4);
    const GuestAddr result = m.arg_ptr(5);
    if (result != 0) (void)m.write_ptr(result, 0);
    if (!rel || rel->empty() || out == 0) return kWBEM_E_INVALID_PARAMETER;
    if (flags != 0) {
        if ((flags & kFLAG_RETURN_IMMEDIATELY) != 0) {
            unimplemented_once("OpenNamespace: WBEM_FLAG_RETURN_IMMEDIATELY");
            return kWBEM_E_NOT_SUPPORTED;
        }
        return kWBEM_E_INVALID_PARAMETER;
    }
    std::u16string ns;
    const u32 hr = resolve_namespace(sv->ns + u"\\" + *rel, u"", ns);
    if (hr != kS_OK) return hr;
    return new_services(mgr, m, st, std::move(ns), out);
}

u32 services_method(ComCoreManager& mgr, Marshaler& m, WmiState& st, u32 slot) {
    switch (slot) {
    case 3: return open_namespace(mgr, m, st);
    case 6: return get_object(mgr, m, st);
    case 18: return create_instance_enum(mgr, m, st);
    case 20: return exec_query(mgr, m, st);
    case 4:  // CancelAsyncCall: no asynchronous call can be outstanding.
        return m.arg_ptr(1) == 0 ? kWBEM_E_INVALID_PARAMETER : kWBEM_E_NOT_FOUND;
    default: break;
    }
    static constexpr const char* names[] = {
        "", "", "", "", "", "QueryObjectSink", "", "GetObjectAsync", "PutClass", "PutClassAsync",
        "DeleteClass", "DeleteClassAsync", "CreateClassEnum", "CreateClassEnumAsync",
        "PutInstance", "PutInstanceAsync", "DeleteInstance", "DeleteInstanceAsync", "",
        "CreateInstanceEnumAsync", "", "ExecQueryAsync", "ExecNotificationQuery",
        "ExecNotificationQueryAsync", "ExecMethod", "ExecMethodAsync"};
    if (slot < std::size(names)) unimplemented_once(std::string("IWbemServices::") + names[slot]);
    // Output pointers a synchronous caller passes are left NULL.
    if (slot == 12 || slot == 22) { if (const GuestAddr p = m.arg_ptr(slot == 12 ? 4 : 5)) (void)m.write_ptr(p, 0); }
    if (slot == 24) {
        if (const GuestAddr p = m.arg_ptr(6)) (void)m.write_ptr(p, 0);
        if (const GuestAddr p = m.arg_ptr(7)) (void)m.write_ptr(p, 0);
    }
    return kWBEM_E_NOT_SUPPORTED;
}

// --- IEnumWbemClassObject -----------------------------------------------------------

std::shared_ptr<EnumData> enum_of(WmiState& st, GuestAddr self, std::shared_ptr<SecurityData>* sec = nullptr) {
    std::lock_guard lock(st.mutex);
    Obj* o = find(st, self);
    if (o == nullptr) return nullptr;
    if (sec) *sec = o->security;
    return o->enumeration;
}

u32 enum_next(ComCoreManager& mgr, Marshaler& m, WmiState& st) {
    auto e = enum_of(st, m.arg_ptr(0));
    if (!e) return kWBEM_E_FAILED;
    const i32 timeout = static_cast<i32>(m.arg(1));
    const u32 count = static_cast<u32>(m.arg(2));
    const GuestAddr array = m.arg_ptr(3);
    const GuestAddr returned = m.arg_ptr(4);
    if (array == 0 || returned == 0) return kWBEM_E_INVALID_PARAMETER;
    if (timeout < 0 && timeout != kWBEM_INFINITE) return kWBEM_E_INVALID_PARAMETER;
    std::vector<WmiObject> batch;
    u32 deferred = kS_OK;
    {
        std::lock_guard lock(st.mutex);
        if (e->deferred_hr != kS_OK) {
            deferred = e->deferred_hr;
        } else {
            while (batch.size() < count && e->pos < e->rows.size()) batch.push_back(e->rows[e->pos++]);
        }
    }
    if (deferred != kS_OK) {
        (void)m.write_u32(returned, 0);
        return deferred;
    }
    const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;
    u32 n = 0;
    for (auto& obj : batch) {
        if (new_class_object(mgr, m, st, std::move(obj), array + n * ptr) != kS_OK) break;
        ++n;
    }
    if (n < count && n > 0) {
        for (u32 i = n; i < count; ++i) (void)m.write_ptr(array + i * ptr, 0);
    }
    (void)m.write_u32(returned, n);
    if (count == 0) return kS_OK;
    return n == count ? kS_OK : kWBEM_S_FALSE;
}

u32 enum_method(ComCoreManager& mgr, Marshaler& m, WmiState& st, u32 slot) {
    std::shared_ptr<SecurityData> sec;
    auto e = enum_of(st, m.arg_ptr(0), &sec);
    if (!e) return kWBEM_E_FAILED;
    switch (slot) {
    case 3: {  // Reset
        std::lock_guard lock(st.mutex);
        if (e->forward_only) return kWBEM_E_INVALID_OPERATION;
        e->pos = 0;
        return kS_OK;
    }
    case 4: return enum_next(mgr, m, st);
    case 5:  // NextAsync
        unimplemented_once("IEnumWbemClassObject::NextAsync");
        return kWBEM_E_NOT_SUPPORTED;
    case 6: {  // Clone
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return kWBEM_E_INVALID_PARAMETER;
        std::shared_ptr<EnumData> copy;
        {
            std::lock_guard lock(st.mutex);
            if (e->forward_only) {
                (void)m.write_ptr(out, 0);
                return kWBEM_E_INVALID_OPERATION;
            }
            copy = std::make_shared<EnumData>(*e);
        }
        return new_enum(mgr, m, st, std::move(copy), sec, out);
    }
    case 7: {  // Skip(lTimeout, nCount)
        const i32 timeout = static_cast<i32>(m.arg(1));
        const u32 count = static_cast<u32>(m.arg(2));
        if (timeout < 0 && timeout != kWBEM_INFINITE) return kWBEM_E_INVALID_PARAMETER;
        std::lock_guard lock(st.mutex);
        if (e->deferred_hr != kS_OK) return e->deferred_hr;
        const usize left = e->rows.size() - e->pos;
        e->pos += std::min<usize>(left, count);
        return left >= count ? kS_OK : kWBEM_S_FALSE;
    }
    default:
        return kWBEM_E_NOT_SUPPORTED;
    }
}

// --- IWbemClassObject ---------------------------------------------------------------

std::shared_ptr<ObjectData> object_of(WmiState& st, GuestAddr self) {
    std::lock_guard lock(st.mutex);
    Obj* o = find(st, self);
    return o ? o->object : nullptr;
}

struct PropertyView {
    bool exists = false;
    std::optional<CimValue> value;
    u16 cimtype = 0;
    u32 flavor = 0;
    bool system = false;
    bool key = false;
    int index = -1;
};

PropertyView view(const WmiObject& obj, std::u16string_view name) {
    PropertyView v;
    if (is_system_property(name)) {
        v.exists = true;
        v.system = true;
        v.value = system_value(obj, name);
        v.cimtype = system_cimtype(name);
        v.flavor = kFLAVOR_SYSTEM;
        return v;
    }
    if (obj.cls == nullptr) return v;
    const int i = find_property(*obj.cls, name);
    if (i < 0 || !obj.present[static_cast<usize>(i)]) return v;
    const auto& spec = obj.cls->props[static_cast<usize>(i)];
    v.exists = true;
    v.index = i;
    v.value = obj.values[static_cast<usize>(i)];
    v.cimtype = spec.cimtype;
    v.key = spec.key;
    if (obj.is_class) v.flavor = spec.local ? kFLAVOR_LOCAL : kFLAVOR_PROPAGATED;
    else v.flavor = v.value ? kFLAVOR_LOCAL : kFLAVOR_PROPAGATED;
    return v;
}

std::u16string canonical_name(const WmiObject& obj, std::u16string_view name) {
    for (auto s : kSystemProperties) if (ascii_iequals(s, name)) return std::u16string(s);
    if (obj.cls) {
        const int i = find_property(*obj.cls, name);
        if (i >= 0) return obj.cls->props[static_cast<usize>(i)].name;
    }
    return std::u16string(name);
}

/// Property names that pass an origin filter (WBEM_CONDITION_FLAG_TYPE), in
/// GetNames order.
std::optional<std::vector<std::u16string>> filtered_names(const WmiObject& obj, u32 origin) {
    std::vector<std::u16string> out;
    const bool want_system = origin == 0 || origin == kSYSTEM_ONLY;
    const bool want_props = origin != kSYSTEM_ONLY;
    if (origin != 0 && origin != kKEYS_ONLY && origin != kREFS_ONLY && origin != kLOCAL_ONLY &&
        origin != kPROPAGATED_ONLY && origin != kSYSTEM_ONLY && origin != kNONSYSTEM_ONLY) {
        return std::nullopt;
    }
    if (want_system) for (auto s : kSystemProperties) out.emplace_back(s);
    if (want_props && obj.cls != nullptr) {
        for (u32 i = 0; i < obj.cls->prop_count; ++i) {
            if (!obj.present[i]) continue;
            const auto pv = view(obj, obj.cls->props[i].name);
            if (origin == kKEYS_ONLY && !pv.key) continue;
            if (origin == kREFS_ONLY && pv.cimtype != CIM_REFERENCE) continue;
            if (origin == kLOCAL_ONLY && pv.flavor != kFLAVOR_LOCAL) continue;
            if (origin == kPROPAGATED_ONLY && pv.flavor != kFLAVOR_PROPAGATED) continue;
            out.emplace_back(obj.cls->props[i].name);
        }
    }
    return out;
}

/// The qualifiers Vitreo models on a property: "key" (when it is one) and
/// "CIMTYPE" (its type name, Learn "Standard Qualifiers").
std::vector<std::pair<std::u16string, CimValue>> property_qualifiers(const PropertyView& pv) {
    std::vector<std::pair<std::u16string, CimValue>> q;
    static const std::pair<u16, const char16_t*> names[] = {
        {CIM_SINT8, u"sint8"}, {CIM_UINT8, u"uint8"}, {CIM_SINT16, u"sint16"}, {CIM_UINT16, u"uint16"},
        {CIM_SINT32, u"sint32"}, {CIM_UINT32, u"uint32"}, {CIM_SINT64, u"sint64"}, {CIM_UINT64, u"uint64"},
        {CIM_REAL32, u"real32"}, {CIM_REAL64, u"real64"}, {CIM_BOOLEAN, u"boolean"}, {CIM_STRING, u"string"},
        {CIM_DATETIME, u"datetime"}, {CIM_REFERENCE, u"ref"}, {CIM_CHAR16, u"char16"}, {CIM_OBJECT, u"object"}};
    for (const auto& [t, n] : names) {
        if ((pv.cimtype & ~CIM_FLAG_ARRAY) == t) q.emplace_back(u"CIMTYPE", CimValue::string(n));
    }
    if (pv.key) q.emplace_back(u"key", CimValue::boolean(true));
    return q;
}

u32 object_get(ComCoreManager& mgr, Marshaler& m, WmiState& st, const std::shared_ptr<ObjectData>& od) {
    const GuestAddr name_ptr = m.arg_ptr(1);
    const u32 flags = static_cast<u32>(m.arg(2));
    const GuestAddr pval = m.arg_ptr(3);
    const GuestAddr ptype = m.arg_ptr(4);
    const GuestAddr pflavor = m.arg_ptr(5);
    if (name_ptr == 0 || flags != 0) return kWBEM_E_INVALID_PARAMETER;
    const auto name = guest_text::read_u16z(m.memory(), name_ptr, kWmiText);
    if (!name) return kWBEM_E_INVALID_PARAMETER;
    PropertyView pv;
    {
        std::lock_guard lock(st.mutex);
        pv = view(od->obj, *name);
    }
    if (!pv.exists) return kWBEM_E_NOT_FOUND;
    if (pval != 0) {
        if (const u32 hr = write_variant(mgr, m, pval, pv.value, pv.cimtype); hr != kS_OK) return hr;
    }
    if (ptype != 0) (void)m.write_u32(ptype, pv.cimtype);
    if (pflavor != 0) (void)m.write_u32(pflavor, pv.flavor);
    return kS_OK;
}

u32 object_put(ComCoreManager& mgr, Marshaler& m, WmiState& st, const std::shared_ptr<ObjectData>& od) {
    const auto name = guest_text::read_u16z(m.memory(), m.arg_ptr(1), kWmiText);
    const u32 flags = static_cast<u32>(m.arg(2));
    const GuestAddr pval = m.arg_ptr(3);
    const u32 type = static_cast<u32>(m.arg(4));
    if (!name || name->empty()) return kWBEM_E_INVALID_PARAMETER;
    if (flags != 0) return kWBEM_E_INVALID_PARAMETER;
    std::lock_guard lock(st.mutex);
    WmiObject& obj = od->obj;
    if (is_system_property(*name)) return kWBEM_E_SYSTEM_PROPERTY;
    const PropertyView pv = view(obj, *name);
    if (!pv.exists) {
        if (obj.is_class) {
            unimplemented_once("IWbemClassObject::Put: adding a property to a class");
            return kWBEM_E_NOT_SUPPORTED;
        }
        return kWBEM_E_NOT_FOUND;
    }
    if (type != 0 && type != pv.cimtype) return kWBEM_E_TYPE_MISMATCH;
    const auto read = read_variant(mgr, m, pval, pv.cimtype);
    if (!read.ok) return kWBEM_E_TYPE_MISMATCH;
    obj.values[static_cast<usize>(pv.index)] = read.value;
    return kS_OK;
}

u32 object_get_names(ComCoreManager& mgr, Marshaler& m, WmiState& st, const std::shared_ptr<ObjectData>& od) {
    const GuestAddr qual = m.arg_ptr(1);
    const u32 flags = static_cast<u32>(m.arg(2));
    const GuestAddr out = m.arg_ptr(4);
    if (out == 0) return kWBEM_E_INVALID_PARAMETER;
    const u32 condition = flags & 0x3;
    const u32 origin = flags & ~0x3u;
    std::optional<std::vector<std::u16string>> names;
    {
        std::lock_guard lock(st.mutex);
        names = filtered_names(od->obj, origin);
        if (names && condition != 0) {
            if (qual == 0) return kWBEM_E_INVALID_PARAMETER;
            const auto qname = guest_text::read_u16z(m.memory(), qual, kWmiText).value_or(u"");
            if (condition == kONLY_IF_IDENTICAL) {
                unimplemented_once("IWbemClassObject::GetNames: WBEM_FLAG_ONLY_IF_IDENTICAL");
                return kWBEM_E_NOT_SUPPORTED;
            }
            std::vector<std::u16string> kept;
            for (const auto& n : *names) {
                const auto quals = property_qualifiers(view(od->obj, n));
                const bool has = std::any_of(quals.begin(), quals.end(),
                                             [&](const auto& q) { return ascii_iequals(q.first, qname); });
                if ((condition == kONLY_IF_TRUE) == has) kept.push_back(n);
            }
            if (!ascii_iequals(qname, u"key") && !ascii_iequals(qname, u"CIMTYPE")) {
                unimplemented_once("IWbemClassObject::GetNames: qualifier " + narrow(qname));
                return kWBEM_E_NOT_SUPPORTED;
            }
            names = std::move(kept);
        }
    }
    if (!names) return kWBEM_E_INVALID_PARAMETER;
    const GuestAddr psa = bstr_array(mgr, m, *names);
    if (psa == 0) return kWBEM_E_OUT_OF_MEMORY;
    (void)m.write_ptr(out, psa);
    return kS_OK;
}

u32 object_method(ComCoreManager& mgr, Marshaler& m, WmiState& st, u32 slot) {
    const GuestAddr self = m.arg_ptr(0);
    auto od = object_of(st, self);
    if (!od) return kWBEM_E_FAILED;
    switch (slot) {
    case 3: {  // GetQualifierSet (class qualifiers)
        unimplemented_once("IWbemClassObject::GetQualifierSet (class qualifiers)");
        if (const GuestAddr p = m.arg_ptr(1)) (void)m.write_ptr(p, 0);
        return kWBEM_E_NOT_SUPPORTED;
    }
    case 4: return object_get(mgr, m, st, od);
    case 5: return object_put(mgr, m, st, od);
    case 6: {  // Delete(name): an instance property returns to its class default (NULL).
        const auto name = guest_text::read_u16z(m.memory(), m.arg_ptr(1), kWmiText);
        if (!name) return kWBEM_E_INVALID_PARAMETER;
        std::lock_guard lock(st.mutex);
        if (is_system_property(*name)) return kWBEM_E_INVALID_PARAMETER;
        const PropertyView pv = view(od->obj, *name);
        if (!pv.exists) return kWBEM_E_NOT_FOUND;
        if (od->obj.is_class) {
            unimplemented_once("IWbemClassObject::Delete on a class");
            return kWBEM_E_NOT_SUPPORTED;
        }
        od->obj.values[static_cast<usize>(pv.index)].reset();
        return kWBEM_S_RESET_TO_DEFAULT;
    }
    case 7: return object_get_names(mgr, m, st, od);
    case 8: {  // BeginEnumeration(lEnumFlags)
        const u32 flags = static_cast<u32>(m.arg(1));
        std::lock_guard lock(st.mutex);
        auto names = filtered_names(od->obj, flags);
        if (!names) return kWBEM_E_INVALID_PARAMETER;
        // Next yields the system properties last-to-first, then the rest.
        auto first_prop = std::find_if(names->begin(), names->end(),
                                       [](const auto& n) { return !is_system_property(n); });
        std::reverse(names->begin(), first_prop);
        od->enum_names = std::move(*names);
        od->enum_pos = 0;
        od->enumerating = true;
        return kS_OK;
    }
    case 9: {  // Next(lFlags, strName, pVal, pType, plFlavor)
        const u32 flags = static_cast<u32>(m.arg(1));
        const GuestAddr name_out = m.arg_ptr(2);
        const GuestAddr pval = m.arg_ptr(3);
        const GuestAddr ptype = m.arg_ptr(4);
        const GuestAddr pflavor = m.arg_ptr(5);
        if (flags != 0) return kWBEM_E_INVALID_PARAMETER;
        std::u16string name;
        PropertyView pv;
        {
            std::lock_guard lock(st.mutex);
            if (!od->enumerating) return kWBEM_E_UNEXPECTED;
            if (od->enum_pos >= od->enum_names.size()) return kWBEM_S_NO_MORE_DATA;
            name = od->enum_names[od->enum_pos++];
            pv = view(od->obj, name);
        }
        if (name_out != 0) {
            const GuestAddr b = mgr.allocate_bstr(m, name);
            if (b == 0) return kWBEM_E_OUT_OF_MEMORY;
            (void)m.write_ptr(name_out, b);
        }
        if (pval != 0) {
            if (const u32 hr = write_variant(mgr, m, pval, pv.value, pv.cimtype); hr != kS_OK) return hr;
        }
        if (ptype != 0) (void)m.write_u32(ptype, pv.cimtype);
        if (pflavor != 0) (void)m.write_u32(pflavor, pv.flavor);
        return kS_OK;
    }
    case 10: {  // EndEnumeration
        std::lock_guard lock(st.mutex);
        od->enumerating = false;
        od->enum_names.clear();
        return kS_OK;
    }
    case 11: {  // GetPropertyQualifierSet(name, ppQualSet)
        const auto name = guest_text::read_u16z(m.memory(), m.arg_ptr(1), kWmiText);
        const GuestAddr out = m.arg_ptr(2);
        if (!name || out == 0) return kWBEM_E_INVALID_PARAMETER;
        PropertyView pv;
        {
            std::lock_guard lock(st.mutex);
            pv = view(od->obj, *name);
        }
        if (!pv.exists) return kWBEM_E_NOT_FOUND;
        if (pv.system) return kWBEM_E_SYSTEM_PROPERTY;
        Obj q;
        q.iface = WmiInterface::WbemQualifierSet;
        q.qualifiers = std::make_shared<QualifierData>();
        q.qualifiers->items = property_qualifiers(pv);
        return hand_out(mgr, m, st, std::move(q), out);
    }
    case 12: {  // Clone
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return kWBEM_E_INVALID_PARAMETER;
        WmiObject copy;
        {
            std::lock_guard lock(st.mutex);
            copy = od->obj;
        }
        return new_class_object(mgr, m, st, std::move(copy), out);
    }
    case 13: {  // GetObjectText(lFlags, pstrObjectText)
        const u32 flags = static_cast<u32>(m.arg(1));
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return kWBEM_E_INVALID_PARAMETER;
        if (flags != 0) {
            unimplemented_once("IWbemClassObject::GetObjectText: WBEM_FLAG_NO_FLAVORS");
            return kWBEM_E_NOT_SUPPORTED;
        }
        std::u16string text;
        {
            std::lock_guard lock(st.mutex);
            if (od->obj.is_class) {
                unimplemented_once("IWbemClassObject::GetObjectText of a class (qualifiers are not modeled)");
                return kWBEM_E_NOT_SUPPORTED;
            }
            text = object_text(od->obj);
        }
        const GuestAddr b = mgr.allocate_bstr(m, text);
        if (b == 0) return kWBEM_E_OUT_OF_MEMORY;
        (void)m.write_ptr(out, b);
        return kS_OK;
    }
    case 15: {  // SpawnInstance(lFlags, ppNewInstance)
        const u32 flags = static_cast<u32>(m.arg(1));
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0 || flags != 0) return kWBEM_E_INVALID_PARAMETER;
        WmiObject inst;
        {
            std::lock_guard lock(st.mutex);
            if (!od->obj.is_class || od->obj.cls == nullptr) return kWBEM_E_INVALID_OPERATION;
            inst = od->obj;
        }
        inst.is_class = false;
        std::fill(inst.values.begin(), inst.values.end(), std::nullopt);
        return new_class_object(mgr, m, st, std::move(inst), out);
    }
    case 16: {  // CompareTo(lFlags, pCompareTo)
        const u32 flags = static_cast<u32>(m.arg(1));
        const GuestAddr other = m.arg_ptr(2);
        if (other == 0) return kWBEM_E_INVALID_PARAMETER;
        // WBEM_COMPARISON_INCLUDE_ALL 0, or the ignore flags (qualifiers,
        // origin, defaults, class, case, flavor) -- qualifiers are not
        // modeled, so the ignore-qualifier flags change nothing.
        if ((flags & ~0x3Fu) != 0) return kWBEM_E_INVALID_PARAMETER;
        auto theirs = object_of(st, other);
        if (!theirs) {
            unimplemented_once("IWbemClassObject::CompareTo with a foreign object");
            return kWBEM_E_NOT_SUPPORTED;
        }
        std::lock_guard lock(st.mutex);
        const WmiObject& a = od->obj;
        const WmiObject& b = theirs->obj;
        const bool ignore_case = (flags & 0x10) != 0;
        bool same = a.cls == b.cls && a.is_class == b.is_class && a.present == b.present;
        for (usize i = 0; same && i < a.values.size(); ++i) {
            if (a.values[i].has_value() != b.values[i].has_value()) { same = false; break; }
            if (!a.values[i]) continue;
            const auto& x = a.values[i]->v;
            const auto& y = b.values[i]->v;
            if (ignore_case && std::holds_alternative<std::u16string>(x) && std::holds_alternative<std::u16string>(y)) {
                same = ascii_iequals(std::get<std::u16string>(x), std::get<std::u16string>(y));
            } else {
                same = x == y;
            }
        }
        return same ? kWBEM_S_SAME : kWBEM_S_DIFFERENT;
    }
    case 17: {  // GetPropertyOrigin(wszName, pstrClassName)
        const auto name = guest_text::read_u16z(m.memory(), m.arg_ptr(1), kWmiText);
        const GuestAddr out = m.arg_ptr(2);
        if (!name || out == 0) return kWBEM_E_INVALID_PARAMETER;
        PropertyView pv;
        const WmiClassSpec* cls = nullptr;
        {
            std::lock_guard lock(st.mutex);
            pv = view(od->obj, *name);
            cls = od->obj.cls;
        }
        if (!pv.exists) return kWBEM_E_NOT_FOUND;
        if (pv.system || cls == nullptr || !cls->props[static_cast<usize>(pv.index)].local) {
            unimplemented_once("IWbemClassObject::GetPropertyOrigin of an inherited property");
            return kWBEM_E_NOT_SUPPORTED;
        }
        const GuestAddr b = mgr.allocate_bstr(m, cls->name);
        if (b == 0) return kWBEM_E_OUT_OF_MEMORY;
        (void)m.write_ptr(out, b);
        return kS_OK;
    }
    case 18: {  // InheritsFrom(strAncestor)
        const auto name = guest_text::read_u16z(m.memory(), m.arg_ptr(1), kWmiText);
        if (!name) return kWBEM_E_INVALID_PARAMETER;
        std::lock_guard lock(st.mutex);
        const WmiClassSpec* cls = od->obj.cls;
        if (cls == nullptr) return kWBEM_S_FALSE;
        for (u32 i = 0; i < cls->derivation_count; ++i) {
            if (ascii_iequals(cls->derivation[i], *name)) return kS_OK;
        }
        return kWBEM_S_FALSE;
    }
    case 14: unimplemented_once("IWbemClassObject::SpawnDerivedClass"); break;
    case 19: unimplemented_once("IWbemClassObject::GetMethod"); break;
    case 20: unimplemented_once("IWbemClassObject::PutMethod"); break;
    case 21: unimplemented_once("IWbemClassObject::DeleteMethod"); break;
    case 22: unimplemented_once("IWbemClassObject::BeginMethodEnumeration"); break;
    case 23: unimplemented_once("IWbemClassObject::NextMethod"); break;
    case 24: unimplemented_once("IWbemClassObject::EndMethodEnumeration"); break;
    case 25: unimplemented_once("IWbemClassObject::GetMethodQualifierSet"); break;
    case 26: unimplemented_once("IWbemClassObject::GetMethodOrigin"); break;
    default: break;
    }
    if (slot == 14) { if (const GuestAddr p = m.arg_ptr(2)) (void)m.write_ptr(p, 0); }
    if (slot == 19) {
        if (const GuestAddr p = m.arg_ptr(3)) (void)m.write_ptr(p, 0);
        if (const GuestAddr p = m.arg_ptr(4)) (void)m.write_ptr(p, 0);
    }
    return kWBEM_E_NOT_SUPPORTED;
}

// --- IWbemQualifierSet ----------------------------------------------------------------

u32 qualifier_method(ComCoreManager& mgr, Marshaler& m, WmiState& st, u32 slot) {
    std::shared_ptr<QualifierData> q;
    {
        std::lock_guard lock(st.mutex);
        Obj* o = find(st, m.arg_ptr(0));
        if (o == nullptr) return kWBEM_E_FAILED;
        q = o->qualifiers;
    }
    // Every modeled qualifier propagates to instances and subclasses.
    constexpr u32 kFlavor = 0x1 | 0x2;  // WBEM_FLAVOR_FLAG_PROPAGATE_TO_INSTANCE | _TO_DERIVED_CLASS
    switch (slot) {
    case 3: {  // Get(wszName, lFlags, pVal, plFlavor)
        const auto name = guest_text::read_u16z(m.memory(), m.arg_ptr(1), kWmiText);
        const u32 flags = static_cast<u32>(m.arg(2));
        const GuestAddr pval = m.arg_ptr(3);
        const GuestAddr pflavor = m.arg_ptr(4);
        if (!name || flags != 0) return kWBEM_E_INVALID_PARAMETER;
        std::optional<CimValue> value;
        {
            std::lock_guard lock(st.mutex);
            for (const auto& [n, v] : q->items) if (ascii_iequals(n, *name)) value = v;
        }
        if (!value) {
            if (!ascii_iequals(*name, u"key") && !ascii_iequals(*name, u"CIMTYPE")) {
                unimplemented_once("IWbemQualifierSet::Get: qualifier " + narrow(*name));
            }
            return kWBEM_E_NOT_FOUND;
        }
        if (pval != 0) {
            const u16 t = std::holds_alternative<bool>(value->v) ? CIM_BOOLEAN : CIM_STRING;
            if (const u32 hr = write_variant(mgr, m, pval, value, t); hr != kS_OK) return hr;
        }
        if (pflavor != 0) (void)m.write_u32(pflavor, kFlavor);
        return kS_OK;
    }
    case 6: {  // GetNames(lFlags, pNames)
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return kWBEM_E_INVALID_PARAMETER;
        std::vector<std::u16string> names;
        {
            std::lock_guard lock(st.mutex);
            for (const auto& [n, v] : q->items) names.push_back(n);
        }
        const GuestAddr psa = bstr_array(mgr, m, names);
        if (psa == 0) return kWBEM_E_OUT_OF_MEMORY;
        (void)m.write_ptr(out, psa);
        return kS_OK;
    }
    case 7: {  // BeginEnumeration
        std::lock_guard lock(st.mutex);
        q->enumerating = true;
        q->enum_pos = 0;
        return kS_OK;
    }
    case 8: {  // Next(lFlags, pstrName, pVal, plFlavor)
        const GuestAddr name_out = m.arg_ptr(2);
        const GuestAddr pval = m.arg_ptr(3);
        const GuestAddr pflavor = m.arg_ptr(4);
        std::pair<std::u16string, CimValue> item;
        {
            std::lock_guard lock(st.mutex);
            if (!q->enumerating) return kWBEM_E_UNEXPECTED;
            if (q->enum_pos >= q->items.size()) return kWBEM_S_NO_MORE_DATA;
            item = q->items[q->enum_pos++];
        }
        if (name_out != 0) (void)m.write_ptr(name_out, mgr.allocate_bstr(m, item.first));
        if (pval != 0) {
            const u16 t = std::holds_alternative<bool>(item.second.v) ? CIM_BOOLEAN : CIM_STRING;
            (void)write_variant(mgr, m, pval, item.second, t);
        }
        if (pflavor != 0) (void)m.write_u32(pflavor, kFlavor);
        return kS_OK;
    }
    case 9: {
        std::lock_guard lock(st.mutex);
        q->enumerating = false;
        return kS_OK;
    }
    case 4: unimplemented_once("IWbemQualifierSet::Put"); return kWBEM_E_NOT_SUPPORTED;
    case 5: unimplemented_once("IWbemQualifierSet::Delete"); return kWBEM_E_NOT_SUPPORTED;
    default: return kWBEM_E_NOT_SUPPORTED;
    }
}

// --- IClientSecurity -------------------------------------------------------------------

u32 security_method(ComCoreManager& mgr, Marshaler& m, WmiState& st, u32 slot) {
    std::shared_ptr<SecurityData> sec;
    GuestAddr owner = 0;
    {
        std::lock_guard lock(st.mutex);
        Obj* o = find(st, m.arg_ptr(0));
        if (o == nullptr) return kE_INVALIDARG;
        sec = o->security;
        owner = o->owner;
    }
    if (m.arg_ptr(1) == 0) return kE_INVALIDARG;
    switch (slot) {
    case 3: {  // QueryBlanket
        std::lock_guard lock(st.mutex);
        if (const GuestAddr p = m.arg_ptr(2)) (void)m.write_u32(p, sec->authn);
        if (const GuestAddr p = m.arg_ptr(3)) (void)m.write_u32(p, sec->authz);
        if (const GuestAddr p = m.arg_ptr(4)) (void)m.write_ptr(p, 0);
        if (const GuestAddr p = m.arg_ptr(5)) (void)m.write_u32(p, sec->level);
        if (const GuestAddr p = m.arg_ptr(6)) (void)m.write_u32(p, sec->imp);
        if (const GuestAddr p = m.arg_ptr(7)) (void)m.write_ptr(p, 0);
        if (const GuestAddr p = m.arg_ptr(8)) (void)m.write_u32(p, sec->caps);
        return kS_OK;
    }
    case 4: {  // SetBlanket: a local in-process connection has no transport to secure.
        constexpr u32 kDEFAULT = 0xFFFFFFFFu;  // RPC_C_AUTHN_DEFAULT etc.
        std::lock_guard lock(st.mutex);
        if (u32 v = static_cast<u32>(m.arg(2)); v != kDEFAULT) sec->authn = v;
        if (u32 v = static_cast<u32>(m.arg(3)); v != kDEFAULT) sec->authz = v;
        if (u32 v = static_cast<u32>(m.arg(5)); v != 0) sec->level = v;
        if (u32 v = static_cast<u32>(m.arg(6)); v != 0) sec->imp = v;
        if (u32 v = static_cast<u32>(m.arg(8)); v != kDEFAULT) sec->caps = v;
        return kS_OK;
    }
    case 5: {  // CopyProxy(pProxy, ppCopy)
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return kE_INVALIDARG;
        Obj copy;
        {
            std::lock_guard lock(st.mutex);
            Obj* o = find(st, owner);
            if (o == nullptr) return kE_INVALIDARG;
            copy.iface = o->iface;
            copy.ns = o->ns;
            copy.security = std::make_shared<SecurityData>(*sec);
            if (o->enumeration) copy.enumeration = std::make_shared<EnumData>(*o->enumeration);
        }
        const u32 hr = hand_out(mgr, m, st, std::move(copy), out);
        return hr == kWBEM_E_OUT_OF_MEMORY ? kE_OUTOFMEMORY : hr;
    }
    default:
        return kE_INVALIDARG;
    }
}

} // namespace

bool is_wbem_locator_class(const Guid& clsid) noexcept {
    constexpr Guid kAdministrative{0xCB8555CCu, 0x9128u, 0x11D1u, {0xAD, 0x9B, 0x00, 0xC0, 0x4F, 0xD8, 0xFD, 0xFF}};
    constexpr Guid kAuthenticated{0xCD184336u, 0x9128u, 0x11D1u, {0xAD, 0x9B, 0x00, 0xC0, 0x4F, 0xD8, 0xFD, 0xFF}};
    constexpr Guid kUnauthenticated{0x443E7B79u, 0xDE31u, 0x11D2u, {0xB3, 0x40, 0x00, 0x10, 0x4B, 0xCC, 0x4B, 0x4A}};
    return guid_equal(clsid, kClsidWbemLocator) || guid_equal(clsid, kAdministrative) ||
           guid_equal(clsid, kAuthenticated) || guid_equal(clsid, kUnauthenticated);
}

u32 wmi_co_create_instance(ComCoreManager& mgr, Marshaler& m, const Guid& clsid, const Guid& iid,
                           GuestAddr outer, GuestAddr ppv, bool& claimed) {
    claimed = is_wbem_locator_class(clsid);
    if (!claimed) return kE_NOINTERFACE;
    if (outer != 0) return kCLASS_E_NOAGGREGATION;
    if (!guid_equal(iid, IID_IUNKNOWN) && !guid_equal(iid, kIidWbemLocator)) return kE_NOINTERFACE;
    WmiState& st = state_of(mgr);
    Obj l;
    l.iface = WmiInterface::WbemLocator;
    const u32 hr = hand_out(mgr, m, st, std::move(l), ppv);
    if (hr == kWBEM_E_OUT_OF_MEMORY) return kE_OUTOFMEMORY;
    if (hr != kS_OK) return kE_INVALIDARG;
    return kS_OK;
}

u32 wmi_create_empty_class(ComCoreManager& mgr, Marshaler& m, const Guid& iid, GuestAddr ppv) {
    if (!guid_equal(iid, IID_IUNKNOWN) && !guid_equal(iid, kIidWbemClassObject)) return kE_NOINTERFACE;
    WmiObject empty;
    empty.is_class = true;
    empty.full = false;
    empty.locatable = false;
    WmiState& st = state_of(mgr);
    const u32 hr = new_class_object(mgr, m, st, std::move(empty), ppv);
    if (hr == kWBEM_E_OUT_OF_MEMORY) return kE_OUTOFMEMORY;
    return hr == kS_OK ? kS_OK : kE_INVALIDARG;
}

std::optional<wmi::WmiObject> wmi_object_of(ComCoreManager& mgr, GuestAddr object) {
    WmiState& st = state_of(mgr);
    std::lock_guard lock(st.mutex);
    Obj* o = find(st, object);
    if (o == nullptr || o->iface != WmiInterface::WbemClassObject || !o->object) return std::nullopt;
    return o->object->obj;
}

u32 wmi_method(ComCoreManager& mgr, Marshaler& m, WmiInterface iface, u32 slot) {
    WmiState& st = state_of(mgr);
    switch (slot) {
    case 0: return query_interface(mgr, m, st, iface);
    case 1: {
        std::lock_guard lock(st.mutex);
        return add_ref_locked(st, m.arg_ptr(0));
    }
    case 2: return release(mgr, m, st);
    default: break;
    }
    switch (iface) {
    case WmiInterface::WbemLocator: return slot == 3 ? connect_server(mgr, m, st) : kWBEM_E_NOT_SUPPORTED;
    case WmiInterface::WbemServices: return services_method(mgr, m, st, slot);
    case WmiInterface::EnumWbemClassObject: return enum_method(mgr, m, st, slot);
    case WmiInterface::WbemClassObject: return object_method(mgr, m, st, slot);
    case WmiInterface::WbemQualifierSet: return qualifier_method(mgr, m, st, slot);
    case WmiInterface::ClientSecurity: return security_method(mgr, m, st, slot);
    default: return kWBEM_E_NOT_SUPPORTED;
    }
}

void append_wmi_thunks(DllExports& exports, ComCoreManager& mgr) {
    for (const auto& row : kMethods) {
        exports.entries.push_back(ExportEntry{
            std::string(row.export_name), 0,
            [&mgr, iface = row.iface, slot = row.slot](Marshaler& m) {
                m.set_return(wmi_method(mgr, m, iface, slot));
            },
            static_cast<u16>(row.args * 4)});
    }
}

} // namespace vitreo::winapi::ole32
