// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_collection.hpp"

namespace vitreo::winapi::inline mfplat {

namespace {
constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_UNEXPECTED_HR = 0x8000FFFFu;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
} // namespace

void MfCollectionObject::append(Marshaler& m, GuestAddr punk) {
    m_rt.add_ref(m, punk);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_items.push_back(punk);
}

std::vector<GuestAddr> MfCollectionObject::elements() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_items;
}

void MfCollectionObject::clear(Marshaler& m) {
    std::vector<GuestAddr> old;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        old.swap(m_items);
    }
    for (GuestAddr p : old) (void)m_rt.release(m, p);  // recorded "a1 refcount after RemoveAll -> 1"
}

u64 MfCollectionObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    switch (slot) {
        case 3: { // GetElementCount(DWORD*)
            const u32 n = static_cast<u32>(elements().size());
            return m.write_u32(m.arg_ptr(1), n).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 4: { // GetElement(DWORD, IUnknown**)
            const u32 i = m.arg32(1);
            const GuestAddr out = m.arg_ptr(2);
            GuestAddr p = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (i >= m_items.size()) return E_INVALIDARG_HR;  // recorded
                p = m_items[i];
            }
            if (out == 0) return E_POINTER_HR;
            if (p == 0) {
                (void)m.write_ptr(out, 0);
                return E_UNEXPECTED_HR;  // recorded "NULL slot -> 8000ffff null"
            }
            m_rt.add_ref(m, p);
            return m.write_ptr(out, p).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 5: // AddElement(IUnknown*): NULL stored (recorded)
            append(m, m.arg_ptr(1));
            return S_OK_HR;
        case 6: { // RemoveElement(DWORD, IUnknown**): the caller gets our reference
            const u32 i = m.arg32(1);
            const GuestAddr out = m.arg_ptr(2);
            std::lock_guard<std::mutex> lock(m_mutex);
            if (i >= m_items.size()) return E_INVALIDARG_HR;  // recorded: out untouched
            if (out == 0) return E_POINTER_HR;
            const GuestAddr p = m_items[i];
            if (m.write_ptr(out, p).is_err()) return E_POINTER_HR;
            m_items.erase(m_items.begin() + i);
            return S_OK_HR;
        }
        case 7: { // InsertElementAt(DWORD, IUnknown*)
            const u32 i = m.arg32(1);
            const GuestAddr p = m.arg_ptr(2);
            m_rt.add_ref(m, p);
            std::lock_guard<std::mutex> lock(m_mutex);
            // Recorded: past the end grows the list with NULL entries.
            if (i > m_items.size()) m_items.resize(i, 0);
            m_items.insert(m_items.begin() + i, p);
            return S_OK_HR;
        }
        case 8: // RemoveAllElements
            clear(m);
            return S_OK_HR;
        default:
            return E_NOTIMPL_HR;
    }
}

u32 MfCollections::create(Marshaler& m, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;
    auto c = std::make_shared<MfCollectionObject>(m_rt);
    const GuestAddr cell = m_rt.table.create(m, c, MfIface::Collection);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
}

u32 MfCollections::append(Marshaler& m, GuestAddr coll, GuestAddr punk) {
    auto c = m_rt.table.find_as<MfCollectionObject>(coll);
    if (!c) return E_INVALIDARG_HR;
    c->append(m, punk);
    return S_OK_HR;
}

} // namespace vitreo::winapi::mfplat
