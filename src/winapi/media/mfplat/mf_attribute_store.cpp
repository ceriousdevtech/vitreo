// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_attribute_store.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>

namespace vitreo::winapi::inline mfplat {

namespace {

// HRESULTs (winerror.h, mferror.h).
constexpr u32 S_OK_HR = 0x00000000u;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 E_NOT_SUFFICIENT_BUFFER_HR = 0x8007007Au;
constexpr u32 MF_E_ATTRIBUTENOTFOUND_HR = 0xC00D36E6u;
constexpr u32 MF_E_INVALIDTYPE_HR = 0xC00D36BDu;

// IMFAttributes::Compare match types (mfobjects.h MF_ATTRIBUTES_MATCH_TYPE).
constexpr u32 MF_ATTRIBUTES_MATCH_OUR_ITEMS = 0;
constexpr u32 MF_ATTRIBUTES_MATCH_THEIR_ITEMS = 1;
constexpr u32 MF_ATTRIBUTES_MATCH_ALL_ITEMS = 2;
constexpr u32 MF_ATTRIBUTES_MATCH_INTERSECTION = 3;
constexpr u32 MF_ATTRIBUTES_MATCH_SMALLER = 4;

[[nodiscard]] bool is_attribute_type(u16 vt) {
    return vt == kVtUi4 || vt == kVtUi8 || vt == kVtR8 || vt == kVtClsid ||
           vt == kVtLpwstr || vt == kVtBlob || vt == kVtUnknown;
}

/// Read a NUL-terminated UTF-16 string as its code units (no transcoding:
/// the store hands back exactly what was set).
[[nodiscard]] bool read_utf16(Marshaler& m, GuestAddr addr, std::u16string& out) {
    out.clear();
    if (addr == 0) return false;
    for (usize i = 0; i < 0x10000; ++i) {
        auto unit = m.read_u16(addr + i * 2);
        if (unit.is_err()) return false;
        if (unit.value() == 0) return true;
        out.push_back(static_cast<char16_t>(unit.value()));
    }
    return false;
}

[[nodiscard]] std::vector<u8> utf16_bytes(const std::u16string& s) {
    std::vector<u8> raw((s.size() + 1) * 2, 0);
    for (usize i = 0; i < s.size(); ++i) {
        raw[i * 2] = static_cast<u8>(s[i] & 0xFFu);
        raw[i * 2 + 1] = static_cast<u8>(s[i] >> 8);
    }
    return raw;
}

void unimplemented_once(std::atomic<bool>& flag, const char* api, const char* why) {
    if (flag.exchange(true)) return;
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat!%s: %s\n", api, why);
}

} // namespace

// ---------------------------------------------------------------------------
// Static helpers
// ---------------------------------------------------------------------------

bool MfAttributeStore::read_guid(Marshaler& m, GuestAddr addr, MfGuid& out) {
    if (addr == 0) return false;
    auto r = m.read_struct<MfGuid>(addr);
    if (r.is_err()) return false;
    out = r.value();
    return true;
}

bool MfAttributeStore::write_guid(Marshaler& m, GuestAddr addr, const MfGuid& g) {
    return addr != 0 && m.write_struct<MfGuid>(addr, g).is_ok();
}

// PROPVARIANT (propidl.h): vt at +0, the union at +8. On x64 the struct is
// 24 bytes and pointers are 8 wide; on x86 it is 16 bytes. BLOB/CAUB:
// cElems at +8, pElems at +8+pointer size.
bool MfAttributeStore::read_propvariant(Marshaler& m, GuestAddr pv, Item& out) {
    if (pv == 0) return false;
    auto vt = m.read_u16(pv);
    if (vt.is_err()) return false;
    const GuestAddr ptr_size = m.cpu_is_64bit() ? 8u : 4u;
    out.vt = vt.value();
    switch (out.vt) {
        case kVtUi4: {
            auto v = m.read_u32(pv + 8);
            if (v.is_err()) return false;
            out.u32v = v.value();
            return true;
        }
        case kVtUi8: {
            auto v = m.read_u64(pv + 8);
            if (v.is_err()) return false;
            out.u64v = v.value();
            return true;
        }
        case kVtR8: {
            auto v = m.read_u64(pv + 8);
            if (v.is_err()) return false;
            u64 bits = v.value();
            std::memcpy(&out.dbl, &bits, sizeof(out.dbl));
            return true;
        }
        case kVtClsid: {
            auto p = m.read_ptr(pv + 8);
            if (p.is_err()) return false;
            return read_guid(m, static_cast<GuestAddr>(p.value()), out.guid);
        }
        case kVtLpwstr: {
            auto p = m.read_ptr(pv + 8);
            if (p.is_err() || p.value() == 0) return false;
            return read_utf16(m, static_cast<GuestAddr>(p.value()), out.str);
        }
        case kVtBlob: {
            auto n = m.read_u32(pv + 8);
            auto p = m.read_ptr(pv + 8 + ptr_size);
            if (n.is_err() || p.is_err()) return false;
            out.blob.assign(n.value(), 0);
            if (n.value() != 0) {
                if (p.value() == 0) return false;
                if (m.memory().read_bytes(static_cast<GuestAddr>(p.value()),
                                          out.blob.data(), n.value()).is_err()) {
                    return false;
                }
            }
            return true;
        }
        case kVtUnknown: {
            auto p = m.read_ptr(pv + 8);
            if (p.is_err()) return false;
            out.punk = static_cast<GuestAddr>(p.value());
            return true;
        }
        default: {
            // Carried for the caller's type gate (SetItem) and copied as raw
            // union bytes for PROPVARIANT holders that accept any scalar.
            const usize n = m.cpu_is_64bit() ? 16u : 8u;
            return m.memory().read_bytes(pv + 8, out.raw.data(), n).is_ok();
        }
    }
}

u32 MfAttributeStore::write_propvariant(MfRuntime& rt, Marshaler& m, GuestAddr pv,
                                        const Item& item) {
    if (pv == 0) return E_POINTER_HR;
    const bool is64 = m.cpu_is_64bit();
    const GuestAddr ptr_size = is64 ? 8u : 4u;
    const u8 zero[24] = {};
    if (m.memory().write_bytes(pv, zero, is64 ? 24u : 16u).is_err()) return E_POINTER_HR;
    if (m.write_u16(pv, item.vt).is_err()) return E_POINTER_HR;
    switch (item.vt) {
        case kVtEmpty:
            return S_OK_HR;
        case kVtUi4:
            return m.write_u32(pv + 8, item.u32v).is_ok() ? S_OK_HR : E_POINTER_HR;
        case kVtUi8:
            return m.write_u64(pv + 8, item.u64v).is_ok() ? S_OK_HR : E_POINTER_HR;
        case kVtR8: {
            u64 bits = 0;
            std::memcpy(&bits, &item.dbl, sizeof(bits));
            return m.write_u64(pv + 8, bits).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case kVtClsid: {
            const GuestAddr p = rt.task_alloc(16);
            if (p == 0) return E_OUTOFMEMORY_HR;
            if (!write_guid(m, p, item.guid) || m.write_ptr(pv + 8, p).is_err()) {
                rt.task_free(p);
                return E_POINTER_HR;
            }
            return S_OK_HR;
        }
        case kVtLpwstr: {
            const auto raw = utf16_bytes(item.str);
            const GuestAddr p = rt.task_alloc(raw.size());
            if (p == 0) return E_OUTOFMEMORY_HR;
            if (m.memory().write_bytes(p, raw.data(), raw.size()).is_err() ||
                m.write_ptr(pv + 8, p).is_err()) {
                rt.task_free(p);
                return E_POINTER_HR;
            }
            return S_OK_HR;
        }
        case kVtBlob: {
            GuestAddr p = 0;
            if (!item.blob.empty()) {
                p = rt.task_alloc(item.blob.size());
                if (p == 0) return E_OUTOFMEMORY_HR;
                if (m.memory().write_bytes(p, item.blob.data(), item.blob.size()).is_err()) {
                    rt.task_free(p);
                    return E_POINTER_HR;
                }
            }
            if (m.write_u32(pv + 8, static_cast<u32>(item.blob.size())).is_err() ||
                m.write_ptr(pv + 8 + ptr_size, p).is_err()) {
                rt.task_free(p);
                return E_POINTER_HR;
            }
            return S_OK_HR;
        }
        case kVtUnknown:
            if (m.write_ptr(pv + 8, item.punk).is_err()) return E_POINTER_HR;
            rt.add_ref(m, item.punk);
            return S_OK_HR;
        default:
            return m.memory().write_bytes(pv + 8, item.raw.data(), is64 ? 16u : 8u).is_ok()
                       ? S_OK_HR : E_POINTER_HR;
    }
}

bool MfAttributeStore::items_equal(const Item& a, const Item& b) {
    if (a.vt != b.vt) return false;
    switch (a.vt) {
        case kVtEmpty: return true;
        case kVtUi4: return a.u32v == b.u32v;
        case kVtUi8: return a.u64v == b.u64v;
        case kVtR8: return a.dbl == b.dbl;
        case kVtClsid: return a.guid == b.guid;
        case kVtLpwstr: return a.str == b.str;
        case kVtBlob: return a.blob == b.blob;
        case kVtUnknown: return a.punk == b.punk;
        default: return false;
    }
}

std::optional<bool> MfAttributeStore::compare(const MfAttributeStore& ours,
                                              const MfAttributeStore& theirs, u32 match) {
    return compare_items(ours.m_items, theirs.m_items, match);
}

std::optional<bool> MfAttributeStore::compare_items(const std::vector<Item>& ours,
                                                    const std::vector<Item>& theirs, u32 match) {
    const auto find = [](const std::vector<Item>& in, const MfGuid& key) -> const Item* {
        for (const auto& it : in) if (it.key == key) return &it;
        return nullptr;
    };
    const auto all_in = [&](const std::vector<Item>& from, const std::vector<Item>& into) {
        for (const auto& it : from) {
            const Item* o = find(into, it.key);
            if (o == nullptr || !items_equal(*o, it)) return false;
        }
        return true;
    };
    switch (match) {
        case MF_ATTRIBUTES_MATCH_OUR_ITEMS: return all_in(ours, theirs);
        case MF_ATTRIBUTES_MATCH_THEIR_ITEMS: return all_in(theirs, ours);
        case MF_ATTRIBUTES_MATCH_ALL_ITEMS:
            return ours.size() == theirs.size() && all_in(ours, theirs);
        case MF_ATTRIBUTES_MATCH_INTERSECTION:
            for (const auto& it : ours) {
                if (const Item* o = find(theirs, it.key); o != nullptr && !items_equal(*o, it)) {
                    return false;
                }
            }
            return true;
        case MF_ATTRIBUTES_MATCH_SMALLER:
            return ours.size() <= theirs.size() ? all_in(ours, theirs) : all_in(theirs, ours);
        default:
            return std::nullopt;
    }
}

// Every item of any IMFAttributes. A guest-implemented store is read through
// its own vtable: GetCount (slot 30) then GetItemByIndex (slot 31) with the
// key and PROPVARIANT staged in task memory; each PROPVARIANT is then freed
// the way PropVariantClear frees it (CoTaskMem for CLSID / LPWSTR / BLOB,
// Release for VT_UNKNOWN), so the snapshot holds no reference.
std::optional<std::vector<MfAttributeStore::Item>> MfAttributeStore::read_any(
    MfRuntime& rt, Marshaler& m, GuestAddr attrs, u32& hr) {
    hr = S_OK_HR;
    if (auto own = rt.table.find_as<MfAttributeObject>(attrs)) return own->attrs.items();
    if (!rt.services.vtable_call || !rt.services.task_alloc) {
        hr = E_NOINTERFACE_HR;  // nothing can reach a guest object
        return std::nullopt;
    }
    const bool is64 = m.cpu_is_64bit();
    const GuestAddr stage = rt.task_alloc(8 + 16 + 24);
    if (stage == 0) {
        hr = E_OUTOFMEMORY_HR;
        return std::nullopt;
    }
    const GuestAddr pcount = stage, pkey = stage + 8, pv = stage + 24;
    std::vector<Item> out;
    (void)m.write_u32(pcount, 0);
    const u64 cargs[2] = {attrs, pcount};
    hr = rt.call(m, attrs, 30, cargs, 2);
    const u32 count = m.read_u32(pcount).value_or(0);
    for (u32 i = 0; !(hr & 0x80000000u) && i < count; ++i) {
        std::vector<u8> zero(24, 0);
        (void)m.memory().write_bytes(pv, zero.data(), zero.size());
        const u64 args[4] = {attrs, i, pkey, pv};
        hr = rt.call(m, attrs, 31, args, 4);
        if (hr & 0x80000000u) break;
        Item it;
        if (!read_guid(m, pkey, it.key) || !read_propvariant(m, pv, it)) {
            hr = E_POINTER_HR;
            break;
        }
        if (it.vt == kVtClsid || it.vt == kVtLpwstr || it.vt == kVtBlob) {
            const GuestAddr at = pv + 8 + (it.vt == kVtBlob ? (is64 ? 8u : 4u) : 0u);
            if (auto p = m.read_ptr(at); p.is_ok() && p.value() != 0) rt.task_free(static_cast<GuestAddr>(p.value()));
        } else if (it.vt == kVtUnknown) {
            (void)rt.release(m, it.punk);
        }
        out.push_back(std::move(it));
    }
    rt.task_free(stage);
    if (hr & 0x80000000u) return std::nullopt;
    hr = S_OK_HR;
    return out;
}

// ---------------------------------------------------------------------------
// Store
// ---------------------------------------------------------------------------

MfAttributeStore::Item* MfAttributeStore::find_locked(const MfGuid& key) {
    for (auto& it : m_items) {
        if (it.key == key) return &it;
    }
    return nullptr;
}

const MfAttributeStore::Item* MfAttributeStore::find_locked(const MfGuid& key) const {
    for (const auto& it : m_items) {
        if (it.key == key) return &it;
    }
    return nullptr;
}

bool MfAttributeStore::contains_equal_locked(const Item& it) const {
    for (const auto& other : m_items) {
        if (other.key == it.key) return items_equal(other, it);
    }
    return false;
}

void MfAttributeStore::put_locked(Marshaler& m, Item item) {
    GuestAddr release_after = 0;
    if (Item* existing = find_locked(item.key)) {
        if (existing->vt == kVtUnknown) release_after = existing->punk;
        *existing = std::move(item);  // position kept (recorded)
    } else {
        if (m_rt.staged_contracts) {
            // Recorded enumeration order (mf_platform_probe "attribute
            // order"): items are kept ordered by Data1, a new key going
            // before the keys whose Data1 is equal or greater (insert at the
            // lower bound).
            auto at = m_items.begin();
            while (at != m_items.end() && at->key.data1 < item.key.data1) ++at;
            m_items.insert(at, std::move(item));
        } else {
            // The live MFCreateAttributes / MFCreateMediaType path keeps the
            // insertion order guests see today until the gate switches it
            // (nothing guest-visible changes while the gate is off).
            m_items.push_back(std::move(item));
        }
    }
    // After the container is settled: Release may re-enter this store.
    if (release_after != 0) (void)m_rt.release(m, release_after);
}

std::vector<MfAttributeStore::Item> MfAttributeStore::items() const {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    return m_items;
}

std::optional<MfAttributeStore::Item> MfAttributeStore::get(const MfGuid& key) const {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const Item* it = find_locked(key);
    if (it == nullptr) return std::nullopt;
    return *it;
}

std::optional<u32> MfAttributeStore::get_u32(const MfGuid& key) const {
    auto it = get(key);
    if (!it || it->vt != kVtUi4) return std::nullopt;
    return it->u32v;
}

std::optional<u64> MfAttributeStore::get_u64(const MfGuid& key) const {
    auto it = get(key);
    if (!it || it->vt != kVtUi8) return std::nullopt;
    return it->u64v;
}

std::optional<MfGuid> MfAttributeStore::get_guid(const MfGuid& key) const {
    auto it = get(key);
    if (!it || it->vt != kVtClsid) return std::nullopt;
    return it->guid;
}

usize MfAttributeStore::count() const {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    return m_items.size();
}

void MfAttributeStore::set(Marshaler& m, Item item) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (item.vt == kVtUnknown) m_rt.add_ref(m, item.punk);
    put_locked(m, std::move(item));
}

void MfAttributeStore::set_u32(Marshaler& m, const MfGuid& key, u32 v) {
    Item it; it.key = key; it.vt = kVtUi4; it.u32v = v;
    set(m, std::move(it));
}

void MfAttributeStore::set_u64(Marshaler& m, const MfGuid& key, u64 v) {
    Item it; it.key = key; it.vt = kVtUi8; it.u64v = v;
    set(m, std::move(it));
}

void MfAttributeStore::set_guid(Marshaler& m, const MfGuid& key, const MfGuid& v) {
    Item it; it.key = key; it.vt = kVtClsid; it.guid = v;
    set(m, std::move(it));
}

void MfAttributeStore::set_blob(Marshaler& m, const MfGuid& key, std::vector<u8> v) {
    Item it; it.key = key; it.vt = kVtBlob; it.blob = std::move(v);
    set(m, std::move(it));
}

void MfAttributeStore::erase(Marshaler& m, const MfGuid& key) {
    GuestAddr punk = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        for (usize i = 0; i < m_items.size(); ++i) {
            if (m_items[i].key != key) continue;
            punk = m_items[i].vt == kVtUnknown ? m_items[i].punk : 0;
            m_items.erase(m_items.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    (void)m_rt.release(m, punk);
}

void MfAttributeStore::clear(Marshaler& m) {
    std::vector<GuestAddr> unknowns;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        for (const auto& it : m_items) {
            if (it.vt == kVtUnknown && it.punk != 0) unknowns.push_back(it.punk);
        }
        m_items.clear();
    }
    for (const GuestAddr punk : unknowns) (void)m_rt.release(m, punk);
}

void MfAttributeStore::assign(Marshaler& m, const std::vector<Item>& items) {
    std::vector<GuestAddr> released;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        for (const auto& it : m_items) {
            if (it.vt == kVtUnknown && it.punk != 0) released.push_back(it.punk);
        }
        m_items.clear();
        for (const auto& it : items) {
            if (it.vt == kVtUnknown) m_rt.add_ref(m, it.punk);
            if (m_rt.staged_contracts) {
                // Recorded (mf_m7_inventory_c_probe "attr copy target"):
                // CopyAllItems sets the items one by one into the emptied
                // target, so each goes to its Data1 lower bound and items of
                // equal Data1 come out in reverse source order.
                auto at = m_items.begin();
                while (at != m_items.end() && at->key.data1 < it.key.data1) ++at;
                m_items.insert(at, it);
            } else {
                m_items.push_back(it);
            }
        }
    }
    for (const GuestAddr punk : released) (void)m_rt.release(m, punk);
}

void MfAttributeStore::assign_in_order(Marshaler& m, const std::vector<Item>& items) {
    std::vector<GuestAddr> released;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        for (const auto& it : m_items) {
            if (it.vt == kVtUnknown && it.punk != 0) released.push_back(it.punk);
        }
        m_items = items;
        for (const auto& it : m_items) {
            if (it.vt == kVtUnknown) m_rt.add_ref(m, it.punk);
        }
    }
    for (const GuestAddr punk : released) (void)m_rt.release(m, punk);
}

