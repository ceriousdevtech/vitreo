// SPDX-License-Identifier: LGPL-2.1-only

/// @file ole_picture.cpp
/// @brief The OLE standard picture object: guest plumbing, GDI handles,
///        persistence and rendering. The COM methods and exports are in
///        ole_picture_methods.cpp. Contract: ole_picture.hpp.

#include "winapi/com/oleaut32/ole_picture.hpp"
#include "vitreo/com_iids.hpp"

#include "capsule/vfs/vfs.hpp"
#include "winapi/com/ole32/com_core.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "winapi/com/oleaut32/ole_picture_codec.hpp"
#include "winapi/com/oleaut32/oleaut32.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace vitreo::winapi::inline oleaut32 {

namespace {

constexpr Guid kIidPicture{0x7bf80980, 0xbf32, 0x101a, {0x8b, 0xbb, 0x00, 0xaa, 0x00, 0x30, 0x0c, 0xab}};
constexpr Guid kIidPictureDisp{0x7bf80981, 0xbf32, 0x101a, {0x8b, 0xbb, 0x00, 0xaa, 0x00, 0x30, 0x0c, 0xab}};
constexpr Guid kIidPicture2{0xf5185dd8, 0x2012, 0x4b0b, {0xaa, 0xd9, 0xf0, 0x52, 0xc6, 0xbd, 0x48, 0x2b}};
constexpr Guid kIidCpc{0xb196b284, 0xbab4, 0x101a, {0xb6, 0x9c, 0x00, 0xaa, 0x00, 0x34, 0x1d, 0x07}};
constexpr Guid kIidCp{0xb196b286, 0xbab4, 0x101a, {0xb6, 0x9c, 0x00, 0xaa, 0x00, 0x34, 0x1d, 0x07}};
constexpr Guid kIidEnumConnections{0xb196b287, 0xbab4, 0x101a, {0xb6, 0x9c, 0x00, 0xaa, 0x00, 0x34, 0x1d, 0x07}};
constexpr Guid kIidPropertyNotifySink{0x9bfbbc02, 0xeff1, 0x101a, {0x84, 0xed, 0x00, 0xaa, 0x00, 0x34, 0x1d, 0x07}};
constexpr Guid kClsidStdPicture{0x0be35204, 0x8f91, 0x11ce, {0x9d, 0xe3, 0x00, 0xaa, 0x00, 0x4b, 0xb8, 0x51}};
constexpr Guid kClsidStdFont{0x0be35203, 0x8f91, 0x11ce, {0x9d, 0xe3, 0x00, 0xaa, 0x00, 0x4b, 0xb8, 0x51}};

bool same(const Guid& a, const Guid& b) { return std::memcmp(&a, &b, sizeof a) == 0; }

/// Interface slots of a picture object: base + slot * pointer size.
constexpr u32 kSlotPicture = 0, kSlotDisp = 1, kSlotPersist = 2, kSlotCpc = 3, kSlotPicture2 = 4, kSlotCount = 5;

struct VtableSpec {
    const char* name;
    u16 stdcall_bytes;
};

constexpr VtableSpec kUnknown[] = {
    {"Vitreo_StdPicture_QueryInterface", 12}, {"Vitreo_StdPicture_AddRef", 4}, {"Vitreo_StdPicture_Release", 4}};
constexpr VtableSpec kPictureMethods[] = {
    {"Vitreo_StdPicture_get_Handle", 8}, {"Vitreo_StdPicture_get_hPal", 8}, {"Vitreo_StdPicture_get_Type", 8},
    {"Vitreo_StdPicture_get_Width", 8}, {"Vitreo_StdPicture_get_Height", 8}, {"Vitreo_StdPicture_Render", 44},
    {"Vitreo_StdPicture_set_hPal", 8}, {"Vitreo_StdPicture_get_CurDC", 8}, {"Vitreo_StdPicture_SelectPicture", 16},
    {"Vitreo_StdPicture_get_KeepOriginalFormat", 8}, {"Vitreo_StdPicture_put_KeepOriginalFormat", 8},
    {"Vitreo_StdPicture_PictureChanged", 4}, {"Vitreo_StdPicture_SaveAsFile", 16},
    {"Vitreo_StdPicture_get_Attributes", 8}};
constexpr VtableSpec kDispMethods[] = {
    {"Vitreo_StdPicture_GetTypeInfoCount", 8}, {"Vitreo_StdPicture_GetTypeInfo", 16},
    {"Vitreo_StdPicture_GetIDsOfNames", 24}, {"Vitreo_StdPicture_Invoke", 36}};
constexpr VtableSpec kPersistMethods[] = {
    {"Vitreo_StdPicture_GetClassID", 8}, {"Vitreo_StdPicture_IsDirty", 4}, {"Vitreo_StdPicture_Load", 8},
    {"Vitreo_StdPicture_Save", 12}, {"Vitreo_StdPicture_GetSizeMax", 8}};
constexpr VtableSpec kCpcMethods[] = {
    {"Vitreo_StdPicture_EnumConnectionPoints", 8}, {"Vitreo_StdPicture_FindConnectionPoint", 12}};
constexpr VtableSpec kCpVtable[] = {
    {"Vitreo_StdPictureCP_QueryInterface", 12}, {"Vitreo_StdPictureCP_AddRef", 4},
    {"Vitreo_StdPictureCP_Release", 4}, {"Vitreo_StdPictureCP_GetConnectionInterface", 8},
    {"Vitreo_StdPictureCP_GetConnectionPointContainer", 8}, {"Vitreo_StdPictureCP_Advise", 12},
    {"Vitreo_StdPictureCP_Unadvise", 8}, {"Vitreo_StdPictureCP_EnumConnections", 8}};
constexpr VtableSpec kEnumVtable[] = {
    {"Vitreo_StdPictureEnum_QueryInterface", 12}, {"Vitreo_StdPictureEnum_AddRef", 4},
    {"Vitreo_StdPictureEnum_Release", 4}, {"Vitreo_StdPictureEnum_Next", 16},
    {"Vitreo_StdPictureEnum_Skip", 8}, {"Vitreo_StdPictureEnum_Reset", 4}, {"Vitreo_StdPictureEnum_Clone", 8}};
constexpr VtableSpec kFactoryVtable[] = {
    {"Vitreo_StdPictureFactory_QueryInterface", 12}, {"Vitreo_StdPictureFactory_AddRef", 4},
    {"Vitreo_StdPictureFactory_Release", 4}, {"Vitreo_StdPictureFactory_CreateInstance", 16},
    {"Vitreo_StdPictureFactory_LockServer", 8}};

/// Offsets of the vtables inside m_vtables, in pointers.
constexpr u32 kVtPicture = 0;                       // 3 + 14
constexpr u32 kVtDisp = kVtPicture + 17;            // 3 + 4
constexpr u32 kVtPersist = kVtDisp + 7;             // 3 + 5
constexpr u32 kVtCpc = kVtPersist + 8;              // 3 + 2
constexpr u32 kVtCp = kVtCpc + 5;                   // 8
constexpr u32 kVtEnum = kVtCp + 8;                  // 7
constexpr u32 kVtFactory = kVtEnum + 7;             // 5
constexpr u32 kVtTotal = kVtFactory + 5;

// gdi32 / user32 constants (wingdi.h, winuser.h).
constexpr u32 kSrcCopy = 0x00CC0020u, kSrcAnd = 0x008800C6u, kSrcPaint = 0x00EE0086u;
constexpr u32 kLogPixelsX = 88, kLogPixelsY = 90;
constexpr u32 kDiNormal = 3;
constexpr u32 kObjMetaDc = 4, kObjEnhMetaDc = 12;
constexpr u32 kMmAnisotropic = 8;

void log_once(std::once_flag& flag, const char* text) {
    std::call_once(flag, [text] { std::fprintf(stderr, "[vitreo] UNIMPLEMENTED %s\n", text); });
}

}  // namespace

