// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mf/mf_property_stores.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <atomic>
#include <cstdio>

namespace vitreo::winapi::inline mf {

namespace {

constexpr u32 kSOk = 0;
constexpr u32 kSFalse = 1;
constexpr u32 kENotImpl = 0x80004001u;
constexpr u32 kEInvalidArg = 0x80070057u;
constexpr u32 kEOutOfMemory = 0x8007000Eu;
constexpr u32 kEPointer = 0x80004003u;

[[nodiscard]] bool read_name(Marshaler& m, GuestAddr addr, std::u16string& out) {
    out.clear();
    for (usize i = 0; i < 0x10000; ++i) {
        auto unit = m.read_u16(addr + i * 2);
        if (unit.is_err()) return false;
        if (unit.value() == 0) return true;
        out.push_back(static_cast<char16_t>(unit.value()));
    }
    return false;
}

[[nodiscard]] u32 propvariant_bytes(const Marshaler& m) { return m.cpu_is_64bit() ? 24u : 16u; }

[[nodiscard]] bool zero(Marshaler& m, GuestAddr pv) {
    const u8 z[24] = {};
    return m.memory().write_bytes(pv, z, propvariant_bytes(m)).is_ok();
}

}  // namespace

std::optional<MfIface> MfNamedPropertyStoreObject::query(const MfGuid& iid) const {
    // Recorded "named QI ..." rows: INamedPropertyStore only.
    if (iid == mfsession::IID_INamedPropertyStore) return MfIface::NamedPropertyStore;
    return std::nullopt;
}

u64 MfNamedPropertyStoreObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    switch (slot) {
        case 3: return get_named_value(m, m.arg_ptr(1), m.arg_ptr(2));
        case 4: return set_named_value(m, m.arg_ptr(1), m.arg_ptr(2));
        case 5: return get_name_count(m, m.arg_ptr(1));
        case 6: return get_name_at(m, m.arg32(1), m.arg_ptr(2));
        default: return kENotImpl;
    }
}

u32 MfNamedPropertyStoreObject::get_named_value(Marshaler& m, GuestAddr name, GuestAddr pv) {
    // "named GetNamedValue(NULL name|NULL value) -> 80070057".
    if (name == 0 || pv == 0) return kEInvalidArg;
    std::u16string key;
    if (!read_name(m, name, key)) return kEInvalidArg;
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    for (const Entry& e : m_entries)
        if (e.name == key) return m_rt.services.prop_variant_copy(m, pv, e.slot);
    // "named GetNamedValue absent -> 00000001 VT_EMPTY" (Learn: S_OK).
    return zero(m, pv) ? kSFalse : kEPointer;
}

u32 MfNamedPropertyStoreObject::set_named_value(Marshaler& m, GuestAddr name, GuestAddr pv) {
    // "named SetNamedValue(NULL name) -> 80070057".
    if (name == 0) return kEInvalidArg;
    std::u16string key;
    if (!read_name(m, name, key)) return kEInvalidArg;
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    GuestAddr slot = 0;
    for (const Entry& e : m_entries)
        if (e.name == key) slot = e.slot;
    if (slot == 0) {
        // The name is added before the value is copied: "SetNamedValue(NULL
        // value) -> 80070057" and "theta vt 0x7fff -> 80020008" both leave
        // the name, holding VT_EMPTY ("GetNamedValue eps ... VT_EMPTY").
        slot = m_rt.task_alloc(propvariant_bytes(m));
        if (slot == 0) return kEOutOfMemory;
        if (!zero(m, slot)) {
            m_rt.task_free(slot);
            return kEOutOfMemory;
        }
        m_entries.push_back({std::move(key), slot});
    } else {
        (void)m_rt.services.prop_variant_clear(m, slot);
        (void)zero(m, slot);
    }
    if (pv == 0) return kEInvalidArg;  // PropVariantCopy(dst, NULL)
    return m_rt.services.prop_variant_copy(m, slot, pv);
}

u32 MfNamedPropertyStoreObject::get_name_count(Marshaler& m, GuestAddr out) {
    if (out == 0) return kEInvalidArg;  // "named GetNameCount(NULL) -> 80070057"
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    return m.write_u32(out, static_cast<u32>(m_entries.size())).is_ok() ? kSOk : kEPointer;
}

u32 MfNamedPropertyStoreObject::get_name_at(Marshaler& m, u32 index, GuestAddr out) {
    if (out == 0) return kEInvalidArg;  // "named GetNameAt(0, NULL) -> 80070057"
    std::u16string name;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        if (index >= m_entries.size()) {
            // "named GetNameAt(count) -> 80070057 null".
            (void)m.write_ptr(out, 0);
            return kEInvalidArg;
        }
        name = m_entries[index].name;
    }
    const GuestAddr bstr = m_rt.services.bstr_alloc(m, name);
    if (bstr == 0) {
        (void)m.write_ptr(out, 0);
        return kEOutOfMemory;
    }
    return m.write_ptr(out, bstr).is_ok() ? kSOk : kEPointer;
}

void MfNamedPropertyStoreObject::on_final_release(Marshaler& m) {
    std::vector<Entry> entries;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        entries.swap(m_entries);
    }
    for (const Entry& e : entries) {
        if (m_rt.services.prop_variant_clear) (void)m_rt.services.prop_variant_clear(m, e.slot);
        m_rt.task_free(e.slot);
    }
}

u32 mf_create_named_property_store(MfPlatManager& mgr, Marshaler& m, GuestAddr out) {
    if (out == 0) return kEInvalidArg;  // "CreateNamedPropertyStore(NULL) -> 80070057"
    MfRuntime& rt = mgr.runtime();
    if (!rt.services.prop_variant_copy || !rt.services.prop_variant_clear || !rt.services.bstr_alloc) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mf!CreateNamedPropertyStore: no PROPVARIANT / BSTR services\n");
        (void)m.write_ptr(out, 0);
        return kENotImpl;
    }
    auto obj = std::make_shared<MfNamedPropertyStoreObject>(rt);
    const GuestAddr cell = mgr.table().create(m, obj, MfIface::NamedPropertyStore);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return kEOutOfMemory;
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)mgr.table().release(m, cell);
        return kEPointer;
    }
    return kSOk;
}

}  // namespace vitreo::winapi::mf