u32 MfAttributeStore::copy_to(Marshaler& m, GuestAddr dest_ptr) {
    if (dest_ptr == 0) return E_POINTER_HR;
    auto dest_obj = m_rt.table.find_as<MfAttributeObject>(dest_ptr);
    if (!dest_obj) return copy_to_foreign(m, dest_ptr);
    MfAttributeStore& dest = dest_obj->attrs;
    if (&dest == this) return S_OK_HR;
    std::vector<Item> copy;
    u32 hr = S_OK_HR;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        for (const auto& it : m_items) {
            if (it.vt == kVtEmpty) { hr = MF_E_INVALIDTYPE_HR; break; }
            copy.push_back(it);
        }
    }
    dest.assign(m, copy);
    return hr;
}

// CopyAllItems into an attribute store the guest implements: its
// DeleteAllItems (slot 20) and SetItem (slot 18) through its own vtable, with
// the key and PROPVARIANT staged in task memory for the duration of each call.
u32 MfAttributeStore::copy_to_foreign(Marshaler& m, GuestAddr dest) {
    // The guest-call path is a construction requirement of every MfRuntime
    // that hands out cells (MfPlatServices::vtable_call / task_alloc).
    if (!m_rt.services.vtable_call || !m_rt.services.task_alloc) return E_NOINTERFACE_HR;
    const u64 clear_args[1] = {dest};
    if (const u32 hr = m_rt.call(m, dest, 20, clear_args, 1); hr & 0x80000000u) return hr;
    const bool is64 = m.cpu_is_64bit();
    const GuestAddr staging = m_rt.task_alloc(16 + (is64 ? 24u : 16u));
    if (staging == 0) return E_OUTOFMEMORY_HR;
    const std::vector<Item> src = items();
    u32 hr = S_OK_HR;
    for (const auto& it : src) {
        if (it.vt == kVtEmpty) { hr = MF_E_INVALIDTYPE_HR; break; }
        const GuestAddr pv = staging + 16;
        if (!write_guid(m, staging, it.key)) { hr = E_POINTER_HR; break; }
        // write_propvariant AddRefs an IUnknown for the staged copy; the
        // guest's SetItem takes its own reference, so drop ours afterwards.
        if (hr = write_propvariant(m_rt, m, pv, it); hr != S_OK_HR) break;
        const u64 args[3] = {dest, staging, pv};
        hr = m_rt.call(m, dest, 18, args, 3);
        // Free what the staged PROPVARIANT owns (PropVariantClear's job).
        if (it.vt == kVtClsid || it.vt == kVtLpwstr || it.vt == kVtBlob) {
            auto p = m.read_ptr(pv + 8 + (it.vt == kVtBlob ? (is64 ? 8u : 4u) : 0u));
            if (p.is_ok() && p.value() != 0) m_rt.task_free(static_cast<GuestAddr>(p.value()));
        } else if (it.vt == kVtUnknown) {
            (void)m_rt.release(m, it.punk);
        }
        if (hr & 0x80000000u) break;
    }
    m_rt.task_free(staging);
    return hr;
}