using namespace olepic;

bool OlePictureManager::is_std_picture_clsid(const Guid& clsid) { return same(clsid, kClsidStdPicture); }
bool OlePictureManager::is_std_font_clsid(const Guid& clsid) { return same(clsid, kClsidStdFont); }

// ---- guest plumbing ------------------------------------------------------

u64 OlePictureManager::call(Marshaler& m, const char* dll, const char* function, std::initializer_list<u64> args) {
    if (!m_mgr.m_guest_call || m_mgr.m_thunks == nullptr) return 0;
    GuestAddr fn = 0;
    {
        const std::string key = std::string(dll) + "!" + function;
        std::lock_guard lock(m_mutex);
        auto it = m_thunk_cache.find(key);
        if (it != m_thunk_cache.end()) {
            fn = it->second;
        } else {
            auto addr = m_mgr.m_thunks->get_thunk_address(dll, function);
            if (addr.is_err()) {
                std::fprintf(stderr, "[oleaut32] picture: %s has no thunk\n", key.c_str());
                return 0;
            }
            fn = addr.value();
            m_thunk_cache.emplace(key, fn);
        }
    }
    std::vector<u64> a(args);
    const u64 r = m_mgr.m_guest_call(fn, a.data(), a.size(), m.cpu_is_64bit());
    return m.cpu_is_64bit() ? r : (r & 0xFFFFFFFFull);
}

u64 OlePictureManager::vcall(Marshaler& m, GuestAddr object, u32 slot, std::initializer_list<u64> args) {
    if (!m_mgr.m_guest_call || object == 0) return com::E_POINTER;
    const u32 ps = m.cpu_is_64bit() ? 8u : 4u;
    const GuestAddr vtbl = static_cast<GuestAddr>(m.read_ptr(object).value_or(0));
    const GuestAddr fn = vtbl ? static_cast<GuestAddr>(m.read_ptr(vtbl + slot * ps).value_or(0)) : 0;
    if (fn == 0) return com::E_POINTER;
    std::vector<u64> a;
    a.push_back(object);
    a.insert(a.end(), args.begin(), args.end());
    const u64 r = m_mgr.m_guest_call(fn, a.data(), a.size(), m.cpu_is_64bit());
    return m.cpu_is_64bit() ? r : (r & 0xFFFFFFFFull);
}

GuestAddr OlePictureManager::alloc(Marshaler& m, u32 bytes) {
    if (m_mgr.m_task_memory == nullptr) return 0;
    const GuestAddr a = m_mgr.m_task_memory->allocate(bytes ? bytes : 1);
    if (a != 0) {
        std::vector<u8> zero(bytes, 0);
        (void)m.memory().write_bytes(a, reinterpret_cast<const Byte*>(zero.data()), zero.size());
    }
    return a;
}

void OlePictureManager::release_alloc(GuestAddr address) {
    if (address != 0 && m_mgr.m_task_memory != nullptr) m_mgr.m_task_memory->free(address);
}

GuestAddr OlePictureManager::guest_bytes(Marshaler& m, const std::vector<u8>& bytes) {
    const GuestAddr a = alloc(m, static_cast<u32>(bytes.size()));
    if (a != 0 && !bytes.empty()) {
        (void)m.memory().write_bytes(a, reinterpret_cast<const Byte*>(bytes.data()), bytes.size());
    }
    return a;
}

