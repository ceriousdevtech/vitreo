// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_collection.hpp
/// @brief IMFCollection (MFCreateCollection): an ordered list of IUnknown
/// pointers, NULL entries allowed.
///
/// Contract sources: Learn IMFCollection::* and MFCreateCollection; the
/// recorded "IMFCollection ..." rows of mf_core_probe{64,32}.expected
/// (NULL slots answer E_UNEXPECTED with *ppUnkElement = NULL, insertion
/// past the end grows the list with NULL gaps, RemoveElement hands the
/// caller the collection's reference).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <memory>
#include <mutex>
#include <vector>

namespace vitreo::winapi::inline mfplat {

class MfCollectionObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::Collection;
    explicit MfCollectionObject(MfRuntime& rt) : m_rt(rt) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        if (iid == MfObjectTable::iid(MfIface::Collection)) return MfIface::Collection;
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override { clear(m); }

    /// Host access (M5/M6 hand collections of descriptors and activates out).
    void append(Marshaler& m, GuestAddr punk);
    [[nodiscard]] std::vector<GuestAddr> elements() const;
    void clear(Marshaler& m);

private:
    MfRuntime& m_rt;
    mutable std::mutex m_mutex;
    std::vector<GuestAddr> m_items;
};

class MfCollections {
public:
    explicit MfCollections(MfRuntime& rt) : m_rt(rt) {}
    /// MFCreateCollection(IMFCollection**).
    [[nodiscard]] u32 create(Marshaler& m, GuestAddr out);
    /// AddElement on a Vitreo collection from host code.
    [[nodiscard]] u32 append(Marshaler& m, GuestAddr coll, GuestAddr punk);

private:
    MfRuntime& m_rt;
};

} // namespace vitreo::winapi::mfplat
