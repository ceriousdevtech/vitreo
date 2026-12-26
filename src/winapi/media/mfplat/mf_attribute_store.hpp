// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_attribute_store.hpp
/// @brief The IMFAttributes store (slots 3..32) any attribute-bearing
/// Media Foundation object embeds: IMFAttributes itself, IMFMediaType,
/// IMFSample, IMFMediaEvent, descriptors, byte-stream attributes.
///
/// Contract sources: Learn IMFAttributes::* (mfobjects.h), the SDK vtable
/// (mf_vtable_table.inc) and the Windows recordings
/// mf_startup_probe{64,32}.expected for what Learn leaves open (short
/// buffers, empty item left by a rejected SetItem, GetUnknown nulling,
/// refcounts on stored IUnknowns).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <array>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vitreo::winapi::inline mfplat {

/// PROPVARIANT vt values (propidl.h) for the MF_ATTRIBUTE_TYPE set.
inline constexpr u16 kVtEmpty = 0;
inline constexpr u16 kVtI8 = 20;
inline constexpr u16 kVtR8 = 5;
inline constexpr u16 kVtUnknown = 13;
inline constexpr u16 kVtUi4 = 19;
inline constexpr u16 kVtUi8 = 21;
inline constexpr u16 kVtLpwstr = 31;
inline constexpr u16 kVtClsid = 72;
inline constexpr u16 kVtBlob = 0x1011;  // VT_VECTOR | VT_UI1 (MF_ATTRIBUTE_BLOB)

class MfAttributeStore {
public:
    /// Attribute value: one of the seven MF_ATTRIBUTE_TYPE PROPVARIANT types,
    /// or Empty (vt 0) for the key a rejected SetItem leaves behind
    /// (measured). Other vt values are carried only by PROPVARIANT copies
    /// (IMFMediaEvent values: VT_I8 and friends) in `raw`.
    struct Item {
        MfGuid key{};
        u16 vt{0};
        u32 u32v{0};
        u64 u64v{0};
        double dbl{0.0};
        MfGuid guid{};
        std::u16string str;
        std::vector<u8> blob;
        GuestAddr punk{0};
        /// The PROPVARIANT union bytes of a vt outside the attribute set
        /// (8 on x86, 16 on x64), copied as-is (scalars such as VT_I8).
        std::array<u8, 16> raw{};
    };

    explicit MfAttributeStore(MfRuntime& rt) : m_rt(rt) {}
    MfAttributeStore(const MfAttributeStore&) = delete;
    MfAttributeStore& operator=(const MfAttributeStore&) = delete;

    /// IMFAttributes slots 3..32 on the object whose cell is arg 0.
    [[nodiscard]] u32 dispatch(u32 slot, Marshaler& m);

    // ---- host access ------------------------------------------------------
    [[nodiscard]] std::recursive_mutex& mutex() { return m_mutex; }
    [[nodiscard]] std::vector<Item> items() const;
    [[nodiscard]] std::optional<Item> get(const MfGuid& key) const;
    [[nodiscard]] std::optional<u32> get_u32(const MfGuid& key) const;
    [[nodiscard]] std::optional<u64> get_u64(const MfGuid& key) const;
    [[nodiscard]] std::optional<MfGuid> get_guid(const MfGuid& key) const;
    [[nodiscard]] usize count() const;
    /// Stores @p item (AddRef'ing a VT_UNKNOWN), replacing the same key.
    void set(Marshaler& m, Item item);
    void set_u32(Marshaler& m, const MfGuid& key, u32 v);
    void set_u64(Marshaler& m, const MfGuid& key, u64 v);
    void set_guid(Marshaler& m, const MfGuid& key, const MfGuid& v);
    void set_blob(Marshaler& m, const MfGuid& key, std::vector<u8> v);
    void erase(Marshaler& m, const MfGuid& key);
    /// DeleteAllItems: releases every stored IUnknown.
    void clear(Marshaler& m);
    /// Replaces this store's items with @p items (AddRef'ing IUnknowns) as
    /// CopyAllItems does: each set in turn, so it lands at its Data1 lower
    /// bound (recorded mf_m7_inventory_c_probe "attr copy target").
    void assign(Marshaler& m, const std::vector<Item>& items);
    /// The same, keeping @p items in the order given (a scratch store that
    /// serialises another store's items as that store lists them).
    void assign_in_order(Marshaler& m, const std::vector<Item>& items);
    /// CopyAllItems(pDest) for any IMFAttributes cell (Vitreo's or the guest's).
    [[nodiscard]] u32 copy_to(Marshaler& m, GuestAddr dest);