bool OlePictureManager::ensure_vtables(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    {
        std::lock_guard lock(m_mutex);
        if (m_vtables != 0 && m_vtables_64 == is64) return true;
    }
    if (m_mgr.m_thunks == nullptr) return false;
    const u32 ps = is64 ? 8u : 4u;
    std::vector<GuestAddr> slots(kVtTotal, 0);
    auto fill = [&](u32 at, std::span<const VtableSpec> spec) {
        for (usize i = 0; i < spec.size(); ++i) {
            auto addr = m_mgr.m_thunks->get_thunk_address("oleaut32.dll", spec[i].name);
            if (addr.is_err()) return false;
            slots[at + i] = addr.value();
        }
        return true;
    };
    bool ok = true;
    for (u32 vt : {kVtPicture, kVtDisp, kVtPersist, kVtCpc}) ok = ok && fill(vt, kUnknown);
    ok = ok && fill(kVtPicture + 3, kPictureMethods) && fill(kVtDisp + 3, kDispMethods) &&
         fill(kVtPersist + 3, kPersistMethods) && fill(kVtCpc + 3, kCpcMethods) && fill(kVtCp, kCpVtable) &&
         fill(kVtEnum, kEnumVtable) && fill(kVtFactory, kFactoryVtable);
    if (!ok) return false;
    const GuestAddr table = alloc(m, kVtTotal * ps + ps);
    if (table == 0) return false;
    for (u32 i = 0; i < kVtTotal; ++i) (void)m.write_ptr(table + i * ps, slots[i]);
    // The class factory object: one vtable pointer.
    const GuestAddr factory = table + kVtTotal * ps;
    (void)m.write_ptr(factory, table + kVtFactory * ps);
    std::lock_guard lock(m_mutex);
    m_vtables = table;
    m_vtables_64 = is64;
    m_factory = factory;
    return true;
}

GuestAddr OlePictureManager::enum_vtable(Marshaler& m) const {
    return m_vtables + kVtEnum * (m.cpu_is_64bit() ? 8u : 4u);
}

i32 OlePictureManager::screen_dpi(Marshaler& m, bool vertical) {
    const u64 dc = call(m, "user32.dll", "GetDC", {0});
    i32 dpi = 96;
    if (dc != 0) {
        const auto v = static_cast<i32>(call(m, "gdi32.dll", "GetDeviceCaps", {dc, vertical ? kLogPixelsY : kLogPixelsX}));
        if (v > 0) dpi = v;
        (void)call(m, "user32.dll", "ReleaseDC", {0, dc});
    }
    return dpi;
}

// ---- objects ---------------------------------------------------------------

std::shared_ptr<OlePictureManager::Picture> OlePictureManager::new_picture(Marshaler& m) {
    if (!ensure_vtables(m)) return nullptr;
    const u32 ps = m.cpu_is_64bit() ? 8u : 4u;
    const GuestAddr base = alloc(m, (kSlotCount + 1) * ps);   // + the connection point
    if (base == 0) return nullptr;
    const u32 vt_of_slot[kSlotCount] = {kVtPicture, kVtDisp, kVtPersist, kVtCpc, kVtPicture};
    for (u32 s = 0; s < kSlotCount; ++s) (void)m.write_ptr(base + s * ps, m_vtables + vt_of_slot[s] * ps);
    const GuestAddr cp = base + kSlotCount * ps;
    (void)m.write_ptr(cp, m_vtables + kVtCp * ps);
    auto p = std::make_shared<Picture>();
    p->base = base;
    p->cp = cp;
    std::lock_guard lock(m_mutex);
    m_by_base[base] = p;
    m_by_cp[cp] = p;
    return p;
}

std::shared_ptr<OlePictureManager::Picture> OlePictureManager::picture_of(GuestAddr iface, u32* slot) {
    std::lock_guard lock(m_mutex);
    // Pointer sizes differ by bitness; a process is one bitness, so try both.
    for (u32 ps : {4u, 8u}) {
        for (u32 s = 0; s < kSlotCount; ++s) {
            if (iface < s * ps) continue;
            auto it = m_by_base.find(iface - s * ps);
            if (it != m_by_base.end() && (m_vtables_64 ? 8u : 4u) == ps) {
                if (slot) *slot = s;
                return it->second;
            }
        }
    }
    return nullptr;
}

std::shared_ptr<OlePictureManager::Picture> OlePictureManager::picture_of_cp(GuestAddr cp) {
    std::lock_guard lock(m_mutex);
    auto it = m_by_cp.find(cp);
    return it == m_by_cp.end() ? nullptr : it->second;
}

u32 OlePictureManager::query(Marshaler& m, const std::shared_ptr<Picture>& p, const Guid& iid, GuestAddr out) {
    if (out == 0) return com::E_POINTER;
    const u32 ps = m.cpu_is_64bit() ? 8u : 4u;
    i32 slot = -1;
    if (same(iid, kIID_IUnknown) || same(iid, kIidPicture)) slot = kSlotPicture;
    else if (same(iid, kIidPictureDisp) || same(iid, kIID_IDispatch)) slot = kSlotDisp;
    else if (same(iid, kIID_IPersistStream)) slot = kSlotPersist;
    else if (same(iid, kIidCpc)) slot = kSlotCpc;
    else if (same(iid, kIidPicture2)) slot = kSlotPicture2;
    if (slot < 0) {
        if (same(iid, kIID_IMarshal)) {
            static std::once_flag once;
            log_once(once, "oleaut32!StdPicture IMarshal (cross-apartment picture marshaling): E_NOINTERFACE");
        }
        (void)m.write_ptr(out, 0);
        return kENoInterface;
    }
    p->refs.fetch_add(1);
    (void)m.write_ptr(out, p->base + static_cast<u32>(slot) * ps);
    return kSOk;
}

u32 OlePictureManager::release(Marshaler& m, const std::shared_ptr<Picture>& p) {
    const u32 left = p->refs.fetch_sub(1) - 1;
    if (left == 0) destroy(m, *p);
    return left;
}