// ---------------------------------------------------------------------------
// Blobs
// ---------------------------------------------------------------------------

namespace {
constexpr u32 kBlobMagic = 0x494D4641u;  // "AFMI" (recorded bytes 41 46 4d 49)
constexpr u32 kBlobHeader = 8;
constexpr u32 kBlobItem = 32;
constexpr u32 MF_E_BUFFERTOOSMALL_HR = 0xC00D36B1u;

[[nodiscard]] bool serialised(u16 vt) {
    return vt == kVtUi4 || vt == kVtUi8 || vt == kVtR8 || vt == kVtClsid || vt == kVtLpwstr || vt == kVtBlob;
}
[[nodiscard]] u32 payload_bytes(const MfAttributeStore::Item& it) {
    switch (it.vt) {
        case kVtClsid: return 16;
        case kVtLpwstr: return static_cast<u32>((it.str.size() + 1) * 2);
        case kVtBlob: return static_cast<u32>(it.blob.size());
        default: return 0;
    }
}
void put32(std::vector<u8>& b, usize at, u32 v) { std::memcpy(b.data() + at, &v, 4); }
void put64(std::vector<u8>& b, usize at, u64 v) { std::memcpy(b.data() + at, &v, 8); }
} // namespace

u32 MfAttributeStore::blob_size() const {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    u64 n = kBlobHeader;
    for (const auto& it : m_items) {
        if (!serialised(it.vt)) continue;
        n += kBlobItem + payload_bytes(it);
    }
    return static_cast<u32>(n);
}

