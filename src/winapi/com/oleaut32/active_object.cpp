// SPDX-License-Identifier: LGPL-2.1-only
/// @file active_object.cpp
/// @brief RegisterActiveObject / RevokeActiveObject / GetActiveObject.
///
/// Contract: Microsoft Learn (oleauto.h) and the Windows 11 measurements in
/// tests/oracle_data/ole_active_object_probe{64,32}.expected (x86 = x64,
/// recorded by tools/oracle_probe/ole_active_object_probe.c):
///  * The active object of a class is the running-object-table entry for
///    the item moniker "!" + "{CLSID}" (the ROT answers for it directly).
///  * Without COM initialised all three fail with CO_E_NOTINITIALIZED,
///    outputs untouched. RegisterActiveObject with a NULL object fails with
///    E_INVALIDARG (cookie untouched).
///  * ACTIVEOBJECT_WEAK (bit 0) keeps no reference to the object; any other
///    flags value registers strongly. A second registration of the class
///    succeeds with the ROT's MK_S_MONIKERALREADYREGISTERED.
///  * GetActiveObject ignores pvReserved; with no registration it sets
///    *ppunk to NULL and returns MK_E_UNAVAILABLE.
///  * RevokeActiveObject of an unknown cookie (0, or revoked) fails with
///    E_INVALIDARG.

#include "winapi/com/oleaut32/oleaut32.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <cstdio>
#include <string>

namespace vitreo::winapi::inline oleaut32 {

namespace {
constexpr u32 kS_OK = 0;
constexpr u32 kE_INVALIDARG = 0x80070057u;
constexpr u32 kE_UNEXPECTED = 0x8000FFFFu;
constexpr u32 kE_OUTOFMEMORY = 0x8007000Eu;
constexpr u32 kCO_E_NOTINITIALIZED = 0x800401F0u;
constexpr u32 kMK_E_UNAVAILABLE = 0x800401E3u;
constexpr u32 kACTIVEOBJECT_WEAK = 1;
constexpr u32 kROTFLAGS_REGISTRATIONKEEPSALIVE = 1;
// IRunningObjectTable vtable slots (objidl.h).
constexpr u32 kRotRegister = 3, kRotRevoke = 4, kRotGetObject = 6;
constexpr u32 kRelease = 2, kAddRef = 1;

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }
}  // namespace

u64 OleAut32Manager::call_export(Marshaler& m, const char* dll, const char* name,
                                 std::initializer_list<u64> args) {
    if (m_thunks == nullptr || !m_guest_call) return kE_UNEXPECTED;
    auto fn = m_thunks->get_thunk_address(dll, name);
    if (fn.is_err()) return kE_UNEXPECTED;
    std::vector<u64> values(args);
    return m_guest_call(fn.value(), values.data(), values.size(), m.cpu_is_64bit());
}

u64 OleAut32Manager::call_function(Marshaler& m, GuestAddr fn, std::initializer_list<u64> args) {
    if (fn == 0 || !m_guest_call) return kE_UNEXPECTED;
    std::vector<u64> values(args);
    return m_guest_call(fn, values.data(), values.size(), m.cpu_is_64bit());
}