void OlePictureManager::destroy(Marshaler& m, Picture& p) {
    for (const auto& s : p.sinks) (void)vcall(m, s.sink, 2, {});
    p.sinks.clear();
    if (p.cur_dc != 0) (void)call(m, "gdi32.dll", "SelectObject", {p.cur_dc, p.stashed_object});
    // Windows destroys an owned icon only (cpi_icon_alive=0,
    // cpi_bitmap_owned_plain alive=1, owned_emf_alive=1).
    if (p.own && p.type == kPicIcon && p.handle != 0) (void)call(m, "user32.dll", "DestroyIcon", {p.handle});
    if (p.mask_bitmap) (void)call(m, "gdi32.dll", "DeleteObject", {p.mask_bitmap});
    if (p.masked_color) (void)call(m, "gdi32.dll", "DeleteObject", {p.masked_color});
    GuestAddr base = p.base;
    {
        std::lock_guard lock(m_mutex);
        m_by_base.erase(p.base);
        m_by_cp.erase(p.cp);
    }
    release_alloc(base);
}

/// Make the GDI objects for a decoded picture.
u32 OlePictureManager::adopt(Marshaler& m, Picture& p, const Decoded& d) {
    const bool is64 = m.cpu_is_64bit();
    p.type = d.type;
    p.attributes = d.attributes;
    p.himetric_x = d.himetric_x;
    p.himetric_y = d.himetric_y;
    p.own = true;
    switch (d.type) {
    case kPicNone:
        return kSOk;
    case kPicBitmap: {
        const Dib& dib = d.dib;
        const u32 compression = dib.info.size() >= 20 ? static_cast<u32>(dib.info[16] | (dib.info[17] << 8) |
                                                                          (dib.info[18] << 16) | (dib.info[19] << 24))
                                                      : 0;
        // A DIB section of the image's own depth; RLE data goes in through
        // SetDIBits against an uncompressed header.
        std::vector<u8> section_info = dib.info;
        if (compression == 1 || compression == 2) {
            for (int i = 16; i < 24; ++i) section_info[static_cast<usize>(i)] = 0;
        }
        const GuestAddr info = guest_bytes(m, section_info);
        const GuestAddr bits_out = alloc(m, 8);
        const u64 hbm = call(m, "gdi32.dll", "CreateDIBSection", {0, info, 0, bits_out, 0, 0});
        const GuestAddr bits = static_cast<GuestAddr>(m.read_ptr(bits_out).value_or(0));
        u32 hr = kSOk;
        if (hbm == 0 || bits == 0) {
            hr = kEOutOfMemory;
        } else if (compression == 1 || compression == 2) {
            const GuestAddr src_info = guest_bytes(m, dib.info);
            const GuestAddr src_bits = guest_bytes(m, dib.bits);
            const u64 dc = call(m, "gdi32.dll", "CreateCompatibleDC", {0});
            (void)call(m, "gdi32.dll", "SetDIBits",
                       {dc, hbm, 0, static_cast<u64>(dib.height < 0 ? -dib.height : dib.height), src_bits, src_info, 0});
            (void)call(m, "gdi32.dll", "DeleteDC", {dc});
            release_alloc(src_info);
            release_alloc(src_bits);
        } else {
            (void)m.memory().write_bytes(bits, reinterpret_cast<const Byte*>(dib.bits.data()), dib.bits.size());
        }
        release_alloc(info);
        release_alloc(bits_out);
        if (hr != kSOk) return hr;
        p.handle = hbm;
        p.himetric_x = himetric_from_pixels(dib.width, screen_dpi(m, false));
        p.himetric_y = himetric_from_pixels(dib.height < 0 ? -dib.height : dib.height, screen_dpi(m, true));
        if (!dib.transparent_mask.empty()) {
            // Render draws a transparent GIF as mask AND, colour OR: a 1 bpp
            // mask (1 = transparent) and the colours with those pixels black.
            const i32 w = dib.width, h = dib.height < 0 ? -dib.height : dib.height;
            std::vector<u8> mono(40 + 8, 0);
            auto wr = [&](usize at, u32 v, int n) { for (int i = 0; i < n; ++i) mono[at + i] = static_cast<u8>(v >> (8 * i)); };
            wr(0, 40, 4); wr(4, static_cast<u32>(w), 4); wr(8, static_cast<u32>(-h), 4); wr(12, 1, 2); wr(14, 1, 2);
            mono[40 + 4] = mono[40 + 5] = mono[40 + 6] = 0xFF;   // colour 1 = white
            const GuestAddr mi = guest_bytes(m, mono);
            const GuestAddr mb = alloc(m, 8);
            const u64 mask = call(m, "gdi32.dll", "CreateDIBSection", {0, mi, 0, mb, 0, 0});
            const GuestAddr mbits = static_cast<GuestAddr>(m.read_ptr(mb).value_or(0));
            if (mask && mbits) {
                (void)m.memory().write_bytes(mbits, reinterpret_cast<const Byte*>(dib.transparent_mask.data()),
                                             dib.transparent_mask.size());
            }
            release_alloc(mi);
            release_alloc(mb);
            // Colours: a 32 bpp top-down copy with transparent pixels zero.
            std::vector<u8> ci(40, 0);
            auto wc = [&](usize at, u32 v, int n) { for (int i = 0; i < n; ++i) ci[at + i] = static_cast<u8>(v >> (8 * i)); };
            wc(0, 40, 4); wc(4, static_cast<u32>(w), 4); wc(8, static_cast<u32>(-h), 4); wc(12, 1, 2); wc(14, 32, 2);
            const GuestAddr cig = guest_bytes(m, ci);
            const GuestAddr cb = alloc(m, 8);
            const u64 color = call(m, "gdi32.dll", "CreateDIBSection", {0, cig, 0, cb, 0, 0});
            const GuestAddr cbits = static_cast<GuestAddr>(m.read_ptr(cb).value_or(0));
            if (color && cbits) {
                const GuestAddr gi = guest_bytes(m, ci);
                const u64 dc = call(m, "gdi32.dll", "CreateCompatibleDC", {0});
                (void)call(m, "gdi32.dll", "GetDIBits", {dc, hbm, 0, static_cast<u64>(h), cbits, gi, 0});
                (void)call(m, "gdi32.dll", "DeleteDC", {dc});
                release_alloc(gi);
                const u32 mstride = ((static_cast<u32>(w) + 31u) / 32u) * 4u;
                for (i32 y = 0; y < h; ++y)
                    for (i32 x = 0; x < w; ++x)
                        if (dib.transparent_mask[mstride * static_cast<u32>(y) + static_cast<u32>(x / 8)] & (0x80 >> (x % 8)))
                            (void)m.write_u32(cbits + (static_cast<u32>(y) * static_cast<u32>(w) + static_cast<u32>(x)) * 4, 0);
            }
            release_alloc(cig);
            release_alloc(cb);
            p.mask_bitmap = mask;
            p.masked_color = color;
        }
        return kSOk;
    }
    case kPicIcon: {
        const GuestAddr res = guest_bytes(m, d.icon.resource);
        const u64 icon = call(m, "user32.dll", "CreateIconFromResourceEx",
                              {res, d.icon.resource.size(), d.icon.cursor ? 0u : 1u, 0x00030000u,
                               static_cast<u64>(d.icon.width), static_cast<u64>(d.icon.height), 0});
        release_alloc(res);
        if (icon == 0) return kCtlEInvalidPicture;
        p.handle = icon;
        return kSOk;
    }
    case kPicEnhMetafile: {
        const GuestAddr bits = guest_bytes(m, d.emf);
        const u64 h = call(m, "gdi32.dll", "SetEnhMetaFileBits", {d.emf.size(), bits});
        release_alloc(bits);
        if (h == 0) return kCtlEInvalidPicture;
        p.handle = h;
        return kSOk;
    }
    case kPicMetafile: {
        const GuestAddr bits = guest_bytes(m, d.wmf);
        const u64 h = call(m, "gdi32.dll", "SetMetaFileBitsEx", {d.wmf.size(), bits});
        release_alloc(bits);
        if (h == 0) return kCtlEInvalidPicture;
        p.handle = h;
        p.wmf_ext_x = d.wmf_ext_x;
        p.wmf_ext_y = d.wmf_ext_y;
        p.wmf_logical_x = d.wmf_ext_x;
        p.wmf_logical_y = d.wmf_ext_y;
        return kSOk;
    }
    default:
        (void)is64;
        return kEUnexpected;
    }
}

