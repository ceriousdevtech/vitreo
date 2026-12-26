// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_plugin_control.hpp"

#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_transform_registry.hpp"
#include "winapi/media/mfplat/mf_transform_types.hpp"
#include "vitreo/case_fold.hpp"

#include <algorithm>

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 S_OK_HR = 0;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
/// HRESULT_FROM_WIN32(ERROR_NOT_FOUND): recorded "GetPreferredClsid(MFT, unknown
/// selector) -> 80070490", "IsDisabled(MFT, H264) -> 80070490".
constexpr u32 HR_NOT_FOUND = 0x80070490u;
/// HRESULT_FROM_WIN32(ERROR_NO_MORE_ITEMS): recorded "terminal -> 80070103".
constexpr u32 HR_NO_MORE_ITEMS = 0x80070103u;
/// Recorded "policy sequence 1,0 step 1 SetPolicy(0) -> c00d36b2".
constexpr u32 MF_E_INVALIDREQUEST_HR = 0xC00D36B2u;

bool read_string(Marshaler& m, GuestAddr p, std::u16string& out) {
    out.clear();
    for (u32 i = 0; i < 0x8000; ++i) {
        auto c = m.read_u16(p + i * 2);
        if (c.is_err()) return false;
        if (c.value() == 0) return true;
        out.push_back(static_cast<char16_t>(c.value()));
    }
    return false;
}

} // namespace

bool MfPluginControl::valid_type(u32 type) {
    // mfidl.h MF_Plugin_Type; recorded "GetPreferredClsid(type 7) -> 80070057".
    return type == kPluginTypeMft || type == kPluginTypeMediaSource || type == kPluginTypeMftMatchOutputType ||
           type == kPluginTypeOther;
}

void MfPluginControl::ensure_seeded(bool wow32) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_seeded) return;
    }
    std::vector<Preferred> seeded;
    if (MfRegistry* reg = m_rt.services.registry.get()) {
        for (auto [type, key] : {std::pair<u32, const wchar_t*>{kPluginTypeMft, kMftPreferredKey},
                                 std::pair<u32, const wchar_t*>{kPluginTypeMftMatchOutputType, kMftPreferredByOutputKey}}) {
            for (const auto& name : reg->value_names(key, wow32)) {
                auto v = reg->query(key, name, wow32);
                if (!v || v->reg_type != kRegSz) continue;
                auto clsid = mft_parse_guid_text(std::u16string_view(mf_reg_sz_text(v->data)));
                if (!clsid) continue;
                seeded.push_back({type, std::u16string(name.begin(), name.end()), *clsid});
            }
        }
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_seeded) return;
    m_seeded = true;
    // Entries a caller set before the first seeding stay in front.
    for (auto& p : seeded) {
        const bool present = std::any_of(m_preferred.begin(), m_preferred.end(), [&](const Preferred& q) {
            return q.type == p.type && ascii_iequals(q.selector, p.selector);
        });
        if (!present) m_preferred.push_back(std::move(p));
    }
}

std::optional<MfGuid> MfPluginControl::preferred(u32 type, std::u16string_view selector) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& p : m_preferred) {
        if (p.type == type && ascii_iequals(p.selector, selector)) return p.clsid;
    }
    return std::nullopt;
}

bool MfPluginControl::disabled(u32 type, const MfGuid& clsid) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return std::any_of(m_disabled.begin(), m_disabled.end(),
                       [&](const auto& d) { return d.first == type && d.second == clsid; });
}

u32 MfPluginControl::policy() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_policy;
}