u32 MfAttributeStore::to_blob(Marshaler& m, GuestAddr buf, u32 size) const {
    const std::vector<u8> b = to_blob_bytes();
    if (size < b.size()) return MF_E_BUFFERTOOSMALL_HR;  // recorded "short by 1 -> c00d36b1"
    return m.memory().write_bytes(buf, b.data(), b.size()).is_ok() ? S_OK_HR : E_POINTER_HR;
}

std::vector<u8> MfAttributeStore::to_blob_bytes() const {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const u32 need = blob_size();
    std::vector<u8> b(need, 0);
    u32 count = 0;
    for (const auto& it : m_items) count += serialised(it.vt) ? 1u : 0u;
    put32(b, 0, kBlobMagic);
    put32(b, 4, count);
    usize slot = kBlobHeader;
    u32 data = kBlobHeader + count * kBlobItem;
    for (const auto& it : m_items) {
        if (!serialised(it.vt)) continue;
        std::memcpy(b.data() + slot, &it.key, 16);
        put32(b, slot + 16, it.vt);
        switch (it.vt) {
            case kVtUi4: put64(b, slot + 24, it.u32v); break;
            case kVtUi8: put64(b, slot + 24, it.u64v); break;
            case kVtR8: { u64 bits; std::memcpy(&bits, &it.dbl, 8); put64(b, slot + 24, bits); break; }
            default: {
                const u32 n = payload_bytes(it);
                put32(b, slot + 24, n);
                put32(b, slot + 28, data);
                if (it.vt == kVtClsid) std::memcpy(b.data() + data, &it.guid, 16);
                else if (it.vt == kVtBlob && n) std::memcpy(b.data() + data, it.blob.data(), n);
                else if (it.vt == kVtLpwstr) {
                    const auto raw = utf16_bytes(it.str);
                    std::memcpy(b.data() + data, raw.data(), raw.size());
                }
                data += n;
            }
        }
        slot += kBlobItem;
    }
    return b;
}

