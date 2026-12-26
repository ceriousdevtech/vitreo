// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_property_store.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_services.hpp"
#include "vitreo/com_iids.hpp"

namespace vitreo::winapi::inline mfplat {

namespace {

using Item = MfAttributeStore::Item;

constexpr u32 S_OK_ = 0;
constexpr u32 E_POINTER_ = 0x80004003u;
constexpr u32 E_NOTIMPL_ = 0x80004001u;
constexpr u32 E_INVALIDARG_ = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_ = 0x8007000Eu;

}  // namespace

std::optional<MfIface> MfPropertyStoreObject::query(const MfGuid& iid) const {
    if (iid == kIID_IPropertyStore) return MfIface::PropertyStore;
    return std::nullopt;  // recorded "CreatePropertyStore QI IID_IMFAttributes -> 80004002"
}

u64 MfPropertyStoreObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    // PROPERTYKEY (propsys.h): GUID fmtid, DWORD pid.
    auto read_key = [&](GuestAddr p, MfGuid& g, u32& pid) {
        if (p == 0 || !MfAttributeStore::read_guid(m, p, g)) return false;
        pid = m.read_u32(p + 16).value_or(0);
        return true;
    };
    switch (slot) {
        case 3: {  // GetCount(DWORD* cProps)
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_;
            std::lock_guard<std::mutex> lock(m_mutex);
            return m.write_u32(p, static_cast<u32>(m_props.size())).is_ok() ? S_OK_ : E_POINTER_;
        }
        case 4: {  // GetAt(DWORD iProp, PROPERTYKEY* pkey)
            const u32 i = m.arg32(1);
            const GuestAddr p = m.arg_ptr(2);
            if (p == 0) return E_POINTER_;
            std::lock_guard<std::mutex> lock(m_mutex);
            if (i >= m_props.size()) return E_INVALIDARG_;
            (void)MfAttributeStore::write_guid(m, p, m_props[i].fmtid);
            return m.write_u32(p + 16, m_props[i].pid).is_ok() ? S_OK_ : E_POINTER_;
        }
        case 5: {  // GetValue(REFPROPERTYKEY key, PROPVARIANT* pv)
            MfGuid g;
            u32 pid = 0;
            const GuestAddr pv = m.arg_ptr(2);
            if (!read_key(m.arg_ptr(1), g, pid) || pv == 0) return E_POINTER_;
            Item value;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                for (const auto& p : m_props)
                    if (p.fmtid == g && p.pid == pid) value = p.value;
            }
            // Learn IPropertyStore::GetValue: an absent property is S_OK
            // with VT_EMPTY. write_propvariant AddRefs an IUnknown.
            return MfAttributeStore::write_propvariant(m_rt, m, pv, value);
        }
        case 6: {  // SetValue(REFPROPERTYKEY key, REFPROPVARIANT propvar)
            MfGuid g;
            u32 pid = 0;
            Item value;
            if (!read_key(m.arg_ptr(1), g, pid)) return E_POINTER_;
            if (!MfAttributeStore::read_propvariant(m, m.arg_ptr(2), value)) return E_POINTER_;
            if (value.vt == kVtUnknown) m_rt.add_ref(m, value.punk);  // the store's copy
            GuestAddr old = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                bool replaced = false;
                for (auto& p : m_props)
                    if (p.fmtid == g && p.pid == pid) {
                        if (p.value.vt == kVtUnknown) old = p.value.punk;
                        p.value = std::move(value);
                        replaced = true;
                        break;
                    }
                if (!replaced) m_props.push_back({g, pid, std::move(value)});
            }
            if (old != 0) (void)m_rt.release(m, old);
            return S_OK_;
        }
        case 7: return S_OK_;  // Commit: nothing backs an in-memory store
        default: return E_NOTIMPL_;
    }
}

void MfPropertyStoreObject::on_final_release(Marshaler& m) {
    std::vector<Prop> props;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        props.swap(m_props);
    }
    for (const auto& p : props)
        if (p.value.vt == kVtUnknown) (void)m_rt.release(m, p.value.punk);
}

u32 mf_create_property_store(MfRuntime& rt, Marshaler& m, GuestAddr out) {
    if (out == 0) return E_INVALIDARG_;  // recorded "CreatePropertyStore(NULL) -> 80070057"
    const GuestAddr cell = rt.table.create(m, std::make_shared<MfPropertyStoreObject>(rt), MfIface::PropertyStore);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_;
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.table.release(m, cell);
        (void)m.raise_access_violation(true, out);
        return E_POINTER_;
    }
    return S_OK_;
}

} // namespace vitreo::winapi::mfplat