/// SaveAsFile's bytes: the kept source (fSaveMemCopy FALSE) or a fresh
/// encoding of the picture (TRUE).
u32 OlePictureManager::serialize(Marshaler& m, Picture& p, bool mem_copy, std::vector<u8>& out) {
    out.clear();
    // An empty picture has nothing to write either way (cpi_null_saveasfile_mem0).
    if (p.type == kPicNone || p.type == kPicUninitialized) return kSOk;
    if (!mem_copy) {
        if (!p.keep_original || p.original.empty()) return kEFail;
        out = p.original;
        return kSOk;
    }
    const bool is64 = m.cpu_is_64bit();
    switch (p.type) {
    case kPicNone:
    case kPicUninitialized:
        return kSOk;
    case kPicBitmap: {
        const GuestAddr bm = alloc(m, 32);
        (void)call(m, "gdi32.dll", "GetObjectW", {p.handle, is64 ? 32u : 24u, bm});
        const i32 w = static_cast<i32>(m.read_u32(bm + 4).value_or(0));
        const i32 h = static_cast<i32>(m.read_u32(bm + 8).value_or(0));
        const u16 src_bpp = m.read_u16(bm + 18).value_or(24);
        release_alloc(bm);
        if (w <= 0 || h <= 0) return kEFail;
        const u16 bpp = src_bpp > 8 ? 24 : (src_bpp == 1 || src_bpp == 4 || src_bpp == 8 ? src_bpp : 8);
        Dib dib;
        dib.width = w;
        dib.height = h;
        dib.bpp = bpp;
        const u32 colors = bpp <= 8 ? (1u << bpp) : 0;
        dib.info.assign(40 + colors * 4, 0);
        dib.info[0] = 40;
        for (int i = 0; i < 4; ++i) {
            dib.info[4 + i] = static_cast<u8>(static_cast<u32>(w) >> (8 * i));
            dib.info[8 + i] = static_cast<u8>(static_cast<u32>(h) >> (8 * i));
        }
        dib.info[12] = 1;
        dib.info[14] = static_cast<u8>(bpp);
        const u32 stride = ((static_cast<u32>(w) * bpp + 31u) / 32u) * 4u;
        const GuestAddr info = guest_bytes(m, dib.info);
        const GuestAddr bits = alloc(m, stride * static_cast<u32>(h));
        const u64 dc = call(m, "gdi32.dll", "CreateCompatibleDC", {0});
        // A bitmap selected into a DC cannot be read; use its DC.
        const u64 source_dc = p.cur_dc ? p.cur_dc : dc;
        const u64 lines = call(m, "gdi32.dll", "GetDIBits", {source_dc, p.handle, 0, static_cast<u64>(h), bits, info, 0});
        (void)call(m, "gdi32.dll", "DeleteDC", {dc});
        if (lines == 0) {
            release_alloc(info);
            release_alloc(bits);
            return kEFail;
        }
        dib.info.resize(40 + colors * 4);
        (void)m.memory().read_bytes(info, reinterpret_cast<Byte*>(dib.info.data()), dib.info.size());
        dib.bits.resize(stride * static_cast<u32>(h));
        (void)m.memory().read_bytes(bits, reinterpret_cast<Byte*>(dib.bits.data()), dib.bits.size());
        release_alloc(info);
        release_alloc(bits);
        out = encode_bmp_file(dib);
        return kSOk;
    }
    case kPicIcon: {
        const u32 ii_size = is64 ? 32u : 20u;
        const GuestAddr ii = alloc(m, ii_size);
        if (call(m, "user32.dll", "GetIconInfo", {p.handle, ii}) == 0) {
            release_alloc(ii);
            return kEFail;
        }
        const u64 mask = is64 ? m.read_u64(ii + 16).value_or(0) : m.read_u32(ii + 12).value_or(0);
        const u64 color = is64 ? m.read_u64(ii + 24).value_or(0) : m.read_u32(ii + 16).value_or(0);
        release_alloc(ii);
        const GuestAddr bm = alloc(m, 32);
        (void)call(m, "gdi32.dll", "GetObjectW", {color ? color : mask, is64 ? 32u : 24u, bm});
        const i32 w = static_cast<i32>(m.read_u32(bm + 4).value_or(0));
        i32 h = static_cast<i32>(m.read_u32(bm + 8).value_or(0));
        release_alloc(bm);
        if (!color) h /= 2;   // monochrome icon: AND then XOR in one bitmap
        std::vector<u32> pixels(static_cast<usize>(std::max(0, w * h)), 0);
        const u32 mstride = ((static_cast<u32>(w) + 31u) / 32u) * 4u;
        std::vector<u8> and_mask(mstride * static_cast<u32>(std::max(0, h)), 0);
        const u64 dc = call(m, "gdi32.dll", "CreateCompatibleDC", {0});
        auto read = [&](u64 hbm, u16 bpp, i32 rows, std::vector<u8>& dst) {
            std::vector<u8> hdr(40 + 8, 0);
            auto wr = [&](usize at, u32 v, int n) { for (int i = 0; i < n; ++i) hdr[at + i] = static_cast<u8>(v >> (8 * i)); };
            wr(0, 40, 4); wr(4, static_cast<u32>(w), 4); wr(8, static_cast<u32>(-rows), 4); wr(12, 1, 2); wr(14, bpp, 2);
            const GuestAddr gi = guest_bytes(m, hdr);
            const u32 stride = ((static_cast<u32>(w) * bpp + 31u) / 32u) * 4u;
            const GuestAddr gb = alloc(m, stride * static_cast<u32>(rows));
            (void)call(m, "gdi32.dll", "GetDIBits", {dc, hbm, 0, static_cast<u64>(rows), gb, gi, 0});
            dst.resize(stride * static_cast<u32>(rows));
            (void)m.memory().read_bytes(gb, reinterpret_cast<Byte*>(dst.data()), dst.size());
            release_alloc(gi);
            release_alloc(gb);
        };
        std::vector<u8> mask_rows, color_rows;
        read(mask, 1, color ? h : h * 2, mask_rows);
        std::copy_n(mask_rows.begin(), std::min(mask_rows.size(), and_mask.size()), and_mask.begin());
        if (color) {
            read(color, 32, h, color_rows);
            for (usize i = 0; i < pixels.size() && i * 4 + 3 < color_rows.size(); ++i)
                pixels[i] = static_cast<u32>(color_rows[i * 4]) | (static_cast<u32>(color_rows[i * 4 + 1]) << 8) |
                            (static_cast<u32>(color_rows[i * 4 + 2]) << 16);
        } else {
            // XOR half (rows h..2h) of the monochrome bitmap: 1 = white.
            for (i32 y = 0; y < h; ++y)
                for (i32 x = 0; x < w; ++x) {
                    const usize at = mstride * static_cast<usize>(h + y) + static_cast<usize>(x / 8);
                    if (at < mask_rows.size() && (mask_rows[at] & (0x80 >> (x % 8))))
                        pixels[static_cast<usize>(y) * static_cast<usize>(w) + static_cast<usize>(x)] = 0xFFFFFF;
                }
        }
        (void)call(m, "gdi32.dll", "DeleteDC", {dc});
        if (mask) (void)call(m, "gdi32.dll", "DeleteObject", {mask});
        if (color) (void)call(m, "gdi32.dll", "DeleteObject", {color});
        out = encode_vga_icon(w, h, pixels, and_mask);
        return kSOk;
    }
    case kPicEnhMetafile: {
        const u32 n = static_cast<u32>(call(m, "gdi32.dll", "GetEnhMetaFileBits", {p.handle, 0, 0}));
        if (n == 0) return kEFail;
        const GuestAddr b = alloc(m, n);
        (void)call(m, "gdi32.dll", "GetEnhMetaFileBits", {p.handle, n, b});
        out.resize(n);
        (void)m.memory().read_bytes(b, reinterpret_cast<Byte*>(out.data()), n);
        release_alloc(b);
        return kSOk;
    }
    case kPicMetafile: {
        const u32 n = static_cast<u32>(call(m, "gdi32.dll", "GetMetaFileBitsEx", {p.handle, 0, 0}));
        if (n == 0) return kEFail;
        const GuestAddr b = alloc(m, n);
        (void)call(m, "gdi32.dll", "GetMetaFileBitsEx", {p.handle, n, b});
        std::vector<u8> wmf(n);
        (void)m.memory().read_bytes(b, reinterpret_cast<Byte*>(wmf.data()), n);
        release_alloc(b);
        out = encode_placeable_wmf(p.wmf_ext_x, p.wmf_ext_y, wmf);
        return kSOk;
    }
    default:
        return kEUnexpected;
    }
}