u32 MfAttributeStore::from_blob(Marshaler& m, GuestAddr buf, u32 size) {
    if (size < kBlobHeader) return E_INVALIDARG_HR;  // recorded "size 0 -> 80070057"
    std::vector<u8> b(size);
    if (m.memory().read_bytes(buf, b.data(), size).is_err()) return E_POINTER_HR;
    return from_blob_bytes(m, b);
}

u32 MfAttributeStore::from_blob_bytes(Marshaler& m, std::span<const u8> b) {
    auto items = parse_blob(b);
    if (!items) return E_INVALIDARG_HR;
    clear(m);
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    for (auto& it : *items) put_locked(m, std::move(it));
    return S_OK_HR;
}

std::optional<std::vector<MfAttributeStore::Item>> MfAttributeStore::parse_blob(std::span<const u8> b) {
    const u32 size = static_cast<u32>(b.size());
    if (b.size() < kBlobHeader || b.size() > 0xFFFFFFFFu) return std::nullopt;  // recorded "size 0 -> 80070057"
    u32 magic = 0, count = 0;
    std::memcpy(&magic, b.data(), 4);
    // Recorded (mf_m1_addenda_probe "magic byte N flipped" / "magic zero"):
    // a blob without the magic is refused and the store is left as it was.
    if (magic != kBlobMagic) return std::nullopt;
    std::memcpy(&count, b.data() + 4, 4);
    if (static_cast<u64>(count) * kBlobItem + kBlobHeader > size) return std::nullopt;  // recorded count corruption
    std::vector<Item> items;
    for (u32 i = 0; i < count; ++i) {
        const usize slot = kBlobHeader + static_cast<usize>(i) * kBlobItem;
        Item it;
        std::memcpy(&it.key, b.data() + slot, 16);
        u32 type = 0;
        std::memcpy(&type, b.data() + slot + 16, 4);
        if (type > 0xFFFFu || !serialised(static_cast<u16>(type))) return std::nullopt;  // recorded type corruption
        it.vt = static_cast<u16>(type);
        u64 v = 0;
        std::memcpy(&v, b.data() + slot + 24, 8);
        switch (it.vt) {
            case kVtUi4: it.u32v = static_cast<u32>(v); break;
            case kVtUi8: it.u64v = v; break;
            case kVtR8: std::memcpy(&it.dbl, &v, 8); break;
            default: {
                const u32 n = static_cast<u32>(v);
                const u32 off = static_cast<u32>(v >> 32);
                if (static_cast<u64>(off) + n > size) return std::nullopt;  // recorded truncation
                if (it.vt == kVtClsid) {
                    if (n != 16) return std::nullopt;
                    std::memcpy(&it.guid, b.data() + off, 16);
                } else if (it.vt == kVtBlob) {
                    it.blob.assign(b.begin() + off, b.begin() + off + n);
                } else {
                    if (n < 2 || (n & 1)) return std::nullopt;
                    for (u32 k = 0; k + 1 < n; k += 2) {
                        const char16_t c = static_cast<char16_t>(b[off + k] | (b[off + k + 1] << 8));
                        if (c == 0) break;
                        it.str.push_back(c);
                    }
                }
            }
        }
        items.push_back(std::move(it));
    }
    return items;
}