u32 MfPluginControl::get_preferred_clsid(Marshaler& m, u32 type, GuestAddr selector, GuestAddr out) {
    if (!valid_type(type)) return E_INVALIDARG_HR;
    ensure_seeded(!m.cpu_is_64bit());
    // Recorded "GetPreferredClsid(MFT, NULL selector) -> 80070490".
    std::u16string sel;
    if (selector == 0 || !read_string(m, selector, sel)) return HR_NOT_FOUND;
    // The selector is compared as text, case-insensitively ("H264 lower braces
    // -> 00000000", "H264 no braces -> 80070490").
    auto c = preferred(type, sel);
    if (!c) return HR_NOT_FOUND;  // recorded: the output is left untouched
    // Recorded "GetPreferredClsid(MFT, H264, NULL out) -> 00000000".
    if (out != 0 && !MfAttributeStore::write_guid(m, out, *c)) return E_POINTER_HR;
    return S_OK_HR;
}

u32 MfPluginControl::get_preferred_clsid_by_index(Marshaler& m, u32 type, u32 index, GuestAddr selector_out,
                                                  GuestAddr clsid_out) {
    if (!valid_type(type)) return E_INVALIDARG_HR;
    ensure_seeded(!m.cpu_is_64bit());
    std::optional<Preferred> hit;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        u32 n = 0;
        for (const auto& p : m_preferred) {
            if (p.type != type) continue;
            if (n++ == index) { hit = p; break; }
        }
    }
    if (!hit) return HR_NO_MORE_ITEMS;
    // Recorded "GetPreferredClsidByIndex NULL selector: exception c0000005".
    const GuestAddr s = m_rt.task_alloc((hit->selector.size() + 1) * 2);
    if (s == 0) return E_OUTOFMEMORY_HR;
    const auto bytes = mf_reg_sz(hit->selector);
    (void)m.memory().write_bytes(s, bytes.data(), bytes.size());
    if (m.write_ptr(selector_out, s).is_err()) {
        m_rt.task_free(s);
        (void)m.raise_access_violation(true, selector_out);
        return E_POINTER_HR;
    }
    // Recorded "GetPreferredClsidByIndex NULL clsid -> 00000000 selector=set".
    if (clsid_out != 0) (void)MfAttributeStore::write_guid(m, clsid_out, hit->clsid);
    return S_OK_HR;
}

u32 MfPluginControl::set_preferred_clsid(Marshaler& m, u32 type, GuestAddr selector, GuestAddr clsid) {
    if (!valid_type(type)) return E_INVALIDARG_HR;
    ensure_seeded(!m.cpu_is_64bit());
    std::u16string sel;
    // Recorded "SetPreferredClsid NULL selector -> 00000000": accepted, nothing to set.
    if (selector == 0) return S_OK_HR;
    if (!read_string(m, selector, sel)) return E_POINTER_HR;
    std::optional<MfGuid> value;
    if (clsid != 0) {
        MfGuid g;
        if (!MfAttributeStore::read_guid(m, clsid, g)) return E_POINTER_HR;
        value = g;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = std::find_if(m_preferred.begin(), m_preferred.end(),
                           [&](const Preferred& p) { return p.type == type && ascii_iequals(p.selector, sel); });
    // Learn: a NULL clsid removes the entry (recorded "after NULL -> 80070490";
    // "SetPreferredClsid(NULL) twice -> 00000000").
    if (!value) {
        if (it != m_preferred.end()) m_preferred.erase(it);
        return S_OK_HR;
    }
    if (it != m_preferred.end()) it->clsid = *value;
    else m_preferred.push_back({type, std::move(sel), *value});
    return S_OK_HR;
}

u32 MfPluginControl::is_disabled(Marshaler& m, u32 type, GuestAddr clsid) {
    if (!valid_type(type)) return E_INVALIDARG_HR;
    MfGuid g;
    if (clsid == 0 || !MfAttributeStore::read_guid(m, clsid, g)) return E_POINTER_HR;
    return disabled(type, g) ? S_OK_HR : HR_NOT_FOUND;
}

u32 MfPluginControl::get_disabled_by_index(Marshaler& m, u32 type, u32 index, GuestAddr out) {
    if (!valid_type(type)) return E_INVALIDARG_HR;
    std::optional<MfGuid> hit;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        u32 n = 0;
        for (const auto& d : m_disabled) {
            if (d.first != type) continue;
            if (n++ == index) { hit = d.second; break; }
        }
    }
    // Recorded "GetDisabledByIndex NULL out -> 80070103" with an empty list.
    if (!hit) return HR_NO_MORE_ITEMS;
    if (out == 0 || !MfAttributeStore::write_guid(m, out, *hit)) return E_POINTER_HR;
    return S_OK_HR;
}