u32 OlePictureManager::render(Marshaler& m, Picture& p, u64 hdc, i32 x, i32 y, i32 cx, i32 cy, i32 xs, i32 ys,
                              i32 cxs, i32 cys, GuestAddr bounds) {
    if (p.type == kPicNone || p.type == kPicUninitialized) return kCtlEInvalidPropertyValue;
    if (hdc == 0) return kEInvalidArg;
    if (cx == 0 || cy == 0 || cxs == 0 || cys == 0) return kCtlEInvalidPropertyValue;
    if (bounds != 0) {
        const u32 kind = static_cast<u32>(call(m, "gdi32.dll", "GetObjectType", {hdc}));
        if (kind == kObjMetaDc || kind == kObjEnhMetaDc) {
            static std::once_flag once;
            log_once(once, "oleaut32!IPicture::Render: prcWBounds into a metafile DC");
            return kENotImpl;
        }
    }
    const i32 hx = p.himetric_x ? p.himetric_x : 1, hy = p.himetric_y ? p.himetric_y : 1;
    switch (p.type) {
    case kPicBitmap: {
        const bool is64 = m.cpu_is_64bit();
        const GuestAddr bm = alloc(m, 32);
        (void)call(m, "gdi32.dll", "GetObjectW", {p.handle, is64 ? 32u : 24u, bm});
        const i32 w = static_cast<i32>(m.read_u32(bm + 4).value_or(0));
        const i32 h = static_cast<i32>(m.read_u32(bm + 8).value_or(0));
        release_alloc(bm);
        // HIMETRIC source rectangle (y up from the bottom) to pixels.
        const i32 sx = mul_div(xs, w, hx), sw = mul_div(cxs, w, hx);
        const i32 sy = mul_div(hy - ys, h, hy), sh = mul_div(-cys, h, hy);
        auto blit = [&](u64 hbm, u32 rop) {
            if (hbm == 0) return 0ull;
            u64 src = p.cur_dc;
            u64 own_dc = 0, old = 0;
            if (hbm != p.handle || src == 0) {
                own_dc = call(m, "gdi32.dll", "CreateCompatibleDC", {hdc});
                old = call(m, "gdi32.dll", "SelectObject", {own_dc, hbm});
                src = own_dc;
            }
            const u64 ok = call(m, "gdi32.dll", "StretchBlt",
                                {hdc, static_cast<u64>(static_cast<i64>(x)), static_cast<u64>(static_cast<i64>(y)),
                                 static_cast<u64>(static_cast<i64>(cx)), static_cast<u64>(static_cast<i64>(cy)), src,
                                 static_cast<u64>(static_cast<i64>(sx)), static_cast<u64>(static_cast<i64>(sy)),
                                 static_cast<u64>(static_cast<i64>(sw)), static_cast<u64>(static_cast<i64>(sh)), rop});
            if (own_dc) {
                (void)call(m, "gdi32.dll", "SelectObject", {own_dc, old});
                (void)call(m, "gdi32.dll", "DeleteDC", {own_dc});
            }
            return ok;
        };
        if (p.mask_bitmap && p.masked_color) {
            const u64 text = call(m, "gdi32.dll", "SetTextColor", {hdc, 0x000000});
            const u64 bk = call(m, "gdi32.dll", "SetBkColor", {hdc, 0xFFFFFF});
            (void)blit(p.mask_bitmap, kSrcAnd);
            (void)call(m, "gdi32.dll", "SetTextColor", {hdc, text});
            (void)call(m, "gdi32.dll", "SetBkColor", {hdc, bk});
            return blit(p.masked_color, kSrcPaint) ? kSOk : kEFail;
        }
        return blit(p.handle, kSrcCopy) ? kSOk : kEFail;
    }
    case kPicIcon:
        (void)call(m, "user32.dll", "DrawIconEx",
                   {hdc, static_cast<u64>(static_cast<i64>(x)), static_cast<u64>(static_cast<i64>(y)), p.handle,
                    static_cast<u64>(static_cast<i64>(cx)), static_cast<u64>(static_cast<i64>(cy)), 0, 0, kDiNormal});
        return kSOk;   // neg_cx=00000000: DrawIconEx's own result is not reported
    case kPicEnhMetafile:
    case kPicMetafile: {
        // The whole picture's destination rectangle, from the HIMETRIC
        // source rectangle the caller maps onto (x, y, cx, cy); clip to it.
        const i32 full_w = mul_div(cx, hx, cxs), full_h = mul_div(cy, hy, -cys);
        const i32 left = x - mul_div(xs, cx, cxs);
        const i32 top = y - mul_div(hy - ys, cy, -cys);
        const u64 saved = call(m, "gdi32.dll", "SaveDC", {hdc});
        (void)call(m, "gdi32.dll", "IntersectClipRect",
                   {hdc, static_cast<u64>(static_cast<i64>(std::min(x, x + cx))),
                    static_cast<u64>(static_cast<i64>(std::min(y, y + cy))),
                    static_cast<u64>(static_cast<i64>(std::max(x, x + cx))),
                    static_cast<u64>(static_cast<i64>(std::max(y, y + cy)))});
        u64 ok = 0;
        if (p.type == kPicEnhMetafile) {
            const GuestAddr rc = alloc(m, 16);
            (void)m.write_u32(rc, static_cast<u32>(left));
            (void)m.write_u32(rc + 4, static_cast<u32>(top));
            (void)m.write_u32(rc + 8, static_cast<u32>(left + full_w));
            (void)m.write_u32(rc + 12, static_cast<u32>(top + full_h));
            ok = call(m, "gdi32.dll", "PlayEnhMetaFile", {hdc, p.handle, rc});
            release_alloc(rc);
        } else {
            (void)call(m, "gdi32.dll", "SetMapMode", {hdc, kMmAnisotropic});
            (void)call(m, "gdi32.dll", "SetWindowOrgEx", {hdc, 0, 0, 0});
            (void)call(m, "gdi32.dll", "SetWindowExtEx",
                       {hdc, static_cast<u64>(static_cast<i64>(p.wmf_logical_x)),
                        static_cast<u64>(static_cast<i64>(p.wmf_logical_y)), 0});
            (void)call(m, "gdi32.dll", "SetViewportOrgEx",
                       {hdc, static_cast<u64>(static_cast<i64>(left)), static_cast<u64>(static_cast<i64>(top)), 0});
            (void)call(m, "gdi32.dll", "SetViewportExtEx",
                       {hdc, static_cast<u64>(static_cast<i64>(full_w)), static_cast<u64>(static_cast<i64>(full_h)), 0});
            ok = call(m, "gdi32.dll", "PlayMetaFile", {hdc, p.handle});
        }
        (void)call(m, "gdi32.dll", "RestoreDC", {hdc, saved});
        return ok ? kSOk : kEFail;
    }
    default:
        return kEUnexpected;
    }
}