// ---------------------------------------------------------------------------
// Dispatch (IMFAttributes slots 3..32)
// ---------------------------------------------------------------------------

u32 MfAttributeStore::dispatch(u32 slot, Marshaler& m) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    const bool is64 = m.cpu_is_64bit();
    MfGuid key;
    // Every slot but Compare, DeleteAllItems, LockStore, UnlockStore,
    // GetCount, GetItemByIndex and CopyAllItems starts with REFGUID guidKey.
    const bool has_key = !(slot == 6 || slot == 20 || slot == 28 || slot == 29 ||
                           slot == 30 || slot == 31 || slot == 32);
    if (has_key && !read_guid(m, m.arg_ptr(1), key)) return E_INVALIDARG_HR;
    Item* item = has_key ? find_locked(key) : nullptr;

    // Typed getter: MF_E_ATTRIBUTENOTFOUND, then MF_E_INVALIDTYPE; the output
    // is untouched on either (measured).
    const auto typed = [&](u16 vt) -> u32 {
        if (item == nullptr) return MF_E_ATTRIBUTENOTFOUND_HR;
        if (item->vt != vt) return MF_E_INVALIDTYPE_HR;
        return S_OK_HR;
    };
    const auto write_str = [&](GuestAddr at, const std::u16string& s) {
        const auto raw = utf16_bytes(s);
        return m.memory().write_bytes(at, raw.data(), raw.size()).is_ok();
    };

    switch (slot) {
        case 3: { // GetItem(key, PROPVARIANT* pValue)
            if (item == nullptr) return MF_E_ATTRIBUTENOTFOUND_HR;
            const GuestAddr pv = m.arg_ptr(2);
            if (pv == 0) return S_OK_HR; // Learn: a null pValue only tests the key
            return write_propvariant(m_rt, m, pv, *item);
        }
        case 4: { // GetItemType(key, MF_ATTRIBUTE_TYPE*)
            if (item == nullptr) return MF_E_ATTRIBUTENOTFOUND_HR;
            return m.write_u32(m.arg_ptr(2), item->vt).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 5: { // CompareItem(key, REFPROPVARIANT, BOOL*)
            const GuestAddr pb = m.arg_ptr(3);
            Item theirs;
            bool equal = false;
            if (item != nullptr && read_propvariant(m, m.arg_ptr(2), theirs)) {
                equal = items_equal(*item, theirs);
            }
            return m.write_u32(pb, equal ? 1u : 0u).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 6: { // Compare(IMFAttributes* pTheirs, MF_ATTRIBUTES_MATCH_TYPE, BOOL*)
            const u32 match = m.arg32(2);
            const GuestAddr pb = m.arg_ptr(3);
            const GuestAddr their_ptr = m.arg_ptr(1);
            if (their_ptr == 0) return E_POINTER_HR;
            auto theirs = m_rt.table.find_as<MfAttributeObject>(their_ptr);
            std::optional<bool> result;
            if (theirs) {
                std::unique_lock<std::recursive_mutex> their_lock(theirs->attrs.m_mutex, std::defer_lock);
                if (&theirs->attrs != this) their_lock.lock();
                result = compare(*this, theirs->attrs, match);
            } else {
                if (!m_rt.staged_contracts) {
                    // Live path while the gate is off keeps today's refusal.
                    static std::atomic<bool> once{false};
                    unimplemented_once(once, "IMFAttributes::Compare",
                                       "pTheirs is not a Vitreo attribute store (staged until M7)");
                    return E_NOTIMPL_HR;
                }
                // A guest-implemented IMFAttributes: read it through its vtable.
                u32 rhr = S_OK_HR;
                auto snapshot = read_any(m_rt, m, their_ptr, rhr);
                if (!snapshot) return rhr;
                result = compare_items(m_items, *snapshot, match);
            }
            if (!result) return E_INVALIDARG_HR;
            return m.write_u32(pb, *result ? 1u : 0u).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 7: { // GetUINT32
            if (const u32 hr = typed(kVtUi4); hr != S_OK_HR) return hr;
            return m.write_u32(m.arg_ptr(2), item->u32v).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 8: { // GetUINT64
            if (const u32 hr = typed(kVtUi8); hr != S_OK_HR) return hr;
            return m.write_u64(m.arg_ptr(2), item->u64v).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 9: { // GetDouble
            if (const u32 hr = typed(kVtR8); hr != S_OK_HR) return hr;
            u64 bits = 0;
            std::memcpy(&bits, &item->dbl, sizeof(bits));
            return m.write_u64(m.arg_ptr(2), bits).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 10: { // GetGUID
            if (const u32 hr = typed(kVtClsid); hr != S_OK_HR) return hr;
            return write_guid(m, m.arg_ptr(2), item->guid) ? S_OK_HR : E_POINTER_HR;
        }
        case 11: { // GetStringLength(key, UINT32*)
            if (const u32 hr = typed(kVtLpwstr); hr != S_OK_HR) return hr;
            return m.write_u32(m.arg_ptr(2), static_cast<u32>(item->str.size())).is_ok()
                       ? S_OK_HR : E_POINTER_HR;
        }
        case 12: { // GetString(key, LPWSTR, UINT32 cchBufSize, UINT32* pcchLength)
            if (const u32 hr = typed(kVtLpwstr); hr != S_OK_HR) return hr;
            const GuestAddr buf = m.arg_ptr(2);
            const u32 cch = m.arg32(3);
            const GuestAddr pcch = m.arg_ptr(4);
            const u32 len = static_cast<u32>(item->str.size());
            if (pcch != 0 && m.write_u32(pcch, len).is_err()) return E_POINTER_HR;
            // Measured: the buffer is untouched and the length is still
            // reported when the buffer cannot hold the string plus NUL.
            if (cch <= len) return E_NOT_SUFFICIENT_BUFFER_HR;
            return write_str(buf, item->str) ? S_OK_HR : E_POINTER_HR;
        }
        case 13: { // GetAllocatedString(key, LPWSTR*, UINT32*)
            if (const u32 hr = typed(kVtLpwstr); hr != S_OK_HR) return hr;
            const GuestAddr p = m_rt.task_alloc((static_cast<u64>(item->str.size()) + 1) * 2);
            if (p == 0) return E_OUTOFMEMORY_HR;
            if (!write_str(p, item->str) || m.write_ptr(m.arg_ptr(2), p).is_err()) {
                m_rt.task_free(p);
                return E_POINTER_HR;
            }
            if (const GuestAddr pcch = m.arg_ptr(3); pcch != 0) {
                (void)m.write_u32(pcch, static_cast<u32>(item->str.size()));
            }
            return S_OK_HR;
        }
        case 14: { // GetBlobSize(key, UINT32*)
            if (const u32 hr = typed(kVtBlob); hr != S_OK_HR) return hr;
            return m.write_u32(m.arg_ptr(2), static_cast<u32>(item->blob.size())).is_ok()
                       ? S_OK_HR : E_POINTER_HR;
        }
        case 15: { // GetBlob(key, UINT8* pBuf, UINT32 cbBufSize, UINT32* pcbBlobSize)
            if (const u32 hr = typed(kVtBlob); hr != S_OK_HR) return hr;
            const GuestAddr buf = m.arg_ptr(2);
            const u32 cb = m.arg32(3);
            const GuestAddr pcb = m.arg_ptr(4);
            const u32 size = static_cast<u32>(item->blob.size());
            if (pcb != 0 && m.write_u32(pcb, size).is_err()) return E_POINTER_HR;
            if (cb < size) return E_NOT_SUFFICIENT_BUFFER_HR;
            if (size == 0) return S_OK_HR;
            return m.memory().write_bytes(buf, item->blob.data(), size).is_ok()
                       ? S_OK_HR : E_POINTER_HR;
        }
        case 16: { // GetAllocatedBlob(key, UINT8**, UINT32*)
            if (const u32 hr = typed(kVtBlob); hr != S_OK_HR) return hr;
            const u32 size = static_cast<u32>(item->blob.size());
            const GuestAddr p = m_rt.task_alloc(size == 0 ? 1u : size);
            if (p == 0) return E_OUTOFMEMORY_HR;
            if ((size != 0 && m.memory().write_bytes(p, item->blob.data(), size).is_err()) ||
                m.write_ptr(m.arg_ptr(2), p).is_err()) {
                m_rt.task_free(p);
                return E_POINTER_HR;
            }
            if (const GuestAddr pcb = m.arg_ptr(3); pcb != 0) (void)m.write_u32(pcb, size);
            return S_OK_HR;
        }
        case 17: { // GetUnknown(key, REFIID, LPVOID*)
            const GuestAddr ppv = m.arg_ptr(3);
            if (ppv == 0) return E_POINTER_HR;
            if (const u32 hr = typed(kVtUnknown); hr != S_OK_HR) {
                (void)m.write_ptr(ppv, 0); // measured: null on not-found
                return hr;
            }
            if (item->punk == 0) {
                (void)m.write_ptr(ppv, 0);
                return E_NOINTERFACE_HR;
            }
            const GuestAddr punk = item->punk;
            lock.unlock();  // the callee may re-enter this store
            return m_rt.query(m, punk, m.arg_ptr(2), ppv);
        }
        case 18: { // SetItem(key, REFPROPVARIANT)
            Item value;
            value.key = key;
            if (!read_propvariant(m, m.arg_ptr(2), value)) return E_INVALIDARG_HR;
            if (!is_attribute_type(value.vt)) {
                // Measured: the rejected key stays behind as an empty item.
                Item empty;
                empty.key = key;
                put_locked(m, std::move(empty));
                return MF_E_INVALIDTYPE_HR;
            }
            if (value.vt == kVtUnknown) m_rt.add_ref(m, value.punk);
            put_locked(m, std::move(value));
            return S_OK_HR;
        }
        case 19: // DeleteItem(key): S_OK whether or not it exists (measured)
            erase(m, key);
            return S_OK_HR;
        case 20: // DeleteAllItems
            clear(m);
            return S_OK_HR;
        case 21: { // SetUINT32(key, UINT32)
            Item v; v.key = key; v.vt = kVtUi4; v.u32v = m.arg32(2);
            put_locked(m, std::move(v));
            return S_OK_HR;
        }
        case 22: { // SetUINT64(key, UINT64): two x86 stack slots
            Item v; v.key = key; v.vt = kVtUi8;
            v.u64v = is64 ? m.arg(2) : ((m.arg(2) & 0xFFFFFFFFull) | (m.arg(3) << 32));
            put_locked(m, std::move(v));
            return S_OK_HR;
        }
        case 23: { // SetDouble(key, double): XMM2 on x64, two slots on x86
            Item v; v.key = key; v.vt = kVtR8; v.dbl = m.arg_f64(2);
            put_locked(m, std::move(v));
            return S_OK_HR;
        }
        case 24: { // SetGUID(key, REFGUID)
            Item v; v.key = key; v.vt = kVtClsid;
            if (!read_guid(m, m.arg_ptr(2), v.guid)) return E_INVALIDARG_HR;
            put_locked(m, std::move(v));
            return S_OK_HR;
        }
        case 25: { // SetString(key, LPCWSTR)
            const GuestAddr wsz = m.arg_ptr(2);
            if (wsz == 0) return E_INVALIDARG_HR; // not documented; unmeasured
            Item v; v.key = key; v.vt = kVtLpwstr;
            if (!read_utf16(m, wsz, v.str)) return E_INVALIDARG_HR;
            put_locked(m, std::move(v));
            return S_OK_HR;
        }
        case 26: { // SetBlob(key, const UINT8*, UINT32)
            const GuestAddr buf = m.arg_ptr(2);
            const u32 cb = m.arg32(3);
            Item v; v.key = key; v.vt = kVtBlob; v.blob.assign(cb, 0);
            if (cb != 0 && (buf == 0 || m.memory().read_bytes(buf, v.blob.data(), cb).is_err())) {
                return E_INVALIDARG_HR;
            }
            put_locked(m, std::move(v));
            return S_OK_HR;
        }
        case 27: { // SetUnknown(key, IUnknown*)
            const GuestAddr punk = m.arg_ptr(2);
            if (punk == 0) return E_INVALIDARG_HR; // not documented; unmeasured
            Item v; v.key = key; v.vt = kVtUnknown; v.punk = punk;
            m_rt.add_ref(m, punk);
            put_locked(m, std::move(v));
            return S_OK_HR;
        }
        case 28: // LockStore: held until UnlockStore from the same thread
            m_mutex.lock();
            ++m_lock_depth;
            return S_OK_HR;
        case 29: // UnlockStore
            if (m_lock_depth != 0) {
                --m_lock_depth;
                m_mutex.unlock();
            }
            return S_OK_HR;
        case 30: // GetCount(UINT32*)
            return m.write_u32(m.arg_ptr(1), static_cast<u32>(m_items.size())).is_ok()
                       ? S_OK_HR : E_POINTER_HR;
        case 31: { // GetItemByIndex(UINT32, GUID*, PROPVARIANT*)
            const u32 index = m.arg32(1);
            if (index >= m_items.size()) return E_INVALIDARG_HR; // outputs untouched
            const Item& it = m_items[index];
            if (const GuestAddr pkey = m.arg_ptr(2); pkey != 0 && !write_guid(m, pkey, it.key)) {
                return E_POINTER_HR;
            }
            if (const GuestAddr pv = m.arg_ptr(3); pv != 0) return write_propvariant(m_rt, m, pv, it);
            return S_OK_HR;
        }
        case 32: // CopyAllItems(IMFAttributes* pDest): replaces pDest's items
            return copy_to(m, m.arg_ptr(1));
        default:
            return E_NOTIMPL_HR;
    }
}

} // namespace vitreo::winapi::mfplat
