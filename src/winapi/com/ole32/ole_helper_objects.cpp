// SPDX-License-Identifier: LGPL-2.1-only
/// @file ole_helper_objects.cpp
/// @brief CreateBindCtx, CreateDataAdviseHolder, CreateOleAdviseHolder,
///        CreateErrorInfo / SetErrorInfo / GetErrorInfo, OleRegGetUserType
///        and OleRegEnumVerbs (see ole_helper_objects.hpp for sources).

#include "ole_helper_objects.hpp"

#include "com_core.hpp"
#include "ole_guid_internal.hpp"
#include "capsule/registry/registry.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <algorithm>
#include <climits>
#include <cstring>
#include <variant>
#include <unistd.h>

namespace vitreo::winapi::inline ole32 {

namespace {

// SDK winerror.h.
constexpr u32 kS_OK = 0x00000000u;
constexpr u32 kS_FALSE = 0x00000001u;
constexpr u32 kE_NOTIMPL = 0x80004001u;
constexpr u32 kE_NOINTERFACE = 0x80004002u;
constexpr u32 kE_POINTER = 0x80004003u;
constexpr u32 kE_FAIL = 0x80004005u;
constexpr u32 kE_OUTOFMEMORY = 0x8007000Eu;
constexpr u32 kE_INVALIDARG = 0x80070057u;
constexpr u32 kOLE_E_NOCONNECTION = 0x80040004u;
constexpr u32 kREGDB_E_INVALIDVALUE = 0x80040153u;
constexpr u32 kREGDB_E_CLASSNOTREG = 0x80040154u;
constexpr u32 kOLEOBJ_E_NOVERBS = 0x80040180u;
constexpr u32 kMK_E_NOTBOUND = 0x800401E9u;
constexpr u32 kHRESULT_FILE_NOT_FOUND = 0x80070002u;  // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)

// objidl.h ADVF.
constexpr u32 kADVF_NODATA = 0x1u;
constexpr u32 kADVF_PRIMEFIRST = 0x2u;
constexpr u32 kADVF_ONLYONCE = 0x4u;
constexpr u32 kADVF_DATAONSTOP = 0x40u;
// oleidl.h OLEVERBATTRIB_ONCONTAINERMENU: the attribute a verb gets when its
// registry value names none (measured: "NoFlags", "MenuOnly,8").
constexpr u32 kDefaultVerbAttribs = 0x2u;

// IIDs (SDK objidl.h / oleidl.h / oaidl.h MIDL_INTERFACE).
constexpr Guid kIID_IUnknown{0x00000000u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIID_IBindCtx{0x0000000Eu, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIID_IEnumSTATDATA{0x00000105u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIID_IEnumOLEVERB{0x00000104u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIID_IDataAdviseHolder{0x00000110u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIID_IOleAdviseHolder{0x00000111u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIID_IErrorInfo{0x1CF2B120u, 0x547D, 0x101B, {0x8E, 0x65, 0x08, 0x00, 0x2B, 0x2B, 0xD1, 0x19}};
constexpr Guid kIID_ICreateErrorInfo{0x22F03340u, 0x547D, 0x101B, {0x8E, 0x65, 0x08, 0x00, 0x2B, 0x2B, 0xD1, 0x19}};

// Vtable slots of the guest interfaces called (SDK objidl.h order).
constexpr u32 kSlotGetData = 3;          // IDataObject::GetData
constexpr u32 kSlotOnDataChange = 3;     // IAdviseSink::OnDataChange
constexpr u32 kSlotOnRename = 5;         // IAdviseSink::OnRename
constexpr u32 kSlotOnSave = 6;           // IAdviseSink::OnSave
constexpr u32 kSlotOnClose = 7;          // IAdviseSink::OnClose

/// Pointer-width structure layouts (SDK objidl.h / oleidl.h, natural
/// alignment).
struct Layout {
    u32 ptr;
    u32 fmt_size, fmt_ptd, fmt_aspect, fmt_lindex, fmt_tymed;
    u32 statdata_size, sd_advf, sd_sink, sd_conn;
    u32 stgmedium_size;
    u32 oleverb_size, ov_name, ov_flags, ov_attribs;
    u32 bind_opts3_size, bo_server_info, bo_hwnd;
};
constexpr Layout kX86{4, 20, 4, 8, 12, 16, 32, 20, 24, 28, 12, 16, 4, 8, 12, 36, 28, 32};
constexpr Layout kX64{8, 32, 8, 16, 20, 24, 56, 32, 40, 48, 24, 24, 8, 16, 20, 48, 32, 40};
const Layout& layout(const Marshaler& m) { return m.cpu_is_64bit() ? kX64 : kX86; }

void put32(std::vector<u8>& b, usize at, u32 v) {
    for (u32 i = 0; i < 4; ++i) b[at + i] = static_cast<u8>(v >> (8 * i));
}

/// wcstol(text, NULL, 10) as the verb parser behaves (measured): leading
/// white space, an optional sign, decimal digits; anything else stops the
/// number; overflow saturates at LONG_MIN / LONG_MAX.
i32 parse_long(std::u16string_view text) {
    usize i = 0;
    while (i < text.size() && (text[i] == u' ' || (text[i] >= u'\t' && text[i] <= u'\r'))) ++i;
    bool negative = false;
    if (i < text.size() && (text[i] == u'+' || text[i] == u'-')) negative = text[i++] == u'-';
    i64 value = 0;
    bool saturated = false;
    for (; i < text.size() && text[i] >= u'0' && text[i] <= u'9'; ++i) {
        value = value * 10 + (text[i] - u'0');
        if (value > i64{INT_MAX} + 1) { saturated = true; value = i64{INT_MAX} + 1; }
    }
    if (negative) {
        value = -value;
        return value < INT_MIN ? INT_MIN : static_cast<i32>(value);
    }
    (void)saturated;
    return value > INT_MAX ? INT_MAX : static_cast<i32>(value);
}

std::u16string to_u16(const std::wstring& w) {
    std::u16string out;
    out.reserve(w.size());
    for (wchar_t c : w) out.push_back(static_cast<char16_t>(c));
    return out;
}

std::wstring clsid_key(const Guid& clsid) {
    const std::string text = format_guid(clsid);
    return L"CLSID\\" + std::wstring(text.begin(), text.end());
}

/// Default value of @p key as text, or nullopt when absent or not a string.
std::optional<std::wstring> default_string(capsule::Registry& reg, capsule::RegHandle key) {
    auto value = reg.query_value(key, L"");
    if (value.is_err()) return std::nullopt;
    if (value.value().type != capsule::RegType::Sz && value.value().type != capsule::RegType::ExpandSz) {
        return std::nullopt;
    }
    if (!std::holds_alternative<std::wstring>(value.value().data)) return std::nullopt;
    std::wstring text = std::get<std::wstring>(value.value().data);
    while (!text.empty() && text.back() == L'\0') text.pop_back();
    return text;
}

}  // namespace

OleHelperObjects& ComCoreManager::helper_objects() {
    std::call_once(m_helper_objects_once,
                   [this] { m_helper_objects = std::make_shared<OleHelperObjects>(*this); });
    return *m_helper_objects;
}

GuestAddr& com_thread_error_info() noexcept {
    static thread_local GuestAddr slot = 0;
    return slot;
}

// =============================================================================
// Object plumbing
// =============================================================================

GuestAddr OleHelperObjects::new_object(
    Marshaler& m, Kind kind,
    std::initializer_list<std::initializer_list<const char*>> vtables,
    std::shared_ptr<Object>& out) {
    ThunkRegistry* thunks = m_com.thunk_registry();
    if (thunks == nullptr) return 0;
    const u32 ps = layout(m).ptr;
    usize slots = vtables.size();
    for (const auto& v : vtables) slots += v.size();
    const GuestAddr block = m_com.co_task_mem_alloc_guest(slots * ps);
    if (block == 0) return 0;
    auto obj = std::make_shared<Object>();
    obj->kind = kind;
    obj->block = block;
    GuestAddr vtbl = block + vtables.size() * ps;
    usize index = 0;
    std::vector<GuestAddr> ifaces;
    for (const auto& v : vtables) {
        const GuestAddr iface = block + index * ps;
        if (m.write_ptr(iface, vtbl).is_err()) {
            m_com.co_task_mem_free_guest(block);
            return 0;
        }
        for (const char* name : v) {
            auto thunk = thunks->get_thunk_address("ole32.dll", name);
            if (thunk.is_err() || m.write_ptr(vtbl, thunk.value()).is_err()) {
                m_com.co_task_mem_free_guest(block);
                return 0;
            }
            vtbl += ps;
        }
        ifaces.push_back(iface);
        ++index;
    }
    obj->primary = ifaces[0];
    obj->secondary = ifaces.size() > 1 ? ifaces[1] : 0;
    {
        std::lock_guard lock(m_mutex);
        for (GuestAddr iface : ifaces) m_objects[iface] = obj;
    }
    out = std::move(obj);
    return ifaces[0];
}

std::shared_ptr<OleHelperObjects::Object> OleHelperObjects::find_any(GuestAddr iface) {
    std::lock_guard lock(m_mutex);
    auto it = m_objects.find(iface);
    return it == m_objects.end() ? nullptr : it->second;
}

std::shared_ptr<OleHelperObjects::Object> OleHelperObjects::find(GuestAddr iface, Kind kind) {
    auto obj = find_any(iface);
    if (obj == nullptr) return nullptr;
    if (obj->kind == kind) return obj;
    // The two error-object interfaces are one object.
    if ((kind == Kind::CreateErrorInfo || kind == Kind::ErrorInfo) &&
        (obj->kind == Kind::CreateErrorInfo)) {
        return obj;
    }
    return nullptr;
}

void OleHelperObjects::destroy(Marshaler& m, const std::shared_ptr<Object>& obj) {
    std::vector<GuestAddr> releases;
    {
        std::lock_guard lock(m_mutex);
        m_objects.erase(obj->primary);
        if (obj->secondary != 0) m_objects.erase(obj->secondary);
        releases = obj->bound;
        for (const auto& p : obj->params) releases.push_back(p.second);
        for (const auto& c : obj->connections) if (c.sink != 0) releases.push_back(c.sink);
        obj->bound.clear();
        obj->params.clear();
        obj->connections.clear();
    }
    for (GuestAddr punk : releases) m_com.guest_iunknown_release(m, punk);
    m_com.co_task_mem_free_guest(obj->block);
}

u32 OleHelperObjects::query_interface(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr riid = m.arg_ptr(1);
    const GuestAddr ppv = m.arg_ptr(2);
    if (ppv == 0) return kE_POINTER;
    auto obj = find_any(self);
    auto iid = m.read_struct<Guid>(riid);
    if (obj == nullptr || riid == 0 || iid.is_err()) {
        (void)m.write_ptr(ppv, 0);
        return riid == 0 ? kE_POINTER : kE_INVALIDARG;
    }
    const Guid& g = iid.value();
    GuestAddr out = 0;
    switch (obj->kind) {
    case Kind::BindCtx:
        if (guid_equal(g, kIID_IUnknown) || guid_equal(g, kIID_IBindCtx)) out = obj->primary;
        break;
    case Kind::DataAdvise:
        if (guid_equal(g, kIID_IUnknown) || guid_equal(g, kIID_IDataAdviseHolder)) out = obj->primary;
        break;
    case Kind::OleAdvise:
        if (guid_equal(g, kIID_IUnknown) || guid_equal(g, kIID_IOleAdviseHolder)) out = obj->primary;
        break;
    case Kind::EnumStatData:
        if (guid_equal(g, kIID_IUnknown) || guid_equal(g, kIID_IEnumSTATDATA)) out = obj->primary;
        break;
    case Kind::EnumVerb:
        if (guid_equal(g, kIID_IUnknown) || guid_equal(g, kIID_IEnumOLEVERB)) out = obj->primary;
        break;
    case Kind::CreateErrorInfo:
    case Kind::ErrorInfo:
        // Measured: IUnknown is the ICreateErrorInfo pointer; IErrorInfo is
        // a distinct pointer on the same object.
        if (guid_equal(g, kIID_IUnknown) || guid_equal(g, kIID_ICreateErrorInfo)) out = obj->primary;
        else if (guid_equal(g, kIID_IErrorInfo)) out = obj->secondary;
        break;
    }
    if (out == 0) {
        (void)m.write_ptr(ppv, 0);
        return kE_NOINTERFACE;
    }
    {
        std::lock_guard lock(m_mutex);
        ++obj->refs;
    }
    (void)m.write_ptr(ppv, out);
    return kS_OK;
}

u32 OleHelperObjects::add_ref(Marshaler& m) {
    auto obj = find_any(m.arg_ptr(0));
    if (obj == nullptr) return 0;
    std::lock_guard lock(m_mutex);
    return ++obj->refs;
}

u32 OleHelperObjects::release(Marshaler& m) {
    auto obj = find_any(m.arg_ptr(0));
    if (obj == nullptr) return 0;
    u32 refs = 0;
    {
        std::lock_guard lock(m_mutex);
        if (obj->refs > 0) --obj->refs;
        refs = obj->refs;
    }
    if (refs == 0) destroy(m, obj);
    return refs;
}

GuestAddr OleHelperObjects::task_string(Marshaler& m, const std::u16string& text) {
    const GuestAddr p = m_com.co_task_mem_alloc_guest((text.size() + 1) * 2);
    if (p == 0) return 0;
    for (usize i = 0; i <= text.size(); ++i) {
        if (m.write_u16(p + i * 2, i < text.size() ? text[i] : 0).is_err()) {
            m_com.co_task_mem_free_guest(p);
            return 0;
        }
    }
    return p;
}

GuestAddr OleHelperObjects::alloc_bstr(Marshaler& m, const std::u16string& text) {
    // BSTRs come from oleaut32's allocator (SysAllocStringLen), as on Windows.
    const GuestAddr tmp = task_string(m, text);
    if (tmp == 0) return 0;
    const GuestAddr bstr = static_cast<GuestAddr>(
        m_com.call_oleaut32(m, "SysAllocStringLen", {tmp, text.size()}));
    m_com.co_task_mem_free_guest(tmp);
    return bstr == kE_OUTOFMEMORY ? 0 : bstr;
}

std::optional<std::u16string> OleHelperObjects::read_wstr(Marshaler& m, GuestAddr at) {
    if (at == 0) return std::nullopt;
    std::u16string out;
    for (u32 i = 0; i < 0x100000; ++i) {
        auto c = m.read_u16(at + i * 2);
        if (c.is_err()) return std::nullopt;
        if (c.value() == 0) return out;
        out.push_back(static_cast<char16_t>(c.value()));
    }
    return out;
}

// =============================================================================
// CreateBindCtx / IBindCtx
// =============================================================================

u32 OleHelperObjects::create_bind_ctx(Marshaler& m) {
    // HRESULT CreateBindCtx(DWORD reserved, LPBC* ppbc). Measured: a nonzero
    // reserved is ignored (S_OK).
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return kE_INVALIDARG;
    std::shared_ptr<Object> obj;
    const GuestAddr iface = new_object(m, Kind::BindCtx, {{
        "Vitreo_OleHelper_QueryInterface", "Vitreo_OleHelper_AddRef", "Vitreo_OleHelper_Release",
        "Vitreo_BindCtx_RegisterObjectBound", "Vitreo_BindCtx_RevokeObjectBound",
        "Vitreo_BindCtx_ReleaseBoundObjects", "Vitreo_BindCtx_SetBindOptions",
        "Vitreo_BindCtx_GetBindOptions", "Vitreo_BindCtx_GetRunningObjectTable",
        "Vitreo_BindCtx_RegisterObjectParam", "Vitreo_BindCtx_GetObjectParam",
        "Vitreo_BindCtx_EnumObjectParam", "Vitreo_BindCtx_RevokeObjectParam"}}, obj);
    if (iface == 0) {
        (void)m.write_ptr(out, 0);
        return kE_OUTOFMEMORY;
    }
    // Learn CreateBindCtx: cbStruct = sizeof(BIND_OPTS), grfFlags 0,
    // grfMode STGM_READWRITE, deadline 0. Measured: the context holds a full
    // BIND_OPTS3 (cbStruct reads back as sizeof(BIND_OPTS3)) with
    // dwClassContext CLSCTX_SERVER (0x15), locale the user default LCID and
    // pServerInfo / hwnd NULL.
    const Layout& L = layout(m);
    obj->bind_opts.assign(L.bind_opts3_size, 0);
    obj->bind_opts_size = L.bind_opts3_size;
    put32(obj->bind_opts, 0, L.bind_opts3_size);
    put32(obj->bind_opts, 8, 0x2u);    // STGM_READWRITE
    put32(obj->bind_opts, 20, 0x15u);  // CLSCTX_INPROC_SERVER | LOCAL_SERVER | REMOTE_SERVER
    put32(obj->bind_opts, 24, static_cast<u32>(
        m_com.call_guest_export(m, "kernel32.dll", "GetUserDefaultLCID", {})));
    (void)m.write_ptr(out, iface);
    return kS_OK;
}

u32 OleHelperObjects::bind_register_bound(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::BindCtx);
    if (obj == nullptr) return kE_INVALIDARG;
    const GuestAddr punk = m.arg_ptr(1);
    if (punk == 0) return kS_OK;  // measured: NULL is accepted and ignored
    (void)m_com.guest_iunknown_addref(m, punk);
    std::lock_guard lock(m_mutex);
    obj->bound.push_back(punk);  // measured: each registration holds a reference
    return kS_OK;
}

u32 OleHelperObjects::bind_revoke_bound(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::BindCtx);
    if (obj == nullptr) return kE_INVALIDARG;
    const GuestAddr punk = m.arg_ptr(1);
    if (punk == 0) return kE_INVALIDARG;  // measured
    {
        std::lock_guard lock(m_mutex);
        auto it = std::find(obj->bound.begin(), obj->bound.end(), punk);
        if (it == obj->bound.end()) return kMK_E_NOTBOUND;
        obj->bound.erase(it);
    }
    m_com.guest_iunknown_release(m, punk);
    return kS_OK;
}

u32 OleHelperObjects::bind_release_bound(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::BindCtx);
    if (obj == nullptr) return kE_INVALIDARG;
    std::vector<GuestAddr> bound;
    {
        std::lock_guard lock(m_mutex);
        bound.swap(obj->bound);
    }
    for (GuestAddr punk : bound) m_com.guest_iunknown_release(m, punk);
    return kS_OK;
}

u32 OleHelperObjects::bind_set_options(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::BindCtx);
    const GuestAddr p = m.arg_ptr(1);
    if (obj == nullptr || p == 0) return kE_INVALIDARG;
    const u32 cb = m.read_u32(p).value_or(0);
    // Measured: larger than BIND_OPTS3 is E_INVALIDARG; 0 changes nothing;
    // otherwise the first cb bytes are copied and cb becomes the stored size
    // (a later GetBindOptions returns no more than that).
    if (cb > layout(m).bind_opts3_size) return kE_INVALIDARG;
    if (cb == 0) return kS_OK;
    std::vector<u8> bytes(cb);
    if (m.memory().read_bytes(p, bytes.data(), cb).is_err()) return kE_INVALIDARG;
    std::lock_guard lock(m_mutex);
    std::copy(bytes.begin(), bytes.end(), obj->bind_opts.begin());
    obj->bind_opts_size = cb;
    return kS_OK;
}

u32 OleHelperObjects::bind_get_options(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::BindCtx);
    const GuestAddr p = m.arg_ptr(1);
    if (obj == nullptr || p == 0) return kE_INVALIDARG;
    const u32 cb = m.read_u32(p).value_or(0);
    std::vector<u8> bytes;
    {
        std::lock_guard lock(m_mutex);
        // Measured: min(cbStruct, stored size) bytes are copied and cbStruct
        // is set to that count; the rest of the caller's buffer is untouched.
        const u32 n = std::min(cb, obj->bind_opts_size);
        bytes.assign(obj->bind_opts.begin(), obj->bind_opts.begin() + n);
        if (n >= 4) put32(bytes, 0, n);
    }
    if (!bytes.empty() &&
        m.memory().write_bytes(p, bytes.data(), bytes.size()).is_err()) {
        return kE_INVALIDARG;
    }
    if (bytes.size() < 4) (void)m.write_u32(p, static_cast<u32>(bytes.size()));
    return kS_OK;
}

u32 OleHelperObjects::bind_get_rot(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::BindCtx);
    const GuestAddr out = m.arg_ptr(1);
    if (obj == nullptr || out == 0) return kE_INVALIDARG;
    // Measured: the same object GetRunningObjectTable(0, ...) returns.
    return static_cast<u32>(m_com.call_guest_export(
        m, "ole32.dll", "GetRunningObjectTable", {0, out}));
}

u32 OleHelperObjects::bind_register_param(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::BindCtx);
    const auto key = read_wstr(m, m.arg_ptr(1));
    const GuestAddr punk = m.arg_ptr(2);
    if (obj == nullptr || !key || punk == 0) return kE_INVALIDARG;  // NULL punk: measured
    (void)m_com.guest_iunknown_addref(m, punk);
    GuestAddr replaced = 0;
    {
        std::lock_guard lock(m_mutex);
        auto it = std::find_if(obj->params.begin(), obj->params.end(),
                               [&](const auto& p) { return p.first == *key; });
        if (it != obj->params.end()) {
            replaced = it->second;
            it->second = punk;
        } else {
            obj->params.emplace_back(*key, punk);
        }
    }
    if (replaced != 0) m_com.guest_iunknown_release(m, replaced);
    return kS_OK;
}