    // ---- attribute blobs (MFGetAttributesAsBlobSize / AsBlob / InitAttributesFromBlob)
    /// Recorded layout (mf_platform_probe "Attribute blobs"): u32 'AFMI'
    /// magic, u32 count, then per item {GUID key, u32 type, u32 0, 8 value
    /// bytes} where GUID / string / blob items hold {u32 size, u32 offset
    /// from the blob start} and their bytes follow the item table in item
    /// order. IUnknown items are not serialised.
    [[nodiscard]] u32 blob_size() const;
    /// MF_E_BUFFERTOOSMALL when @p size is short (recorded).
    [[nodiscard]] u32 to_blob(Marshaler& m, GuestAddr buf, u32 size) const;
    /// Replaces every item (recorded: prior items are gone); E_INVALIDARG for
    /// a short, truncated or ill-typed blob (recorded).
    [[nodiscard]] u32 from_blob(Marshaler& m, GuestAddr buf, u32 size);
    /// The same blob as host bytes (the registry's `Attributes` value).
    [[nodiscard]] std::vector<u8> to_blob_bytes() const;
    /// from_blob over host bytes, with the same recorded refusals.
    [[nodiscard]] u32 from_blob_bytes(Marshaler& m, std::span<const u8> bytes);
    /// The items of a blob without a store (nullopt where from_blob refuses).
    [[nodiscard]] static std::optional<std::vector<Item>> parse_blob(std::span<const u8> bytes);

    // ---- PROPVARIANT I/O ---------------------------------------------------
    /// Read a guest PROPVARIANT into an Item (key left untouched). False for
    /// unreadable memory; the vt is carried for the caller's type gate.
    [[nodiscard]] static bool read_propvariant(Marshaler& m, GuestAddr pv, Item& out);
    /// Write @p item as a PROPVARIANT the guest owns (task memory for
    /// strings, blobs and GUIDs; AddRef on an IUnknown).
    [[nodiscard]] static u32 write_propvariant(MfRuntime& rt, Marshaler& m, GuestAddr pv,
                                               const Item& item);
    [[nodiscard]] static bool items_equal(const Item& a, const Item& b);
    [[nodiscard]] static bool read_guid(Marshaler& m, GuestAddr addr, MfGuid& out);
    [[nodiscard]] static bool write_guid(Marshaler& m, GuestAddr addr, const MfGuid& g);

    /// MF_ATTRIBUTES_MATCH_TYPE comparison of two stores (Compare).
    [[nodiscard]] static std::optional<bool> compare(const MfAttributeStore& ours,
                                                     const MfAttributeStore& theirs,
                                                     u32 match);
    [[nodiscard]] static std::optional<bool> compare_items(const std::vector<Item>& ours,
                                                           const std::vector<Item>& theirs,
                                                           u32 match);
    /// Every item of any IMFAttributes cell: Vitreo's directly, a guest
    /// object's through GetCount / GetItemByIndex (its PROPVARIANTs freed as
    /// PropVariantClear would; a VT_UNKNOWN item holds no reference).
    /// nullopt with @p hr set when a guest call fails.
    [[nodiscard]] static std::optional<std::vector<Item>> read_any(MfRuntime& rt, Marshaler& m,
                                                                   GuestAddr attrs, u32& hr);

private:
    [[nodiscard]] Item* find_locked(const MfGuid& key);
    [[nodiscard]] const Item* find_locked(const MfGuid& key) const;
    void put_locked(Marshaler& m, Item item);
    [[nodiscard]] bool contains_equal_locked(const Item& it) const;
    [[nodiscard]] u32 copy_to_foreign(Marshaler& m, GuestAddr dest);

    MfRuntime& m_rt;
    mutable std::recursive_mutex m_mutex;
    std::vector<Item> m_items;
    u32 m_lock_depth{0};
};

/// Base of every object that answers IMFAttributes.
class MfAttributeObject : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::Attributes;
    explicit MfAttributeObject(MfRuntime& rt) : attrs(rt), m_rt(rt) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }

    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        if (iid == MfObjectTable::iid(MfIface::Attributes)) return attribute_cell();
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        (void)iface;
        return slot < 33 ? attrs.dispatch(slot, m) : 0x80004001u;
    }
    void on_final_release(Marshaler& m) override { attrs.clear(m); }

    MfAttributeStore attrs;

protected:
    /// The cell that answers IMFAttributes (the derived interface's cell).
    [[nodiscard]] virtual MfIface attribute_cell() const { return MfIface::Attributes; }
    MfRuntime& m_rt;
};

} // namespace vitreo::winapi::mfplat
