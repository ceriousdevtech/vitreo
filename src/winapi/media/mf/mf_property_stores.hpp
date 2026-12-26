// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_property_stores.hpp
/// @brief mf.dll's named property store (CreateNamedPropertyStore): name /
/// PROPVARIANT pairs behind INamedPropertyStore.
///
/// Contract sources: Learn CreateNamedPropertyStore (mfidl.h; "Creates an
/// empty property store to hold name/value pairs"), INamedPropertyStore
/// (propsys.h: GetNamedValue 3, SetNamedValue 4, GetNameCount 5,
/// GetNameAt 6, each method page), PropVariantCopy / PropVariantClear
/// (propidl.h), BSTR (SysAllocStringLen); and every value Learn leaves open
/// from the winoracle recording mf_m6_session_probe{64,32}.expected section
/// == Small exports ("named ..." rows, cited in the .cpp). The recorded
/// rules:
///  - QI answers INamedPropertyStore only (not IPropertyStore,
///    IPropertyStoreCache, IPersistStream, IPersistSerializedPropStorage,
///    IMarshal, IMFAttributes). One reference after creation.
///  - Every NULL argument is E_INVALIDARG (CreateNamedPropertyStore(NULL),
///    GetNameCount, GetNameAt, GetNamedValue and SetNamedValue).
///  - Names are matched exactly (case-sensitive; the empty name is a name)
///    and enumerate in insertion order. SetNamedValue adds the name first
///    and then copies the value with PropVariantCopy, so a copy that fails
///    (a NULL value: E_INVALIDARG; an invalid VARTYPE: DISP_E_BADVARTYPE)
///    returns that HRESULT and leaves the name holding VT_EMPTY. Setting
///    VT_EMPTY keeps the name. Nothing ever removes a name.
///  - GetNamedValue of an absent name is S_FALSE (Learn says S_OK) with
///    VT_EMPTY; a present one is PropVariantCopy's result (a VT_UNKNOWN is
///    AddRef'd, the same object).
///  - GetNameAt out of range is E_INVALIDARG with *pbstrName = NULL; in
///    range a new BSTR the caller frees.
///
/// Values live in guest PROPVARIANT slots (task memory) so PropVariantCopy
/// keeps every VARTYPE the guest's ole32 copies; they are cleared and freed
/// on the final release.
///
/// Threading: m_mu (recursive: a copy or clear may AddRef / Release a guest
/// object that calls back into the store) guards the names and slots.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <mutex>
#include <string>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

class MfNamedPropertyStoreObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::NamedPropertyStore;
    explicit MfNamedPropertyStoreObject(MfRuntime& rt) : m_rt(rt) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    // INamedPropertyStore (host access; the guest's calls land here too).
    [[nodiscard]] u32 get_named_value(Marshaler& m, GuestAddr name, GuestAddr pv);
    [[nodiscard]] u32 set_named_value(Marshaler& m, GuestAddr name, GuestAddr pv);
    [[nodiscard]] u32 get_name_count(Marshaler& m, GuestAddr out);
    [[nodiscard]] u32 get_name_at(Marshaler& m, u32 index, GuestAddr out);

private:
    struct Entry {
        std::u16string name;
        GuestAddr slot{0};  ///< a PROPVARIANT in task memory
    };
    MfRuntime& m_rt;
    std::recursive_mutex m_mu;
    std::vector<Entry> m_entries;
};

/// CreateNamedPropertyStore(INamedPropertyStore** ppStore).
[[nodiscard]] u32 mf_create_named_property_store(MfPlatManager& mgr, Marshaler& m, GuestAddr out);

}  // namespace vitreo::winapi::mf