void OlePictureManager::notify_changed(Marshaler& m, Picture& p) {
    const std::vector<Sink> sinks = p.sinks;
    for (const auto& s : sinks) (void)vcall(m, s.sink, 3, {0xFFFFFFFFu});   // OnChanged(DISPID_UNKNOWN)
}

// ---- streams ---------------------------------------------------------------

/// Read @p limit bytes (0: everything left) from a guest IStream.
u32 OlePictureManager::read_stream(Marshaler& m, GuestAddr stream, u32 limit, std::vector<u8>& out, u64& start) {
    out.clear();
    const bool is64 = m.cpu_is_64bit();
    const GuestAddr pos = alloc(m, 8);
    // IStream::Seek(this, LARGE_INTEGER, origin, ULARGE_INTEGER*): the
    // 64-bit move is two stack slots on x86.
    const u32 shr = is64 ? static_cast<u32>(vcall(m, stream, 5, {0, 1, pos}))
                         : static_cast<u32>(vcall(m, stream, 5, {0, 0, 1, pos}));
    start = shr == 0 ? m.read_u64(pos).value_or(0) : 0;
    u64 total = 0;
    if (limit == 0) {
        const u32 st_size = is64 ? 80u : 72u;
        const GuestAddr st = alloc(m, st_size);
        if (static_cast<u32>(vcall(m, stream, 12, {st, 1})) == 0) {   // Stat(STATFLAG_NONAME)
            const u64 size = m.read_u64(st + (is64 ? 16u : 8u)).value_or(0);
            total = size > start ? size - start : 0;
        }
        release_alloc(st);
    } else {
        total = limit;
    }
    const u32 chunk = 65536;
    const GuestAddr buf = alloc(m, chunk);
    const GuestAddr got = pos;
    u32 hr = kSOk;
    while (limit == 0 ? true : out.size() < total) {
        u32 want = chunk;
        if (total != 0 || limit != 0) {
            const u64 left = total - out.size();
            if (left == 0) break;
            want = static_cast<u32>(std::min<u64>(left, chunk));
        }
        (void)m.write_u32(got, 0);
        const u32 r = static_cast<u32>(vcall(m, stream, 3, {buf, want, got}));
        const u32 n = m.read_u32(got).value_or(0);
        if (n > 0) {
            const usize at = out.size();
            out.resize(at + n);
            (void)m.memory().read_bytes(buf, reinterpret_cast<Byte*>(out.data() + at), n);
        }
        if (static_cast<i32>(r) < 0) { hr = r; break; }
        if (n == 0 || n < want) break;
        if (limit == 0 && total != 0 && out.size() >= total) break;
    }
    release_alloc(buf);
    release_alloc(pos);
    return hr;
}

