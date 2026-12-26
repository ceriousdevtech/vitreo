// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_property_store.hpp
/// @brief mfplat.dll's in-memory IPropertyStore: CreatePropertyStore
/// (mfidl.h) and the store the source resolver hands a handler when the
/// caller passed none (recorded "props=set").
///
/// Contract sources: Learn CreatePropertyStore, IPropertyStore (propsys.h:
/// GetCount 3, GetAt 4, GetValue 5, SetValue 6, Commit 7, each method
/// page); mf_m7_probe{64,32}.expected "CreatePropertyStore ..." rows: one
/// reference after creation, QI answers IPropertyStore (not IMFAttributes),
/// NULL out is E_INVALIDARG, SetValue adds a property. Properties enumerate
/// in insertion order; GetValue of an absent key is S_OK with VT_EMPTY
/// (Learn); GetAt out of range is E_INVALIDARG (Learn); SetValue copies the
/// value (an IUnknown is AddRef'd, as PropVariantCopy does) and replaces a
/// present key in place.
///
/// Threading: m_mutex guards the property list; references are released
/// outside it.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <mutex>
#include <vector>

namespace vitreo::winapi::inline mfplat {

class MfRuntime;

class MfPropertyStoreObject final : public MfObject {
public:
    explicit MfPropertyStoreObject(MfRuntime& rt) : m_rt(rt) {}
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

private:
    struct Prop {
        MfGuid fmtid;
        u32 pid;
        MfAttributeStore::Item value;
    };
    MfRuntime& m_rt;
    std::mutex m_mutex;
    std::vector<Prop> m_props;
};

/// CreatePropertyStore(IPropertyStore** ppStore).
[[nodiscard]] u32 mf_create_property_store(MfRuntime& rt, Marshaler& m, GuestAddr out);

} // namespace vitreo::winapi::mfplat