namespace {

/// The guest method in @p slot of the interface at @p object.
GuestAddr method(Marshaler& m, GuestAddr object, u32 slot) {
    const u32 size = m.cpu_is_64bit() ? 8u : 4u;
    auto vtable = m.read_ptr(object);
    if (vtable.is_err() || vtable.value() == 0) return 0;
    auto fn = m.read_ptr(static_cast<GuestAddr>(vtable.value()) + slot * size);
    return fn.is_ok() ? static_cast<GuestAddr>(fn.value()) : 0;
}

/// "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" of the GUID at @p address.
bool clsid_text(Marshaler& m, GuestAddr address, std::string& out) {
    u8 g[16];
    if (address == 0 || m.memory().read_bytes(address, g, 16).is_err()) return false;
    char text[40];
    std::snprintf(text, sizeof(text), "{%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g[3],
                  g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    out = text;
    return true;
}

}  // namespace

/// Shared set-up: COM initialised, a scratch block, the ROT and (when
/// @p clsid is non-zero) the class's item moniker. Returns 0 or the HRESULT.
#define VITREO_ACTIVE_SETUP(clsid)                                                                     \
    const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;                                                         \
    const GuestAddr scratch = static_cast<GuestAddr>(call_export(m, "ole32.dll", "CoTaskMemAlloc", {256})); \
    if (scratch == 0 || scratch == kE_UNEXPECTED) return kE_OUTOFMEMORY;                                \
    struct Cleanup {                                                                                    \
        OleAut32Manager* self; Marshaler* m; GuestAddr scratch; GuestAddr rot = 0, moniker = 0;          \
        ~Cleanup() {                                                                                    \
            if (moniker) (void)self->call_function(*m, method(*m, moniker, kRelease), {moniker});       \
            if (rot) (void)self->call_function(*m, method(*m, rot, kRelease), {rot});                   \
            (void)self->call_export(*m, "ole32.dll", "CoTaskMemFree", {scratch});                       \
        }                                                                                               \
    } cleanup{this, &m, scratch};                                                                       \
    {                                                                                                   \
        const u32 apt = static_cast<u32>(call_export(m, "ole32.dll", "CoGetApartmentType",            \
                                                     {scratch, scratch + 4}));                          \
        if (apt == kCO_E_NOTINITIALIZED) return kCO_E_NOTINITIALIZED;                                  \
    }                                                                                                   \
    if (const u32 hr = static_cast<u32>(call_export(m, "ole32.dll", "GetRunningObjectTable", {0, scratch})); \
        failed(hr))                                                                                     \
        return hr;                                                                                      \
    cleanup.rot = static_cast<GuestAddr>(m.read_ptr(scratch).value_or(0));                             \
    if ((clsid) != 0) {                                                                                 \
        std::string text;                                                                               \
        if (!clsid_text(m, (clsid), text)) return kE_INVALIDARG;                                        \
        (void)m.write_wide_string(scratch + 64, "!");                                                   \
        (void)m.write_wide_string(scratch + 72, text);                                                  \
        if (const u32 hr = static_cast<u32>(call_export(m, "ole32.dll", "CreateItemMoniker",            \
                                                        {scratch + 64, scratch + 72, scratch}));        \
            failed(hr))                                                                                 \
            return hr;                                                                                  \
        cleanup.moniker = static_cast<GuestAddr>(m.read_ptr(scratch).value_or(0));                     \
    }                                                                                                   \
    (void)ptr;

u32 OleAut32Manager::register_active_object(Marshaler& m) {
    // HRESULT RegisterActiveObject(IUnknown* punk, REFCLSID rclsid,
    //     DWORD dwFlags, DWORD* pdwRegister)
    const GuestAddr punk = m.arg_ptr(0);
    const GuestAddr clsid = m.arg_ptr(1);
    const u32 flags = m.arg32(2);
    const GuestAddr cookie_out = m.arg_ptr(3);
    VITREO_ACTIVE_SETUP(clsid)
    if (punk == 0 || cookie_out == 0) return kE_INVALIDARG;
    const bool weak = (flags & kACTIVEOBJECT_WEAK) != 0;
    const u32 rot_flags = weak ? 0u : kROTFLAGS_REGISTRATIONKEEPSALIVE;
    const u32 hr = static_cast<u32>(call_function(
        m, method(m, cleanup.rot, kRotRegister), {cleanup.rot, rot_flags, punk, cleanup.moniker, scratch + 16}));
    if (failed(hr)) return hr;
    const u32 cookie = m.read_u32(scratch + 16).value_or(0);
    if (weak) {
        // The table keeps no reference of its own to a weak registration.
        (void)call_function(m, method(m, punk, kRelease), {punk});
        std::lock_guard lock(m_active_mutex);
        m_weak_active_cookies.emplace_back(cookie, punk);
    }
    (void)m.write_u32(cookie_out, cookie);
    return hr;
}

u32 OleAut32Manager::revoke_active_object(Marshaler& m) {
    // HRESULT RevokeActiveObject(DWORD dwRegister, void* pvReserved)
    const u32 cookie = m.arg32(0);
    VITREO_ACTIVE_SETUP(GuestAddr{0})
    GuestAddr weak_object = 0;
    {
        std::lock_guard lock(m_active_mutex);
        auto it = std::find_if(m_weak_active_cookies.begin(), m_weak_active_cookies.end(),
                               [cookie](const auto& entry) { return entry.first == cookie; });
        if (it != m_weak_active_cookies.end()) {
            weak_object = it->second;
            m_weak_active_cookies.erase(it);
        }
    }
    // A weak registration: give the table back the reference its Revoke
    // releases.
    if (weak_object != 0) (void)call_function(m, method(m, weak_object, kAddRef), {weak_object});
    const u32 hr = static_cast<u32>(call_function(m, method(m, cleanup.rot, kRotRevoke), {cleanup.rot, cookie}));
    return failed(hr) ? kE_INVALIDARG : kS_OK;
}

u32 OleAut32Manager::get_active_object(Marshaler& m) {
    // HRESULT GetActiveObject(REFCLSID rclsid, void* pvReserved,
    //     IUnknown** ppunk)
    const GuestAddr clsid = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(2);
    VITREO_ACTIVE_SETUP(clsid)
    if (out == 0) return kE_INVALIDARG;
    const u32 hr = static_cast<u32>(
        call_function(m, method(m, cleanup.rot, kRotGetObject), {cleanup.rot, cleanup.moniker, scratch + 16}));
    if (failed(hr)) {
        (void)m.write_ptr(out, 0);
        return kMK_E_UNAVAILABLE;
    }
    (void)m.write_ptr(out, static_cast<GuestAddr>(m.read_ptr(scratch + 16).value_or(0)));
    return kS_OK;
}

#undef VITREO_ACTIVE_SETUP

}  // namespace vitreo::winapi::oleaut32