u32 OleHelperObjects::bind_get_param(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::BindCtx);
    const auto key = read_wstr(m, m.arg_ptr(1));
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) return kE_INVALIDARG;
    (void)m.write_ptr(out, 0);
    if (obj == nullptr || !key) return kE_INVALIDARG;
    GuestAddr found = 0;
    {
        std::lock_guard lock(m_mutex);
        for (const auto& p : obj->params) if (p.first == *key) found = p.second;
    }
    if (found == 0) return kE_FAIL;  // Learn: E_FAIL; keys are case-sensitive
    (void)m_com.guest_iunknown_addref(m, found);
    (void)m.write_ptr(out, found);
    return kS_OK;
}

u32 OleHelperObjects::bind_enum_param(Marshaler& m) {
    // Learn: "In the system implementation of the IBindCtx interface, this
    // method is not implemented"; measured E_NOTIMPL with *ppenum NULL.
    const GuestAddr out = m.arg_ptr(1);
    if (out != 0) (void)m.write_ptr(out, 0);
    return kE_NOTIMPL;
}

u32 OleHelperObjects::bind_revoke_param(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::BindCtx);
    const auto key = read_wstr(m, m.arg_ptr(1));
    if (obj == nullptr || !key) return kE_INVALIDARG;
    GuestAddr removed = 0;
    {
        std::lock_guard lock(m_mutex);
        auto it = std::find_if(obj->params.begin(), obj->params.end(),
                               [&](const auto& p) { return p.first == *key; });
        if (it != obj->params.end()) {
            removed = it->second;
            obj->params.erase(it);
        }
    }
    // Learn lists S_FALSE for an unregistered key; Windows returns E_FAIL
    // (measured, both bitnesses).
    if (removed == 0) return kE_FAIL;
    m_com.guest_iunknown_release(m, removed);
    return kS_OK;
}