u32 MfPluginControl::set_disabled(Marshaler& m, u32 type, GuestAddr clsid, u32 disable) {
    if (!valid_type(type)) return E_INVALIDARG_HR;
    MfGuid g;
    if (clsid == 0 || !MfAttributeStore::read_guid(m, clsid, g)) return E_POINTER_HR;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = std::find_if(m_disabled.begin(), m_disabled.end(),
                           [&](const auto& d) { return d.first == type && d.second == g; });
    // Recorded "SetDisabled twice -> 00000000" with one entry, "SetDisabled
    // FALSE twice -> 00000000", "SetDisabled(MFT, never disabled, FALSE) -> 00000000".
    if (disable != 0) {
        if (it == m_disabled.end()) m_disabled.emplace_back(type, g);
    } else if (it != m_disabled.end()) {
        m_disabled.erase(it);
    }
    return S_OK_HR;
}

u32 MfPluginControl::set_policy(u32 policy) {
    std::lock_guard<std::mutex> lock(m_mutex);
    // Recorded sequences: from MF_PLUGIN_CONTROL_POLICY_USE_ALL_PLUGINS (0)
    // every value is accepted ("policy sequence 4 step 0 SetPolicy(4) ->
    // 00000000"); once a restricting policy is set, only 1..3 are accepted
    // ("1,2", "2,1", "2,3", "1,1" -> 00000000; "1,0", "3,0", "4,0" and
    // "SetPolicy(4)" after 3 -> c00d36b2).
    if (m_policy != 0 && (policy == 0 || policy > 3)) return MF_E_INVALIDREQUEST_HR;
    m_policy = policy;
    return S_OK_HR;
}

u32 MfPluginControl::get_object(Marshaler& m, GuestAddr out) {
    // Recorded "MFGetPluginControl(NULL) -> 80070057".
    if (out == 0) return E_INVALIDARG_HR;
    GuestAddr cell = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_cell == 0) m_cell = m_rt.table.create(m, std::make_shared<MfPluginControlObject>(*this), MfIface::PluginControl);
        cell = m_cell;
    }
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    (void)m_rt.table.add_ref(cell);
    if (m.write_ptr(out, cell).is_err()) {
        (void)m_rt.table.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

std::optional<MfIface> MfPluginControlObject::query(const MfGuid& iid) const {
    if (iid == mft::IID_IMFPluginControl || iid == mft::IID_IMFPluginControl2) return MfIface::PluginControl;
    return std::nullopt;
}

u64 MfPluginControlObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    switch (slot) {
        case 3: return m_pc.get_preferred_clsid(m, m.arg32(1), m.arg_ptr(2), m.arg_ptr(3));
        case 4: return m_pc.get_preferred_clsid_by_index(m, m.arg32(1), m.arg32(2), m.arg_ptr(3), m.arg_ptr(4));
        case 5: return m_pc.set_preferred_clsid(m, m.arg32(1), m.arg_ptr(2), m.arg_ptr(3));
        case 6: return m_pc.is_disabled(m, m.arg32(1), m.arg_ptr(2));
        case 7: return m_pc.get_disabled_by_index(m, m.arg32(1), m.arg32(2), m.arg_ptr(3));
        case 8: return m_pc.set_disabled(m, m.arg32(1), m.arg_ptr(2), m.arg32(3));
        case 9: return m_pc.set_policy(m.arg32(1));
        default: return E_NOTIMPL_HR;
    }
}

} // namespace vitreo::winapi::mfplat