u32 OlePictureManager::seek_stream(Marshaler& m, GuestAddr stream, u64 position) {
    return m.cpu_is_64bit()
        ? static_cast<u32>(vcall(m, stream, 5, {position, 0, 0}))
        : static_cast<u32>(vcall(m, stream, 5, {position & 0xFFFFFFFFu, position >> 32, 0, 0}));
}

u32 OlePictureManager::write_stream(Marshaler& m, GuestAddr stream, const std::vector<u8>& bytes) {
    if (bytes.empty()) return kSOk;
    const GuestAddr b = guest_bytes(m, bytes);
    const GuestAddr written = alloc(m, 4);
    const u32 hr = static_cast<u32>(vcall(m, stream, 4, {b, bytes.size(), written}));
    release_alloc(b);
    release_alloc(written);
    return hr;
}

u32 OlePictureManager::load_bytes(Marshaler& m, std::vector<u8> bytes, i32 cx, i32 cy, u32 flags, bool keep,
                                  std::shared_ptr<Picture>& out, usize& consumed) {
    LoadRequest req;
    req.icon_cx = cx;
    req.icon_cy = cy;
    req.flags = flags;
    req.system_icon_size = static_cast<i32>(call(m, "user32.dll", "GetSystemMetrics", {11}));   // SM_CXICON
    if (req.system_icon_size <= 0) req.system_icon_size = 32;
    req.logical_dpi = screen_dpi(m, false);
    Decoded d;
    const u32 hr = decode(bytes, req, d, consumed);
    if (hr != kSOk) return hr;
    auto p = new_picture(m);
    if (!p) return kEOutOfMemory;
    if (const u32 e = adopt(m, *p, d); e != kSOk) {
        p->type = kPicNone;
        (void)release(m, p);
        return e;
    }
    if (keep) {
        p->keep_original = true;
        p->original.assign(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(std::min(consumed, bytes.size())));
    }
    out = std::move(p);
    return kSOk;
}

} // namespace vitreo::winapi::oleaut32