// =============================================================================
// CreateDataAdviseHolder / IDataAdviseHolder
// =============================================================================

u32 OleHelperObjects::create_data_advise_holder(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(0);
    if (out == 0) return kE_INVALIDARG;
    std::shared_ptr<Object> obj;
    const GuestAddr iface = new_object(m, Kind::DataAdvise, {{
        "Vitreo_OleHelper_QueryInterface", "Vitreo_OleHelper_AddRef", "Vitreo_OleHelper_Release",
        "Vitreo_DataAdviseHolder_Advise", "Vitreo_DataAdviseHolder_Unadvise",
        "Vitreo_DataAdviseHolder_EnumAdvise", "Vitreo_DataAdviseHolder_SendOnDataChange"}}, obj);
    (void)m.write_ptr(out, iface);
    return iface == 0 ? kE_OUTOFMEMORY : kS_OK;
}

void OleHelperObjects::notify_data(Marshaler& m, const Connection& c, GuestAddr data_object,
                                   bool with_data) {
    const Layout& L = layout(m);
    // One block: FORMATETC, DVTARGETDEVICE copy, STGMEDIUM.
    const usize target_at = (L.fmt_size + 7u) & ~usize{7};
    const usize medium_at = (target_at + c.target.size() + 7u) & ~usize{7};
    const GuestAddr block = m_com.co_task_mem_alloc_guest(medium_at + L.stgmedium_size);
    if (block == 0) return;
    std::vector<u8> fmt = c.format;
    (void)m.memory().write_bytes(block, fmt.data(), fmt.size());
    if (!c.target.empty()) {
        (void)m.memory().write_bytes(block + target_at, c.target.data(), c.target.size());
        (void)m.write_ptr(block + L.fmt_ptd, block + target_at);
    }
    const std::vector<u8> zero(L.stgmedium_size, 0);  // TYMED_NULL
    (void)m.memory().write_bytes(block + medium_at, zero.data(), zero.size());
    bool fetched = false;
    if (with_data && data_object != 0) {
        // Learn SendOnDataChange: the data comes from IDataObject::GetData
        // through the data object passed in, once per sink (measured).
        const u64 args[3] = {data_object, block, block + medium_at};
        const u32 hr = m_com.call_guest_slot(m, data_object, kSlotGetData, args, 3);
        fetched = (hr & 0x80000000u) == 0;
        if (!fetched) {
            // Measured: a failed GetData still notifies, with TYMED_NULL.
            (void)m.memory().write_bytes(block + medium_at, zero.data(), zero.size());
        }
    }
    const u64 args[3] = {c.sink, block, block + medium_at};
    (void)m_com.call_guest_slot(m, c.sink, kSlotOnDataChange, args, 3);
    if (fetched) (void)m_com.call_guest_export(m, "ole32.dll", "ReleaseStgMedium", {block + medium_at});
    m_com.co_task_mem_free_guest(block);
}

u32 OleHelperObjects::data_advise(Marshaler& m) {
    // HRESULT Advise(IDataObject*, FORMATETC*, DWORD advf, IAdviseSink*, DWORD*)
    auto obj = find(m.arg_ptr(0), Kind::DataAdvise);
    const GuestAddr data_object = m.arg_ptr(1);
    const GuestAddr fmt = m.arg_ptr(2);
    const u32 advf = m.arg32(3);
    const GuestAddr sink = m.arg_ptr(4);
    const GuestAddr out = m.arg_ptr(5);
    // Measured: a NULL sink is E_INVALIDARG and *pdwConnection is untouched.
    if (obj == nullptr || sink == 0 || fmt == 0 || out == 0) return kE_INVALIDARG;
    const Layout& L = layout(m);
    Connection c;
    c.sink = sink;
    c.format.resize(L.fmt_size);
    if (m.memory().read_bytes(fmt, c.format.data(), L.fmt_size).is_err()) return kE_INVALIDARG;
    const GuestAddr ptd = static_cast<GuestAddr>(m.read_ptr(fmt + L.fmt_ptd).value_or(0));
    std::fill(c.format.begin() + L.fmt_ptd, c.format.begin() + L.fmt_ptd + L.ptr, u8{0});
    if (ptd != 0) {
        const u32 size = m.read_u32(ptd).value_or(0);  // DVTARGETDEVICE.tdSize
        if (size < 4 || size > 0x10000) return kE_INVALIDARG;
        c.target.resize(size);
        if (m.memory().read_bytes(ptd, c.target.data(), size).is_err()) return kE_INVALIDARG;
    }
    // Measured: ADVF_PRIMEFIRST is not kept in the connection's advf.
    c.advf = advf & ~kADVF_PRIMEFIRST;
    (void)m_com.guest_iunknown_addref(m, sink);
    {
        std::lock_guard lock(m_mutex);
        c.id = obj->next_connection++;  // measured: 1, 2, ...; never reused
        obj->connections.push_back(c);
    }
    (void)m.write_u32(out, c.id);
    // Learn ADVF_PRIMEFIRST: an initial notification right away. Measured:
    // none when pDataObject is NULL; ADVF_NODATA sends it without data.
    if ((advf & kADVF_PRIMEFIRST) != 0 && data_object != 0) {
        notify_data(m, c, data_object, (c.advf & kADVF_NODATA) == 0);
        if ((c.advf & kADVF_ONLYONCE) != 0) {
            bool removed = false;
            {
                std::lock_guard lock(m_mutex);
                auto it = std::find_if(obj->connections.begin(), obj->connections.end(),
                                       [&](const Connection& x) { return x.id == c.id; });
                if (it != obj->connections.end()) { obj->connections.erase(it); removed = true; }
            }
            if (removed) m_com.guest_iunknown_release(m, sink);
        }
    }
    return kS_OK;
}

u32 OleHelperObjects::data_unadvise(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::DataAdvise);
    const u32 id = m.arg32(1);
    if (obj == nullptr) return kE_INVALIDARG;
    if (id == 0) return kS_OK;  // measured: connection 0 is S_OK
    GuestAddr sink = 0;
    {
        std::lock_guard lock(m_mutex);
        auto it = std::find_if(obj->connections.begin(), obj->connections.end(),
                               [&](const Connection& x) { return x.id == id; });
        if (it == obj->connections.end()) return kOLE_E_NOCONNECTION;
        sink = it->sink;
        obj->connections.erase(it);
    }
    m_com.guest_iunknown_release(m, sink);
    return kS_OK;
}

u32 OleHelperObjects::data_enum_advise(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::DataAdvise);
    const GuestAddr out = m.arg_ptr(1);
    if (obj == nullptr || out == 0) return kE_INVALIDARG;
    std::vector<Connection> items;
    {
        std::lock_guard lock(m_mutex);
        items = obj->connections;
    }
    // Measured: an enumerator even with no connections.
    const GuestAddr e = new_statdata_enum(m, std::move(items), 0);
    (void)m.write_ptr(out, e);
    return e == 0 ? kE_OUTOFMEMORY : kS_OK;
}

u32 OleHelperObjects::data_send(Marshaler& m) {
    // HRESULT SendOnDataChange(IDataObject*, DWORD dwReserved, DWORD advf)
    auto obj = find(m.arg_ptr(0), Kind::DataAdvise);
    const GuestAddr data_object = m.arg_ptr(1);
    const u32 advf = m.arg32(3);
    // Measured: NULL data object is E_INVALIDARG before any call; a nonzero
    // dwReserved is not checked.
    if (obj == nullptr || data_object == 0) return kE_INVALIDARG;
    std::vector<Connection> items;
    {
        std::lock_guard lock(m_mutex);
        items = obj->connections;
    }
    const bool stopping = (advf & kADVF_DATAONSTOP) != 0;
    for (const Connection& c : items) {
        const bool nodata = (c.advf & kADVF_NODATA) != 0;
        if (stopping) {
            // Learn ADVF_DATAONSTOP: the final notification with data goes to
            // the sinks that asked for ADVF_NODATA | ADVF_DATAONSTOP; measured:
            // no other sink is notified.
            if (!nodata || (c.advf & kADVF_DATAONSTOP) == 0) continue;
            notify_data(m, c, data_object, true);
        } else {
            notify_data(m, c, data_object, !nodata);
        }
        if ((c.advf & kADVF_ONLYONCE) != 0) {
            bool removed = false;
            {
                std::lock_guard lock(m_mutex);
                auto it = std::find_if(obj->connections.begin(), obj->connections.end(),
                                       [&](const Connection& x) { return x.id == c.id; });
                if (it != obj->connections.end()) { obj->connections.erase(it); removed = true; }
            }
            if (removed) m_com.guest_iunknown_release(m, c.sink);
        }
    }
    return kS_OK;
}

// =============================================================================
// CreateOleAdviseHolder / IOleAdviseHolder
// =============================================================================

u32 OleHelperObjects::create_ole_advise_holder(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(0);
    if (out == 0) return kE_INVALIDARG;
    std::shared_ptr<Object> obj;
    const GuestAddr iface = new_object(m, Kind::OleAdvise, {{
        "Vitreo_OleHelper_QueryInterface", "Vitreo_OleHelper_AddRef", "Vitreo_OleHelper_Release",
        "Vitreo_OleAdviseHolder_Advise", "Vitreo_OleAdviseHolder_Unadvise",
        "Vitreo_OleAdviseHolder_EnumAdvise", "Vitreo_OleAdviseHolder_SendOnRename",
        "Vitreo_OleAdviseHolder_SendOnSave", "Vitreo_OleAdviseHolder_SendOnClose"}}, obj);
    (void)m.write_ptr(out, iface);
    return iface == 0 ? kE_OUTOFMEMORY : kS_OK;
}

u32 OleHelperObjects::ole_advise(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::OleAdvise);
    const GuestAddr sink = m.arg_ptr(1);
    const GuestAddr out = m.arg_ptr(2);
    // Learn: E_INVALIDARG for an invalid sink; measured *pdwConnection untouched.
    if (obj == nullptr || sink == 0 || out == 0) return kE_INVALIDARG;
    (void)m_com.guest_iunknown_addref(m, sink);
    u32 cookie = 0;
    {
        std::lock_guard lock(m_mutex);
        // Measured: the cookie is the slot index + 1 and a freed slot is reused.
        auto it = std::find_if(obj->connections.begin(), obj->connections.end(),
                               [](const Connection& c) { return c.sink == 0; });
        if (it == obj->connections.end()) {
            obj->connections.push_back({});
            it = obj->connections.end() - 1;
        }
        it->sink = sink;
        cookie = static_cast<u32>(it - obj->connections.begin()) + 1;
        it->id = cookie;
    }
    (void)m.write_u32(out, cookie);
    return kS_OK;
}

u32 OleHelperObjects::ole_unadvise(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::OleAdvise);
    const u32 cookie = m.arg32(1);
    if (obj == nullptr) return kE_INVALIDARG;
    GuestAddr sink = 0;
    {
        std::lock_guard lock(m_mutex);
        // Measured: 0 and unknown cookies are OLE_E_NOCONNECTION.
        if (cookie == 0 || cookie > obj->connections.size() ||
            obj->connections[cookie - 1].sink == 0) {
            return kOLE_E_NOCONNECTION;
        }
        sink = obj->connections[cookie - 1].sink;
        obj->connections[cookie - 1].sink = 0;
    }
    m_com.guest_iunknown_release(m, sink);
    return kS_OK;
}

u32 OleHelperObjects::ole_enum_advise(Marshaler& m) {
    // Learn allows E_NOTIMPL; Windows' holder returns it (measured, with and
    // without connections) and sets *ppenumAdvise to NULL.
    const GuestAddr out = m.arg_ptr(1);
    if (out != 0) (void)m.write_ptr(out, 0);
    return kE_NOTIMPL;
}

u32 OleHelperObjects::ole_send(Marshaler& m, u32 sink_slot, bool with_moniker) {
    auto obj = find(m.arg_ptr(0), Kind::OleAdvise);
    const GuestAddr moniker = with_moniker ? m.arg_ptr(1) : 0;
    if (obj == nullptr) return kE_INVALIDARG;
    if (with_moniker && moniker == 0) return kE_INVALIDARG;  // measured
    std::vector<GuestAddr> sinks;
    {
        std::lock_guard lock(m_mutex);
        for (const auto& c : obj->connections) if (c.sink != 0) sinks.push_back(c.sink);
    }
    for (GuestAddr sink : sinks) {
        (void)m_com.guest_iunknown_addref(m, sink);
        const u64 args[2] = {sink, moniker};
        (void)m_com.call_guest_slot(m, sink, sink_slot, args, with_moniker ? 2 : 1);
        m_com.guest_iunknown_release(m, sink);
    }
    return kS_OK;
}

// =============================================================================
// IEnumSTATDATA / IEnumOLEVERB
// =============================================================================

GuestAddr OleHelperObjects::new_statdata_enum(Marshaler& m, std::vector<Connection> items,
                                              usize position) {
    std::shared_ptr<Object> obj;
    const GuestAddr iface = new_object(m, Kind::EnumStatData, {{
        "Vitreo_OleHelper_QueryInterface", "Vitreo_OleHelper_AddRef", "Vitreo_OleHelper_Release",
        "Vitreo_OleEnum_Next", "Vitreo_OleEnum_Skip", "Vitreo_OleEnum_Reset",
        "Vitreo_OleEnum_Clone"}}, obj);
    if (iface == 0) return 0;
    for (const auto& c : items) (void)m_com.guest_iunknown_addref(m, c.sink);
    std::lock_guard lock(m_mutex);
    obj->connections = std::move(items);  // the enumerator holds its own references
    obj->position = position;
    return iface;
}

GuestAddr OleHelperObjects::new_verb_enum(Marshaler& m, std::vector<Verb> verbs, usize position) {
    std::shared_ptr<Object> obj;
    const GuestAddr iface = new_object(m, Kind::EnumVerb, {{
        "Vitreo_OleHelper_QueryInterface", "Vitreo_OleHelper_AddRef", "Vitreo_OleHelper_Release",
        "Vitreo_OleEnum_Next", "Vitreo_OleEnum_Skip", "Vitreo_OleEnum_Reset",
        "Vitreo_OleEnum_Clone"}}, obj);
    if (iface == 0) return 0;
    std::lock_guard lock(m_mutex);
    obj->verbs = std::move(verbs);
    obj->position = position;
    return iface;
}

u32 OleHelperObjects::enum_next(Marshaler& m) {
    // HRESULT Next(ULONG celt, T* rgelt, ULONG* pceltFetched)
    auto obj = find_any(m.arg_ptr(0));
    const u32 celt = m.arg32(1);
    const GuestAddr out = m.arg_ptr(2);
    const GuestAddr fetched_ptr = m.arg_ptr(3);
    if (obj == nullptr || (obj->kind != Kind::EnumStatData && obj->kind != Kind::EnumVerb)) {
        return kE_INVALIDARG;
    }
    // Measured: celt > 1 with a NULL pceltFetched is E_INVALIDARG.
    if (celt > 1 && fetched_ptr == 0) return kE_INVALIDARG;
    if (celt > 0 && out == 0) return kE_INVALIDARG;
    const Layout& L = layout(m);
    std::vector<Connection> conns;
    std::vector<Verb> verbs;
    {
        std::lock_guard lock(m_mutex);
        const usize total = obj->kind == Kind::EnumStatData ? obj->connections.size() : obj->verbs.size();
        const usize take = std::min<usize>(celt, total - std::min(total, obj->position));
        const auto from = static_cast<std::ptrdiff_t>(obj->position);
        const auto to = static_cast<std::ptrdiff_t>(obj->position + take);
        if (obj->kind == Kind::EnumStatData) {
            conns.assign(obj->connections.begin() + from, obj->connections.begin() + to);
        } else {
            verbs.assign(obj->verbs.begin() + from, obj->verbs.begin() + to);
        }
        obj->position += take;
    }
    u32 n = 0;
    for (const Connection& c : conns) {
        const GuestAddr at = out + n * L.statdata_size;
        std::vector<u8> bytes(L.statdata_size, 0);
        std::copy(c.format.begin(), c.format.end(), bytes.begin());
        (void)m.memory().write_bytes(at, bytes.data(), bytes.size());
        if (!c.target.empty()) {
            // The caller owns (CoTaskMemFree) the STATDATA's target device copy.
            const GuestAddr td = m_com.co_task_mem_alloc_guest(c.target.size());
            if (td != 0) {
                (void)m.memory().write_bytes(td, c.target.data(), c.target.size());
                (void)m.write_ptr(at + L.fmt_ptd, td);
            }
        }
        (void)m.write_u32(at + L.sd_advf, c.advf);
        (void)m_com.guest_iunknown_addref(m, c.sink);  // caller releases pAdvSink
        (void)m.write_ptr(at + L.sd_sink, c.sink);
        (void)m.write_u32(at + L.sd_conn, c.id);
        ++n;
    }
    for (const Verb& v : verbs) {
        const GuestAddr at = out + n * L.oleverb_size;
        std::vector<u8> bytes(L.oleverb_size, 0);
        (void)m.memory().write_bytes(at, bytes.data(), bytes.size());
        (void)m.write_u32(at, static_cast<u32>(v.verb));
        (void)m.write_ptr(at + L.ov_name, task_string(m, v.name));  // CoTaskMemAlloc'd (measured)
        (void)m.write_u32(at + L.ov_flags, v.menu_flags);
        (void)m.write_u32(at + L.ov_attribs, v.attribs);
        ++n;
    }
    if (fetched_ptr != 0) (void)m.write_u32(fetched_ptr, n);
    return n == celt ? kS_OK : kS_FALSE;
}

u32 OleHelperObjects::enum_skip(Marshaler& m) {
    auto obj = find_any(m.arg_ptr(0));
    const u32 celt = m.arg32(1);
    if (obj == nullptr) return kE_INVALIDARG;
    std::lock_guard lock(m_mutex);
    const usize total = obj->kind == Kind::EnumStatData ? obj->connections.size() : obj->verbs.size();
    const usize left = total - std::min(total, obj->position);
    obj->position = std::min(total, obj->position + celt);
    return celt <= left ? kS_OK : kS_FALSE;
}

u32 OleHelperObjects::enum_reset(Marshaler& m) {
    auto obj = find_any(m.arg_ptr(0));
    if (obj == nullptr) return kE_INVALIDARG;
    std::lock_guard lock(m_mutex);
    obj->position = 0;
    return kS_OK;
}

u32 OleHelperObjects::enum_clone(Marshaler& m) {
    auto obj = find_any(m.arg_ptr(0));
    const GuestAddr out = m.arg_ptr(1);
    if (obj == nullptr || out == 0) return kE_INVALIDARG;
    std::vector<Connection> conns;
    std::vector<Verb> verbs;
    usize position = 0;
    {
        std::lock_guard lock(m_mutex);
        conns = obj->connections;
        verbs = obj->verbs;
        position = obj->position;
    }
    // Measured: the clone continues from the original's position.
    const GuestAddr e = obj->kind == Kind::EnumStatData
        ? new_statdata_enum(m, std::move(conns), position)
        : new_verb_enum(m, std::move(verbs), position);
    (void)m.write_ptr(out, e);
    return e == 0 ? kE_OUTOFMEMORY : kS_OK;
}

// =============================================================================
// Error objects
// =============================================================================

u32 OleHelperObjects::create_error_info(Marshaler& m) {
    // HRESULT CreateErrorInfo(ICreateErrorInfo** pperrinfo)
    const GuestAddr out = m.arg_ptr(0);
    if (out == 0) return kE_INVALIDARG;
    std::shared_ptr<Object> obj;
    const GuestAddr iface = new_object(m, Kind::CreateErrorInfo, {
        {"Vitreo_OleHelper_QueryInterface", "Vitreo_OleHelper_AddRef", "Vitreo_OleHelper_Release",
         "Vitreo_CreateErrorInfo_SetGUID", "Vitreo_CreateErrorInfo_SetSource",
         "Vitreo_CreateErrorInfo_SetDescription", "Vitreo_CreateErrorInfo_SetHelpFile",
         "Vitreo_CreateErrorInfo_SetHelpContext"},
        {"Vitreo_OleHelper_QueryInterface", "Vitreo_OleHelper_AddRef", "Vitreo_OleHelper_Release",
         "Vitreo_ErrorInfo_GetGUID", "Vitreo_ErrorInfo_GetSource",
         "Vitreo_ErrorInfo_GetDescription", "Vitreo_ErrorInfo_GetHelpFile",
         "Vitreo_ErrorInfo_GetHelpContext"}}, obj);
    (void)m.write_ptr(out, iface);
    return iface == 0 ? kE_OUTOFMEMORY : kS_OK;
}

u32 OleHelperObjects::set_error_info(Marshaler& m) {
    // HRESULT SetErrorInfo(ULONG dwReserved, IErrorInfo* perrinfo). Measured:
    // a nonzero dwReserved is E_INVALIDARG and changes nothing.
    if (m.arg32(0) != 0) return kE_INVALIDARG;
    const GuestAddr info = m.arg_ptr(1);
    if (info != 0) (void)m_com.guest_iunknown_addref(m, info);
    GuestAddr& slot = com_thread_error_info();
    const GuestAddr old = slot;
    slot = info;
    if (old != 0) m_com.guest_iunknown_release(m, old);
    return kS_OK;
}

u32 OleHelperObjects::get_error_info(Marshaler& m) {
    // HRESULT GetErrorInfo(ULONG dwReserved, IErrorInfo** pperrinfo).
    // Measured: a nonzero dwReserved writes NULL and is E_INVALIDARG; the
    // reference moves to the caller and the slot is cleared; S_FALSE + NULL
    // when the thread has none.
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return kE_INVALIDARG;
    if (m.arg32(0) != 0) {
        (void)m.write_ptr(out, 0);
        return kE_INVALIDARG;
    }
    GuestAddr& slot = com_thread_error_info();
    const GuestAddr info = slot;
    if (m.write_ptr(out, info).is_err()) return kE_INVALIDARG;
    slot = 0;
    return info != 0 ? kS_OK : kS_FALSE;
}

u32 OleHelperObjects::error_set_guid(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::CreateErrorInfo);
    const GuestAddr p = m.arg_ptr(1);
    auto g = m.read_struct<Guid>(p);
    if (obj == nullptr || p == 0 || g.is_err()) return kE_INVALIDARG;
    std::lock_guard lock(m_mutex);
    obj->guid = g.value();
    return kS_OK;
}

u32 OleHelperObjects::error_set_string(Marshaler& m,
                                       std::optional<std::u16string> Object::* field) {
    auto obj = find(m.arg_ptr(0), Kind::CreateErrorInfo);
    if (obj == nullptr) return kE_INVALIDARG;
    // Measured: NULL is accepted and later reads back as a NULL BSTR; ""
    // reads back as an empty (non-NULL) BSTR.
    auto text = read_wstr(m, m.arg_ptr(1));
    std::lock_guard lock(m_mutex);
    (*obj).*field = std::move(text);
    return kS_OK;
}

u32 OleHelperObjects::error_set_help_context(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::CreateErrorInfo);
    if (obj == nullptr) return kE_INVALIDARG;
    std::lock_guard lock(m_mutex);
    obj->help_context = m.arg32(1);
    return kS_OK;
}

u32 OleHelperObjects::error_get_guid(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::ErrorInfo);
    const GuestAddr out = m.arg_ptr(1);
    if (obj == nullptr || out == 0) return kE_INVALIDARG;
    Guid g{};
    {
        std::lock_guard lock(m_mutex);
        g = obj->guid;  // GUID_NULL until set (measured)
    }
    return m.write_struct<Guid>(out, g).is_ok() ? kS_OK : kE_INVALIDARG;
}

u32 OleHelperObjects::error_get_string(Marshaler& m,
                                       std::optional<std::u16string> Object::* field) {
    auto obj = find(m.arg_ptr(0), Kind::ErrorInfo);
    const GuestAddr out = m.arg_ptr(1);
    if (obj == nullptr || out == 0) return kE_INVALIDARG;
    std::optional<std::u16string> text;
    {
        std::lock_guard lock(m_mutex);
        text = (*obj).*field;
    }
    // Measured: S_OK with a NULL BSTR when unset; each call returns a new copy.
    GuestAddr bstr = 0;
    if (text) {
        bstr = alloc_bstr(m, *text);
        if (bstr == 0) {
            (void)m.write_ptr(out, 0);
            return kE_OUTOFMEMORY;
        }
    }
    (void)m.write_ptr(out, bstr);
    return kS_OK;
}

u32 OleHelperObjects::error_get_help_context(Marshaler& m) {
    auto obj = find(m.arg_ptr(0), Kind::ErrorInfo);
    const GuestAddr out = m.arg_ptr(1);
    if (obj == nullptr || out == 0) return kE_INVALIDARG;
    u32 ctx = 0;
    {
        std::lock_guard lock(m_mutex);
        ctx = obj->help_context;
    }
    return m.write_u32(out, ctx).is_ok() ? kS_OK : kE_INVALIDARG;
}

// =============================================================================
// OleRegGetUserType / OleRegEnumVerbs
// =============================================================================

u32 OleHelperObjects::ole_reg_get_user_type(Marshaler& m) {
    // HRESULT OleRegGetUserType(REFCLSID, DWORD dwFormOfType, LPOLESTR*)
    const GuestAddr clsid_ptr = m.arg_ptr(0);
    const u32 form = m.arg32(1);
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) return kE_INVALIDARG;
    (void)m.write_ptr(out, 0);  // measured: NULL on every failure
    auto clsid = m.read_struct<Guid>(clsid_ptr);
    capsule::Registry* reg = m_com.registry();
    if (clsid_ptr == 0 || clsid.is_err()) return kE_INVALIDARG;
    if (reg == nullptr) return 0x80040150u;  // REGDB_E_READREGDB
    auto key = reg->open_key(capsule::HKEY_CLASSES_ROOT, clsid_key(clsid.value()), false);
    if (key.is_err()) return kREGDB_E_CLASSNOTREG;
    std::optional<std::wstring> name;
    // Learn AuxUserType: 2 = ShortDisplayName (USERCLASSTYPE_SHORT),
    // 3 = ApplicationName (USERCLASSTYPE_APPNAME). Measured: an absent or
    // empty one falls back to the full name (the CLSID key's default value);
    // forms other than 2 and 3 (0, 1, 4) are the full name.
    if (form == 2 || form == 3) {
        auto aux = reg->open_key(key.value(), L"AuxUserType\\" + std::to_wstring(form), false);
        if (aux.is_ok()) {
            name = default_string(*reg, aux.value());
            reg->close_key(aux.value());
            if (name && name->empty()) name.reset();
        }
    }
    if (!name) {
        name = default_string(*reg, key.value());
        if (name && name->empty()) name.reset();
    }
    reg->close_key(key.value());
    // Measured: neither present (or both empty) is REGDB_E_INVALIDVALUE; the
    // ProgID's name is not consulted.
    if (!name) return kREGDB_E_INVALIDVALUE;
    const GuestAddr text = task_string(m, to_u16(*name));
    if (text == 0) return kE_OUTOFMEMORY;
    (void)m.write_ptr(out, text);
    return kS_OK;
}

u32 OleHelperObjects::ole_reg_enum_verbs(Marshaler& m) {
    // HRESULT OleRegEnumVerbs(REFCLSID, LPENUMOLEVERB*)
    const GuestAddr clsid_ptr = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return kE_INVALIDARG;
    (void)m.write_ptr(out, 0);
    auto clsid = m.read_struct<Guid>(clsid_ptr);
    capsule::Registry* reg = m_com.registry();
    if (clsid_ptr == 0 || clsid.is_err()) return kE_INVALIDARG;
    if (reg == nullptr) return 0x80040150u;  // REGDB_E_READREGDB
    auto key = reg->open_key(capsule::HKEY_CLASSES_ROOT, clsid_key(clsid.value()), false);
    if (key.is_err()) return kREGDB_E_CLASSNOTREG;
    auto verb_key = reg->open_key(key.value(), L"Verb", false);
    reg->close_key(key.value());
    if (verb_key.is_err()) return kOLEOBJ_E_NOVERBS;
    // Learn "Verb": each verb is HKCR\CLSID\{clsid}\Verb\<number> whose
    // (default) value is "name, menu_flags, verb_flags". Measured: values of
    // the Verb key itself are not verbs; no subkeys is OLEOBJ_E_NOVERBS; a
    // subkey without a default value fails the whole call with
    // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND).
    auto names = reg->enum_keys(verb_key.value());
    std::vector<Verb> verbs;
    u32 hr = kS_OK;
    if (names.is_ok()) {
        for (const std::wstring& n : names.value()) {
            auto sub = reg->open_key(verb_key.value(), n, false);
            std::optional<std::wstring> text;
            if (sub.is_ok()) {
                text = default_string(*reg, sub.value());
                reg->close_key(sub.value());
            }
            if (!text) { hr = kHRESULT_FILE_NOT_FOUND; break; }
            const std::u16string value = to_u16(*text);
            Verb v;
            v.verb = parse_long(to_u16(n));  // "+5" = 5, "07" = 7, "abc" = 0
            const usize comma = value.find(u',');
            v.name = value.substr(0, comma);  // not trimmed
            v.attribs = kDefaultVerbAttribs;
            if (comma != std::u16string::npos) {
                const std::u16string_view rest = std::u16string_view(value).substr(comma + 1);
                v.menu_flags = static_cast<u32>(parse_long(rest));
                const usize second = rest.find(u',');
                if (second != std::u16string_view::npos) {
                    v.attribs = static_cast<u32>(parse_long(rest.substr(second + 1)));
                }
            }
            verbs.push_back(std::move(v));
        }
    }
    reg->close_key(verb_key.value());
    if (hr != kS_OK) return hr;
    if (verbs.empty()) return kOLEOBJ_E_NOVERBS;
    // Measured: ascending verb number; equal numbers each report the verb of
    // the first subkey (in enumeration order) with that number.
    std::stable_sort(verbs.begin(), verbs.end(),
                     [](const Verb& a, const Verb& b) { return a.verb < b.verb; });
    for (usize i = 1; i < verbs.size(); ++i) {
        if (verbs[i].verb == verbs[i - 1].verb) verbs[i] = verbs[i - 1];
    }
    const GuestAddr e = new_verb_enum(m, std::move(verbs), 0);
    if (e == 0) return kE_OUTOFMEMORY;
    (void)m.write_ptr(out, e);
    return kS_OK;
}


// =============================================================================
// CoGetMarshalSizeMax / CoMarshalInterface (+ the CoUnmarshalInterface and
// CoReleaseMarshalData halves for the packets written here)
// =============================================================================

namespace {

constexpr u32 kCO_E_NOTINITIALIZED = 0x800401F0u;
constexpr u32 kCO_E_OBJNOTCONNECTED = 0x800401FDu;
constexpr u32 kObjrefSignature = 0x574F454Du;  // 'MEOW' ([MS-DCOM] 2.2.18)
constexpr u32 kObjrefStandard = 1, kObjrefCustom = 4;
constexpr usize kStandardObjrefSize = 68;      // measured: 24 + STDOBJREF 40 + empty DUALSTRINGARRAY 4
constexpr usize kCustomHeaderSize = 48;        // 24 + clsid + cbExtension + size
constexpr u32 kMshctxLocal = 0, kMshctxNoSharedMem = 1, kMshctxCrossCtx = 4;
constexpr u32 kMshlTableWeak = 2;
constexpr u32 kVitreoOxidMagic = 0x4F525456u;  // "VTRO": OXIDs this process exports
const Guid kIID_IMarshal{0x00000003u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
// Measured upper bounds (ole_payload_probe "sizemax" rows, x86 = x64): the
// standard marshaler's for in-process / other-machine and for local
// destinations, and what is added to a custom marshaler's own bound.
constexpr u32 kStandardSizeMax = 184, kStandardLocalSizeMax = 259, kCustomOverhead = 88;

void report_marshal_once(const std::string& what) {
    static std::mutex mutex;
    static std::vector<std::string> seen;
    std::lock_guard lock(mutex);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.push_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ole32!%s\n", what.c_str());
}

u64 rd64(const std::vector<u8>& b, usize at) {
    u64 v = 0;
    for (u32 i = 0; i < 8; ++i) v |= static_cast<u64>(b[at + i]) << (8 * i);
    return v;
}
void put64(std::vector<u8>& b, usize at, u64 v) {
    for (u32 i = 0; i < 8; ++i) b[at + i] = static_cast<u8>(v >> (8 * i));
}
u32 rd32v(const std::vector<u8>& b, usize at) {
    return static_cast<u32>(b[at]) | (static_cast<u32>(b[at + 1]) << 8) |
           (static_cast<u32>(b[at + 2]) << 16) | (static_cast<u32>(b[at + 3]) << 24);
}

}  // namespace

bool OleHelperObjects::stream_read(Marshaler& m, GuestAddr stream, std::vector<u8>& out, usize size) {
    out.assign(size, 0);
    if (size == 0) return true;
    const GuestAddr buffer = m_com.co_task_mem_alloc_guest(size + 8);
    if (buffer == 0) return false;
    (void)m.write_u32(buffer + size, 0);
    const u64 args[4] = {stream, buffer, size, buffer + size};
    const u32 hr = m_com.call_guest_slot(m, stream, 3, args, 4);  // ISequentialStream::Read
    const u32 got = m.read_u32(buffer + size).value_or(0);
    const bool ok = (hr & 0x80000000u) == 0 && got == size &&
                    m.memory().read_bytes(buffer, out.data(), size).is_ok();
    m_com.co_task_mem_free_guest(buffer);
    return ok;
}

u32 OleHelperObjects::stream_write(Marshaler& m, GuestAddr stream, const std::vector<u8>& bytes) {
    const GuestAddr buffer = m_com.co_task_mem_alloc_guest(bytes.size() + 8);
    if (buffer == 0) return kE_OUTOFMEMORY;
    (void)m.memory().write_bytes(buffer, bytes.data(), bytes.size());
    (void)m.write_u32(buffer + bytes.size(), 0);
    const u64 args[4] = {stream, buffer, bytes.size(), buffer + bytes.size()};
    const u32 hr = m_com.call_guest_slot(m, stream, 4, args, 4);  // ISequentialStream::Write
    const u32 written = m.read_u32(buffer + bytes.size()).value_or(0);
    m_com.co_task_mem_free_guest(buffer);
    if ((hr & 0x80000000u) != 0) return hr;
    return written == bytes.size() ? kS_OK : 0x80030070u;  // STG_E_MEDIUMFULL
}

GuestAddr OleHelperObjects::query(Marshaler& m, GuestAddr punk, const Guid& iid) {
    if (punk == 0) return 0;
    const GuestAddr block = m_com.co_task_mem_alloc_guest(32);
    if (block == 0) return 0;
    (void)m.write_struct<Guid>(block, iid);
    (void)m.write_ptr(block + 16, 0);
    const u64 args[3] = {punk, block, block + 16};
    const u32 hr = m_com.call_guest_slot(m, punk, 0, args, 3);
    const GuestAddr out = (hr & 0x80000000u) != 0 ? 0 : static_cast<GuestAddr>(m.read_ptr(block + 16).value_or(0));
    m_com.co_task_mem_free_guest(block);
    return out;
}

bool OleHelperObjects::apartment_entered(Marshaler& m) {
    const GuestAddr block = m_com.co_task_mem_alloc_guest(8);
    if (block == 0) return false;
    const u32 hr = static_cast<u32>(m_com.call_guest_export(
        m, "ole32.dll", "CoGetApartmentType", {block, block + 4}));
    m_com.co_task_mem_free_guest(block);
    return hr != kCO_E_NOTINITIALIZED;  // the implicit MTA counts (S_OK)
}

u32 OleHelperObjects::co_get_marshal_size_max(Marshaler& m) {
    // HRESULT CoGetMarshalSizeMax(ULONG* pulSize, REFIID, LPUNKNOWN, DWORD
    // dwDestContext, LPVOID pvDestContext, DWORD mshlflags)
    const GuestAddr size_out = m.arg_ptr(0);
    const GuestAddr riid = m.arg_ptr(1);
    const GuestAddr unk = m.arg_ptr(2);
    const u32 ctx = m.arg32(3);
    const GuestAddr pvctx = m.arg_ptr(4);
    const u32 flags = m.arg32(5);
    if (size_out == 0) return kE_INVALIDARG;
    // Measured: outside an apartment CO_E_NOTINITIALIZED with *pulSize 0;
    // NULL pUnk, an unknown context or a non-NULL pvDestContext E_INVALIDARG
    // with *pulSize untouched. The interface itself is not queried.
    if (!apartment_entered(m)) {
        (void)m.write_u32(size_out, 0);
        return kCO_E_NOTINITIALIZED;
    }
    if (unk == 0 || riid == 0 || ctx > kMshctxCrossCtx || pvctx != 0) return kE_INVALIDARG;
    const GuestAddr marshal = query(m, unk, kIID_IMarshal);
    if (marshal != 0) {
        const GuestAddr block = m_com.co_task_mem_alloc_guest(8);
        (void)m.write_u32(block, 0);
        const u64 args[7] = {marshal, riid, unk, ctx, pvctx, flags, block};
        const u32 hr = m_com.call_guest_slot(m, marshal, 4, args, 7);  // IMarshal::GetMarshalSizeMax
        const u32 inner = m.read_u32(block).value_or(0);
        m_com.co_task_mem_free_guest(block);
        m_com.guest_iunknown_release(m, marshal);
        if ((hr & 0x80000000u) != 0) return hr;
        (void)m.write_u32(size_out, inner + kCustomOverhead);
        return kS_OK;
    }
    (void)m.write_u32(size_out, ctx == kMshctxLocal || ctx == kMshctxNoSharedMem
                                    ? kStandardLocalSizeMax : kStandardSizeMax);
    return kS_OK;
}

u32 OleHelperObjects::co_marshal_interface(Marshaler& m) {
    // HRESULT CoMarshalInterface(LPSTREAM, REFIID, LPUNKNOWN, DWORD
    // dwDestContext, LPVOID pvDestContext, DWORD mshlflags)
    const GuestAddr stream = m.arg_ptr(0);
    const GuestAddr riid = m.arg_ptr(1);
    const GuestAddr unk = m.arg_ptr(2);
    const u32 ctx = m.arg32(3);
    const GuestAddr pvctx = m.arg_ptr(4);
    const u32 flags = m.arg32(5);
    if (!apartment_entered(m)) return kCO_E_NOTINITIALIZED;
    auto iid = m.read_struct<Guid>(riid);
    if (stream == 0 || unk == 0 || riid == 0 || iid.is_err() || ctx > kMshctxCrossCtx || pvctx != 0) {
        return kE_INVALIDARG;  // measured for each
    }
    // Measured: the interface being marshaled is queried first;
    // E_NOINTERFACE when the object lacks it.
    const GuestAddr iface = query(m, unk, iid.value());
    if (iface == 0) return kE_NOINTERFACE;
    const GuestAddr marshal = query(m, unk, kIID_IMarshal);
    if (marshal != 0) {
        // Learn: custom marshaling -- GetUnmarshalClass, the size, the
        // OBJREF_CUSTOM header ([MS-DCOM] 2.2.18.6), then MarshalInterface.
        const GuestAddr block = m_com.co_task_mem_alloc_guest(24);
        const u64 cargs[7] = {marshal, riid, unk, ctx, pvctx, flags, block};
        u32 hr = m_com.call_guest_slot(m, marshal, 3, cargs, 7);
        std::vector<u8> header(kCustomHeaderSize, 0);
        if ((hr & 0x80000000u) == 0) {
            (void)m.memory().read_bytes(block, header.data() + 24, 16);
            (void)m.write_u32(block + 16, 0);
            const u64 sargs[7] = {marshal, riid, unk, ctx, pvctx, flags, block + 16};
            hr = m_com.call_guest_slot(m, marshal, 4, sargs, 7);
        }
        if ((hr & 0x80000000u) == 0) {
            put32(header, 0, kObjrefSignature);
            put32(header, 4, kObjrefCustom);
            std::memcpy(header.data() + 8, &iid.value(), 16);
            put32(header, 40, 0);  // cbExtension
            put32(header, 44, m.read_u32(block + 16).value_or(0));
            hr = stream_write(m, stream, header);
        }
        if ((hr & 0x80000000u) == 0) {
            const u64 margs[7] = {marshal, stream, riid, unk, ctx, pvctx, flags};
            hr = m_com.call_guest_slot(m, marshal, 5, margs, 7);
        }
        m_com.co_task_mem_free_guest(block);
        m_com.guest_iunknown_release(m, marshal);
        m_com.guest_iunknown_release(m, iface);
        return hr;
    }
    // Standard marshaling: an OBJREF_STANDARD ([MS-DCOM] 2.2.18.4) whose
    // OXID names this process and whose OID names the exported interface.
    // Measured: 68 bytes, STDOBJREF flags 0, cPublicRefs 5, no string
    // bindings; the object gains the reference the packet holds.
    u64 oid = 0;
    {
        std::lock_guard lock(m_mutex);
        oid = m_next_oid++;
        m_exported[oid] = Exported{iface, flags};
    }
    if (flags == kMshlTableWeak) m_com.guest_iunknown_release(m, iface);
    if (ctx == kMshctxLocal || ctx == 2) {
        report_marshal_once("CoMarshalInterface: a packet for another process or machine (no DCOM "
                            "object exporter; only this process can unmarshal it)");
    }
    std::vector<u8> packet(kStandardObjrefSize, 0);
    put32(packet, 0, kObjrefSignature);
    put32(packet, 4, kObjrefStandard);
    std::memcpy(packet.data() + 8, &iid.value(), 16);
    put32(packet, 24, 0);
    put32(packet, 28, 5);
    const u64 oxid = kVitreoOxidMagic | (static_cast<u64>(static_cast<u32>(::getpid())) << 32);
    put64(packet, 32, oxid);
    put64(packet, 40, oid);
    put64(packet, 48, oid);
    put64(packet, 56, oxid);
    const u32 hr = stream_write(m, stream, packet);
    if ((hr & 0x80000000u) != 0) {
        GuestAddr held = 0;
        {
            std::lock_guard lock(m_mutex);
            m_exported.erase(oid);
            held = flags == kMshlTableWeak ? 0 : iface;
        }
        if (held != 0) m_com.guest_iunknown_release(m, held);
    }
    return hr;
}

u32 OleHelperObjects::co_disconnect_object(Marshaler& m) {
    // HRESULT CoDisconnectObject(LPUNKNOWN pUnk, DWORD dwReserved)
    // Learn: disconnects every remote connection kept for the object's
    // interface pointers; the stub manager releases the references its
    // marshaled packets held. Measured (ole_active_object_probe, x86 = x64):
    // a NULL object E_INVALIDARG (before the apartment check); no apartment
    // CO_E_NOTINITIALIZED; a non-zero dwReserved E_INVALIDARG; an object
    // with no connections S_OK. The references of its NORMAL and
    // TABLESTRONG packets are released at once; those packets then fail to
    // unmarshal with CO_E_OBJNOTCONNECTED and CoReleaseMarshalData accepts
    // them.
    const GuestAddr punk = m.arg_ptr(0);
    if (punk == 0) return kE_INVALIDARG;
    if (!apartment_entered(m)) return kCO_E_NOTINITIALIZED;
    if (m.arg32(1) != 0) return kE_INVALIDARG;
    const GuestAddr identity = query(m, punk, kIID_IUnknown);
    if (identity == 0) return kS_OK;
    m_com.guest_iunknown_release(m, identity);
    std::vector<std::pair<u64, Exported>> exported;
    {
        std::lock_guard lock(m_mutex);
        exported.assign(m_exported.begin(), m_exported.end());
    }
    std::vector<GuestAddr> to_release;
    for (const auto& [oid, e] : exported) {
        const GuestAddr id = query(m, e.iface, kIID_IUnknown);
        if (id == 0) continue;
        m_com.guest_iunknown_release(m, id);
        if (id != identity) continue;
        std::lock_guard lock(m_mutex);
        if (m_exported.erase(oid) == 0) continue;
        m_disconnected.insert(oid);
        if (e.flags != kMshlTableWeak) to_release.push_back(e.iface);
    }
    for (const GuestAddr iface : to_release) m_com.guest_iunknown_release(m, iface);
    return kS_OK;
}

u32 OleHelperObjects::is_equal_guid(Marshaler& m) {
    // BOOL IsEqualGUID(REFGUID rguid1, REFGUID rguid2): the ole32 export of
    // the guiddef.h comparison, TRUE when all 16 bytes match.
    u8 a[16], b[16];
    if (m.memory().read_bytes(m.arg_ptr(0), a, 16).is_err() ||
        m.memory().read_bytes(m.arg_ptr(1), b, 16).is_err())
        return 0;
    return std::memcmp(a, b, 16) == 0 ? 1u : 0u;
}

std::optional<u32> OleHelperObjects::unmarshal_objref(Marshaler& m, GuestAddr stream,
                                                      const std::vector<u8>& header,
                                                      GuestAddr riid, GuestAddr out) {
    if (header.size() < 24 || rd32v(header, 0) != kObjrefSignature) return std::nullopt;
    const u32 kind = rd32v(header, 4);
    // IID_NULL asks for the interface the OBJREF carries.
    Guid want{};
    std::memcpy(&want, header.data() + 8, 16);
    auto requested = m.read_struct<Guid>(riid);
    if (requested.is_ok() && !guid_equal(requested.value(), Guid{})) want = requested.value();
    if (kind == kObjrefStandard) {
        std::vector<u8> rest;
        if (!stream_read(m, stream, rest, kStandardObjrefSize - 24)) return std::nullopt;
        const u64 oxid = rd64(rest, 8);
        if (oxid != (kVitreoOxidMagic | (static_cast<u64>(static_cast<u32>(::getpid())) << 32))) {
            return std::nullopt;  // another process's object: the caller reports it
        }
        const u64 oid = rd64(rest, 16);
        Exported e{};
        bool found = false;
        {
            std::lock_guard lock(m_mutex);
            auto it = m_exported.find(oid);
            if (it != m_exported.end()) {
                e = it->second;
                found = true;
                // Measured: a normal packet unmarshals once; table packets
                // until CoReleaseMarshalData.
                if (e.flags == 0) m_exported.erase(it);
            }
        }
        if (!found) return kCO_E_OBJNOTCONNECTED;
        const GuestAddr result = query(m, e.iface, want);
        if (e.flags == 0) m_com.guest_iunknown_release(m, e.iface);
        if (result == 0) return kE_NOINTERFACE;
        (void)m.write_ptr(out, result);
        return kS_OK;
    }
    if (kind == kObjrefCustom) {
        std::vector<u8> rest;
        if (!stream_read(m, stream, rest, kCustomHeaderSize - 24)) return 0x8003001Eu;  // STG_E_READFAULT
        const usize extension = rd32v(rest, 16);
        if (extension != 0) {
            std::vector<u8> skip;
            if (!stream_read(m, stream, skip, extension)) return 0x8003001Eu;
        }
        // Learn: the unmarshal class is created in process and its
        // IMarshal::UnmarshalInterface reads the rest (measured: an
        // unregistered class is REGDB_E_CLASSNOTREG).
        const GuestAddr block = m_com.co_task_mem_alloc_guest(48);
        (void)m.memory().write_bytes(block, rest.data(), 16);
        (void)m.write_struct<Guid>(block + 16, kIID_IMarshal);
        (void)m.write_ptr(block + 32, 0);
        u32 hr = static_cast<u32>(m_com.call_guest_export(
            m, "ole32.dll", "CoCreateInstance", {block, 0, 1, block + 16, block + 32}));
        const GuestAddr marshal = static_cast<GuestAddr>(m.read_ptr(block + 32).value_or(0));
        if ((hr & 0x80000000u) == 0 && marshal != 0) {
            (void)m.write_struct<Guid>(block + 16, want);
            const u64 args[4] = {marshal, stream, block + 16, out};
            hr = m_com.call_guest_slot(m, marshal, 6, args, 4);  // IMarshal::UnmarshalInterface
            m_com.guest_iunknown_release(m, marshal);
        }
        m_com.co_task_mem_free_guest(block);
        return hr;
    }
    return std::nullopt;
}

std::optional<u32> OleHelperObjects::release_objref(Marshaler& m, GuestAddr stream) {
    std::vector<u8> header;
    if (!stream_read(m, stream, header, 24) || rd32v(header, 0) != kObjrefSignature) return std::nullopt;
    if (rd32v(header, 4) == kObjrefStandard) {
        std::vector<u8> rest;
        if (!stream_read(m, stream, rest, kStandardObjrefSize - 24)) return std::nullopt;
        if (rd64(rest, 8) != (kVitreoOxidMagic | (static_cast<u64>(static_cast<u32>(::getpid())) << 32))) {
            return std::nullopt;
        }
        Exported e{};
        {
            std::lock_guard lock(m_mutex);
            auto it = m_exported.find(rd64(rest, 16));
            if (it == m_exported.end()) {
                // Measured: the packet of a disconnected object is released
                // with S_OK (ole_active_object_probe
                // releasemarshaldata-after-disconnect).
                return m_disconnected.erase(rd64(rest, 16)) != 0 ? kS_OK : kCO_E_OBJNOTCONNECTED;
            }
            e = it->second;
            m_exported.erase(it);
        }
        if (e.flags != kMshlTableWeak) m_com.guest_iunknown_release(m, e.iface);
        return kS_OK;
    }
    if (rd32v(header, 4) == kObjrefCustom) {
        std::vector<u8> rest;
        if (!stream_read(m, stream, rest, kCustomHeaderSize - 24)) return 0x8003001Eu;
        const GuestAddr block = m_com.co_task_mem_alloc_guest(48);
        (void)m.memory().write_bytes(block, rest.data(), 16);
        (void)m.write_struct<Guid>(block + 16, kIID_IMarshal);
        (void)m.write_ptr(block + 32, 0);
        u32 hr = static_cast<u32>(m_com.call_guest_export(
            m, "ole32.dll", "CoCreateInstance", {block, 0, 1, block + 16, block + 32}));
        const GuestAddr marshal = static_cast<GuestAddr>(m.read_ptr(block + 32).value_or(0));
        if ((hr & 0x80000000u) == 0 && marshal != 0) {
            const u64 args[2] = {marshal, stream};
            hr = m_com.call_guest_slot(m, marshal, 7, args, 2);  // IMarshal::ReleaseMarshalData
            m_com.guest_iunknown_release(m, marshal);
        }
        m_com.co_task_mem_free_guest(block);
        return hr;
    }
    return std::nullopt;
}

// =============================================================================
// CoRegisterChannelHook / OleQueryLinkFromData / StgCreateStorageEx
// =============================================================================

u32 OleHelperObjects::co_register_channel_hook(Marshaler& m) {
    // HRESULT CoRegisterChannelHook(REFGUID ExtensionUuid, IChannelHook*).
    // Measured: S_OK and one reference per registration (a second
    // registration of the same extension keeps both). Windows faults on a
    // NULL hook; Vitreo returns E_INVALIDARG.
    auto ext = m.read_struct<Guid>(m.arg_ptr(0));
    const GuestAddr hook = m.arg_ptr(1);
    if (m.arg_ptr(0) == 0 || ext.is_err() || hook == 0) return kE_INVALIDARG;
    (void)m_com.guest_iunknown_addref(m, hook);
    {
        std::lock_guard lock(m_mutex);
        m_channel_hooks.emplace_back(ext.value(), hook);
    }
    report_marshal_once("CoRegisterChannelHook: registered hooks are never called (Vitreo makes "
                        "no ORPC channel calls between apartments, and its cross-process calls do "
                        "not carry channel-hook data)");
    return kS_OK;
}

u32 OleHelperObjects::ole_query_link_from_data(Marshaler& m) {
    // HRESULT OleQueryLinkFromData(LPDATAOBJECT). Measured: one
    // IDataObject::EnumFormatEtc(DATADIR_GET), S_OK when a "Link Source"
    // format is listed (any medium), S_FALSE otherwise, also when the
    // enumeration fails; NULL is E_INVALIDARG. Before OleInitialize ole32
    // does not know the OLE clipboard formats and answers S_FALSE.
    const GuestAddr data = m.arg_ptr(0);
    if (data == 0) return kE_INVALIDARG;
    const Layout& L = layout(m);
    const GuestAddr block = m_com.co_task_mem_alloc_guest(64 + L.fmt_size);
    if (block == 0) return kE_OUTOFMEMORY;
    (void)m.write_ptr(block, 0);
    const u64 eargs[3] = {data, 1 /*DATADIR_GET*/, block};
    const u32 hr = m_com.call_guest_slot(m, data, 8, eargs, 3);  // EnumFormatEtc
    const GuestAddr en = static_cast<GuestAddr>(m.read_ptr(block).value_or(0));
    u32 link_source = 0;
    if (m_com.thread_ole_initialized(m)) {
        const std::u16string name = u"Link Source";
        const GuestAddr text = task_string(m, name);
        link_source = static_cast<u32>(m_com.call_guest_export(m, "user32.dll", "RegisterClipboardFormatW", {text})) & 0xFFFFu;
        m_com.co_task_mem_free_guest(text);
    }
    bool found = false;
    if ((hr & 0x80000000u) == 0 && en != 0) {
        for (u32 guard = 0; guard < 4096; ++guard) {
            (void)m.write_u32(block + 8, 0);
            const u64 nargs[4] = {en, 1, block + 16, block + 8};
            if (m_com.call_guest_slot(m, en, 3, nargs, 4) != kS_OK) break;  // IEnumFORMATETC::Next
            const u16 cf = m.read_u16(block + 16).value_or(0);
            const GuestAddr ptd = static_cast<GuestAddr>(m.read_ptr(block + 16 + L.fmt_ptd).value_or(0));
            if (ptd != 0) m_com.co_task_mem_free_guest(ptd);  // the caller owns ptd copies
            if (link_source != 0 && cf == link_source) { found = true; break; }
        }
        m_com.guest_iunknown_release(m, en);
    }
    m_com.co_task_mem_free_guest(block);
    return found ? kS_OK : kS_FALSE;
}

u32 OleHelperObjects::stg_create_storage_ex(Marshaler& m) {
    // HRESULT StgCreateStorageEx(const WCHAR* pwcsName, DWORD grfMode, DWORD
    // stgfmt, DWORD grfAttrs, STGOPTIONS*, PSECURITY_DESCRIPTOR, REFIID,
    // void** ppObjectOpen)
    constexpr u32 STGFMT_STORAGE = 0, STGFMT_FILE = 3, STGFMT_DOCFILE = 5;
    constexpr u32 STG_E_INVALIDFUNCTION = 0x80030001u, STG_E_INVALIDPARAMETER = 0x80030057u,
                  STG_E_INVALIDFLAG = 0x800300FFu;
    constexpr u32 FILE_FLAG_NO_BUFFERING = 0x20000000u;
    constexpr u32 STGM_READWRITE_MASK = 0x3u;
    constexpr u32 STGM_TRANSACTED = 0x00010000u;
    const GuestAddr name = m.arg_ptr(0);
    const u32 mode = m.arg32(1);
    const u32 fmt = m.arg32(2);
    const u32 attrs = m.arg32(3);
    const GuestAddr options = m.arg_ptr(4);
    const GuestAddr security = m.arg_ptr(5);
    const GuestAddr riid = m.arg_ptr(6);
    const GuestAddr out = m.arg_ptr(7);
    if (out == 0) return 0x80030009u;  // STG_E_INVALIDPOINTER
    (void)m.write_ptr(out, 0);
    auto iid = m.read_struct<Guid>(riid);
    if (riid == 0 || iid.is_err()) return STG_E_INVALIDPARAMETER;
    // Measured (ole_payload_probe "stgcreatestorageex" rows): STGFMT_ANY and
    // undefined formats are STG_E_INVALIDPARAMETER; nonzero grfAttrs other
    // than FILE_FLAG_NO_BUFFERING STG_E_INVALIDFLAG; NO_BUFFERING with a
    // 512-byte sector STG_E_INVALIDPARAMETER; a direct-mode read-only create
    // STG_E_INVALIDFLAG; sector sizes other than 512 / 4096
    // STG_E_INVALIDPARAMETER.
    if (fmt != STGFMT_STORAGE && fmt != STGFMT_FILE && fmt != STGFMT_DOCFILE) return STG_E_INVALIDPARAMETER;
    if (attrs != 0 && !(fmt == STGFMT_DOCFILE && attrs == FILE_FLAG_NO_BUFFERING)) return STG_E_INVALIDFLAG;
    u32 sector = 512;
    if (options != 0) sector = m.read_u32(options + 4).value_or(0);  // STGOPTIONS.ulSectorSize
    if (sector != 512 && sector != 4096) return STG_E_INVALIDPARAMETER;
    if (attrs == FILE_FLAG_NO_BUFFERING && sector == 512) return STG_E_INVALIDPARAMETER;
    if ((mode & STGM_READWRITE_MASK) == 0 && (mode & STGM_TRANSACTED) == 0) return STG_E_INVALIDFLAG;
    const Guid kIID_IStorage{0x0000000Bu, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
    const Guid kIID_IPropertySetStorage{0x0000013Au, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
    if (fmt == STGFMT_FILE) {
        // Measured: IStorage is E_NOINTERFACE; IPropertySetStorage is the
        // NTFS property-set implementation, which Vitreo does not have.
        if (guid_equal(iid.value(), kIID_IStorage)) return kE_NOINTERFACE;
        report_marshal_once("StgCreateStorageEx: STGFMT_FILE (NTFS property sets)");
        return STG_E_INVALIDFUNCTION;
    }
    if (sector == 4096 || attrs != 0) {
        report_marshal_once("StgCreateStorageEx: 4096-byte sector (version 4) compound files");
        return STG_E_INVALIDFUNCTION;
    }
    if (security != 0) {
        report_marshal_once("StgCreateStorageEx: a security descriptor for the new file");
        return STG_E_INVALIDFUNCTION;
    }
    // A compound file: StgCreateDocfile's (reserved 0), then the interface asked for.
    const GuestAddr block = m_com.co_task_mem_alloc_guest(16);
    if (block == 0) return kE_OUTOFMEMORY;
    (void)m.write_ptr(block, 0);
    const u32 hr = static_cast<u32>(m_com.call_guest_export(
        m, "ole32.dll", "StgCreateDocfile", {name, mode, 0, block}));
    const GuestAddr storage = static_cast<GuestAddr>(m.read_ptr(block).value_or(0));
    m_com.co_task_mem_free_guest(block);
    if ((hr & 0x80000000u) != 0 || storage == 0) return hr;
    const GuestAddr result = query(m, storage, iid.value());
    m_com.guest_iunknown_release(m, storage);
    if (result == 0) {
        if (guid_equal(iid.value(), kIID_IPropertySetStorage)) {
            report_marshal_once("StgCreateStorageEx: IPropertySetStorage on a compound file");
        }
        return kE_NOINTERFACE;  // measured for IStream
    }
    (void)m.write_ptr(out, result);
    return kS_OK;
}

// =============================================================================
// Export table
// =============================================================================

void OleHelperObjects::append_thunks(DllExports& exports) {
    const auto add = [&exports](const char* name, u16 stack_bytes, auto&& fn) {
        exports.entries.push_back(ExportEntry{name, 0,
            [fn = std::forward<decltype(fn)>(fn)](Marshaler& m) { m.set_return(fn(m)); },
            stack_bytes});
    };
    // Public exports (SDK ole2.h / objbase.h / oleauto.h prototypes).
    add("CreateBindCtx", 8, [this](Marshaler& m) { return create_bind_ctx(m); });
    add("CreateDataAdviseHolder", 4, [this](Marshaler& m) { return create_data_advise_holder(m); });
    add("CreateOleAdviseHolder", 4, [this](Marshaler& m) { return create_ole_advise_holder(m); });
    add("CreateErrorInfo", 4, [this](Marshaler& m) { return create_error_info(m); });
    add("SetErrorInfo", 8, [this](Marshaler& m) { return set_error_info(m); });
    add("GetErrorInfo", 8, [this](Marshaler& m) { return get_error_info(m); });
    add("OleRegGetUserType", 12, [this](Marshaler& m) { return ole_reg_get_user_type(m); });
    add("OleRegEnumVerbs", 8, [this](Marshaler& m) { return ole_reg_enum_verbs(m); });
    add("CoGetMarshalSizeMax", 24, [this](Marshaler& m) { return co_get_marshal_size_max(m); });
    add("CoMarshalInterface", 24, [this](Marshaler& m) { return co_marshal_interface(m); });
    add("CoDisconnectObject", 8, [this](Marshaler& m) { return co_disconnect_object(m); });
    add("IsEqualGUID", 8, [this](Marshaler& m) { return is_equal_guid(m); });
    add("CoRegisterChannelHook", 8, [this](Marshaler& m) { return co_register_channel_hook(m); });
    add("OleQueryLinkFromData", 4, [this](Marshaler& m) { return ole_query_link_from_data(m); });
    add("StgCreateStorageEx", 32, [this](Marshaler& m) { return stg_create_storage_ex(m); });

    add("Vitreo_OleHelper_QueryInterface", 12, [this](Marshaler& m) { return query_interface(m); });
    add("Vitreo_OleHelper_AddRef", 4, [this](Marshaler& m) { return add_ref(m); });
    add("Vitreo_OleHelper_Release", 4, [this](Marshaler& m) { return release(m); });
    // IBindCtx (objidl.h order after IUnknown).
    add("Vitreo_BindCtx_RegisterObjectBound", 8, [this](Marshaler& m) { return bind_register_bound(m); });
    add("Vitreo_BindCtx_RevokeObjectBound", 8, [this](Marshaler& m) { return bind_revoke_bound(m); });
    add("Vitreo_BindCtx_ReleaseBoundObjects", 4, [this](Marshaler& m) { return bind_release_bound(m); });
    add("Vitreo_BindCtx_SetBindOptions", 8, [this](Marshaler& m) { return bind_set_options(m); });
    add("Vitreo_BindCtx_GetBindOptions", 8, [this](Marshaler& m) { return bind_get_options(m); });
    add("Vitreo_BindCtx_GetRunningObjectTable", 8, [this](Marshaler& m) { return bind_get_rot(m); });
    add("Vitreo_BindCtx_RegisterObjectParam", 12, [this](Marshaler& m) { return bind_register_param(m); });
    add("Vitreo_BindCtx_GetObjectParam", 12, [this](Marshaler& m) { return bind_get_param(m); });
    add("Vitreo_BindCtx_EnumObjectParam", 8, [this](Marshaler& m) { return bind_enum_param(m); });
    add("Vitreo_BindCtx_RevokeObjectParam", 8, [this](Marshaler& m) { return bind_revoke_param(m); });
    // IDataAdviseHolder (objidl.h).
    add("Vitreo_DataAdviseHolder_Advise", 24, [this](Marshaler& m) { return data_advise(m); });
    add("Vitreo_DataAdviseHolder_Unadvise", 8, [this](Marshaler& m) { return data_unadvise(m); });
    add("Vitreo_DataAdviseHolder_EnumAdvise", 8, [this](Marshaler& m) { return data_enum_advise(m); });
    add("Vitreo_DataAdviseHolder_SendOnDataChange", 16, [this](Marshaler& m) { return data_send(m); });
    // IOleAdviseHolder (oleidl.h).
    add("Vitreo_OleAdviseHolder_Advise", 12, [this](Marshaler& m) { return ole_advise(m); });
    add("Vitreo_OleAdviseHolder_Unadvise", 8, [this](Marshaler& m) { return ole_unadvise(m); });
    add("Vitreo_OleAdviseHolder_EnumAdvise", 8, [this](Marshaler& m) { return ole_enum_advise(m); });
    add("Vitreo_OleAdviseHolder_SendOnRename", 8, [this](Marshaler& m) { return ole_send(m, kSlotOnRename, true); });
    add("Vitreo_OleAdviseHolder_SendOnSave", 4, [this](Marshaler& m) { return ole_send(m, kSlotOnSave, false); });
    add("Vitreo_OleAdviseHolder_SendOnClose", 4, [this](Marshaler& m) { return ole_send(m, kSlotOnClose, false); });
    // IEnumSTATDATA / IEnumOLEVERB (Next, Skip, Reset, Clone).
    add("Vitreo_OleEnum_Next", 16, [this](Marshaler& m) { return enum_next(m); });
    add("Vitreo_OleEnum_Skip", 8, [this](Marshaler& m) { return enum_skip(m); });
    add("Vitreo_OleEnum_Reset", 4, [this](Marshaler& m) { return enum_reset(m); });
    add("Vitreo_OleEnum_Clone", 8, [this](Marshaler& m) { return enum_clone(m); });
    // ICreateErrorInfo / IErrorInfo (oaidl.h).
    add("Vitreo_CreateErrorInfo_SetGUID", 8, [this](Marshaler& m) { return error_set_guid(m); });
    add("Vitreo_CreateErrorInfo_SetSource", 8, [this](Marshaler& m) { return error_set_string(m, &Object::source); });
    add("Vitreo_CreateErrorInfo_SetDescription", 8, [this](Marshaler& m) { return error_set_string(m, &Object::description); });
    add("Vitreo_CreateErrorInfo_SetHelpFile", 8, [this](Marshaler& m) { return error_set_string(m, &Object::help_file); });
    add("Vitreo_CreateErrorInfo_SetHelpContext", 8, [this](Marshaler& m) { return error_set_help_context(m); });
    add("Vitreo_ErrorInfo_GetGUID", 8, [this](Marshaler& m) { return error_get_guid(m); });
    add("Vitreo_ErrorInfo_GetSource", 8, [this](Marshaler& m) { return error_get_string(m, &Object::source); });
    add("Vitreo_ErrorInfo_GetDescription", 8, [this](Marshaler& m) { return error_get_string(m, &Object::description); });
    add("Vitreo_ErrorInfo_GetHelpFile", 8, [this](Marshaler& m) { return error_get_string(m, &Object::help_file); });
    add("Vitreo_ErrorInfo_GetHelpContext", 8, [this](Marshaler& m) { return error_get_help_context(m); });
}

}  // namespace vitreo::winapi::ole32
