// SPDX-License-Identifier: LGPL-2.1-only

/// @file ole_picture_methods.cpp
/// @brief The StdPicture COM methods, the oleaut32 picture functions and
///        their exports. Contract: ole_picture.hpp.

#include "winapi/com/oleaut32/ole_picture.hpp"
#include "vitreo/case_fold.hpp"
#include "vitreo/com_iids.hpp"

#include "capsule/vfs/vfs.hpp"
#include "winapi/com/ole32/com_core.hpp"
#include "winapi/com/oleaut32/ole_picture_codec.hpp"
#include "winapi/com/oleaut32/oleaut32.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/guest_text.hpp"
#include "platform/macos/http_client.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cwctype>

namespace vitreo::winapi::inline oleaut32 {

namespace {

using namespace olepic;

constexpr Guid kIidPicture{0x7bf80980, 0xbf32, 0x101a, {0x8b, 0xbb, 0x00, 0xaa, 0x00, 0x30, 0x0c, 0xab}};
constexpr Guid kIidPictureDisp{0x7bf80981, 0xbf32, 0x101a, {0x8b, 0xbb, 0x00, 0xaa, 0x00, 0x30, 0x0c, 0xab}};
constexpr Guid kIidCp{0xb196b286, 0xbab4, 0x101a, {0xb6, 0x9c, 0x00, 0xaa, 0x00, 0x34, 0x1d, 0x07}};
constexpr Guid kIidEnumConnections{0xb196b287, 0xbab4, 0x101a, {0xb6, 0x9c, 0x00, 0xaa, 0x00, 0x34, 0x1d, 0x07}};
constexpr Guid kIidPropertyNotifySink{0x9bfbbc02, 0xeff1, 0x101a, {0x84, 0xed, 0x00, 0xaa, 0x00, 0x34, 0x1d, 0x07}};
constexpr Guid kClsidStdPicture{0x0be35204, 0x8f91, 0x11ce, {0x9d, 0xe3, 0x00, 0xaa, 0x00, 0x4b, 0xb8, 0x51}};
constexpr Guid kIidNull{0, 0, 0, {0, 0, 0, 0, 0, 0, 0, 0}};

bool same(const Guid& a, const Guid& b) { return std::memcmp(&a, &b, sizeof a) == 0; }

constexpr u32 kDispEMemberNotFound = 0x80020003u, kDispEUnknownName = 0x80020006u,
              kDispEParamNotOptional = 0x8002000Fu, kDispEBadParamCount = 0x8002000Eu,
              kDispEException = 0x80020009u, kDispETypeMismatch = 0x80020005u, kDispEBadIndex = 0x8002000Bu,
              kTypeECantLoadLibrary = 0x80029C4Au, kConnectENoConnection = 0x80040200u,
              kConnectECannotConnect = 0x80040202u, kClassENoAggregation = 0x80040110u,
              kClassEClassNotAvailable = 0x80040111u, kSFalse = 1u;
constexpr u32 kInetEResourceNotFound = 0x800C0005u, kInetEObjectNotFound = 0x800C0006u,
              kInetEDownloadFailure = 0x800C0008u, kInetEUnknownProtocol = 0x800C000Du;
constexpr u16 kVtI2 = 2, kVtI4 = 3, kVtI8 = 20, kVtBstr = 8, kVtInt = 22, kVtUi4 = 19, kVtUint = 23, kVtUi2 = 18;
constexpr u16 kDispatchMethod = 1, kDispatchPropertyGet = 2, kDispatchPropertyPut = 4,
              kDispatchPropertyPutRef = 8;

constexpr u32 kSlotPicture = 0, kSlotDisp = 1, kSlotPersist = 2, kSlotCpc = 3, kSlotPicture2 = 4;

std::string lower_ascii(const std::u16string& s) {
    std::string out;
    for (char16_t c : s) out.push_back(static_cast<char>(c < 0x80 ? ascii_lower(c) : u'?'));
    return out;
}

constexpr guest_text::U16zLimits kPathText{32768, guest_text::OnFault::Truncate, guest_text::OnCap::Truncate};

std::string utf8(const std::u16string& s) {
    std::string out;
    for (usize i = 0; i < s.size(); ++i) {
        u32 c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.size()) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        }
        if (c < 0x80) out.push_back(static_cast<char>(c));
        else if (c < 0x800) { out.push_back(static_cast<char>(0xC0 | (c >> 6))); out.push_back(static_cast<char>(0x80 | (c & 63))); }
        else if (c < 0x10000) { out.push_back(static_cast<char>(0xE0 | (c >> 12))); out.push_back(static_cast<char>(0x80 | ((c >> 6) & 63))); out.push_back(static_cast<char>(0x80 | (c & 63))); }
        else { out.push_back(static_cast<char>(0xF0 | (c >> 18))); out.push_back(static_cast<char>(0x80 | ((c >> 12) & 63))); out.push_back(static_cast<char>(0x80 | ((c >> 6) & 63))); out.push_back(static_cast<char>(0x80 | (c & 63))); }
    }
    return out;
}

/// Names IDispatch resolves, and Render's parameter names.
constexpr std::array<std::pair<const char*, i32>, 6> kMembers = {
    {{"handle", 0}, {"hpal", 2}, {"type", 3}, {"width", 4}, {"height", 5}, {"render", 6}}};
constexpr std::array<const char*, 10> kRenderParams = {"hdc", "x", "y", "cx", "cy",
                                                       "xsrc", "ysrc", "cxsrc", "cysrc", "prcwbounds"};

} // namespace

// ---- OleAut32Manager hook ---------------------------------------------------

OlePictureManager& OleAut32Manager::pictures() {
    std::call_once(m_pictures_once, [this] { m_pictures = std::make_shared<OlePictureManager>(*this); });
    return *m_pictures;
}

// ---- IUnknown / IPicture / IPicture2 / IDispatch / IPersistStream / ICPC ----

u32 OlePictureManager::method(Marshaler& m, const std::string& name) {
    const GuestAddr self = m.arg_ptr(0);
    u32 slot = 0;
    auto p = picture_of(self, &slot);
    if (!p) return com::E_POINTER;
    const bool is64 = m.cpu_is_64bit();
    const u32 ps = is64 ? 8u : 4u;
    const bool wide_handles = slot == kSlotPicture2;   // IPicture2: HHANDLE (UINT_PTR)
    auto write_handle = [&](GuestAddr at, u64 v) {
        return wide_handles ? m.write_ptr(at, v).is_ok() : m.write_u32(at, static_cast<u32>(v)).is_ok();
    };

    if (name == "QueryInterface") {
        auto iid = m.read_struct<Guid>(m.arg_ptr(1));
        if (iid.is_err()) return com::E_INVALIDARG;
        return query(m, p, iid.value(), m.arg_ptr(2));
    }
    if (name == "AddRef") return p->refs.fetch_add(1) + 1;
    if (name == "Release") return release(m, p);

    // IPicture / IPicture2.
    if (name == "get_Handle") {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return com::E_POINTER;
        (void)write_handle(out, p->handle);
        return kSOk;
    }
    if (name == "get_hPal") {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return com::E_POINTER;
        if (p->type != kPicBitmap) return kEFail;
        (void)write_handle(out, p->hpal);
        return kSOk;
    }
    if (name == "get_Type") {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return com::E_POINTER;
        (void)m.write_u16(out, static_cast<u16>(p->type));
        return kSOk;
    }
    if (name == "get_Width" || name == "get_Height") {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return com::E_POINTER;
        (void)m.write_u32(out, static_cast<u32>(name == "get_Width" ? p->himetric_x : p->himetric_y));
        return kSOk;
    }
    if (name == "Render") {
        return render(m, *p, m.arg(1), static_cast<i32>(m.arg32(2)), static_cast<i32>(m.arg32(3)),
                      static_cast<i32>(m.arg32(4)), static_cast<i32>(m.arg32(5)), static_cast<i32>(m.arg32(6)),
                      static_cast<i32>(m.arg32(7)), static_cast<i32>(m.arg32(8)), static_cast<i32>(m.arg32(9)),
                      m.arg_ptr(10));
    }
    if (name == "set_hPal") {
        if (p->type != kPicBitmap) return kEFail;
        p->hpal = wide_handles ? m.arg(1) : m.arg32(1);
        return kSOk;
    }
    if (name == "get_CurDC") {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return com::E_POINTER;
        if (p->type != kPicBitmap) {
            (void)m.write_ptr(out, 0);   // cpi_icon_curdc hr=80004005 dc=0
            return kEFail;
        }
        (void)m.write_ptr(out, p->cur_dc);
        return kSOk;
    }
    if (name == "SelectPicture") {
        if (p->type != kPicBitmap) return kEFail;
        const u64 dc_in = m.arg(1);
        const GuestAddr dc_out = m.arg_ptr(2), bmp_out = m.arg_ptr(3);
        const u64 previous_dc = p->cur_dc;
        if (p->cur_dc != 0) (void)call(m, "gdi32.dll", "SelectObject", {p->cur_dc, p->stashed_object});
        u64 replaced = 0;
        if (dc_in != 0) {
            replaced = call(m, "gdi32.dll", "SelectObject", {dc_in, p->handle});
            p->cur_dc = dc_in;
            p->stashed_object = replaced;
        } else {
            p->cur_dc = 0;
            p->stashed_object = 0;
        }
        if (dc_out) (void)m.write_ptr(dc_out, previous_dc);
        if (bmp_out) (void)write_handle(bmp_out, replaced);
        return kSOk;
    }
    if (name == "get_KeepOriginalFormat") {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return com::E_POINTER;
        (void)m.write_u32(out, p->keep_original ? 1u : 0u);
        return kSOk;
    }
    if (name == "put_KeepOriginalFormat") {
        if (p->original.empty()) return kEFail;   // cpi_bitmap_keep_put
        p->keep_original = m.arg32(1) != 0;
        return kSOk;
    }
    if (name == "PictureChanged") {
        notify_changed(m, *p);
        return kSOk;
    }
    if (name == "SaveAsFile") {
        const GuestAddr stream = m.arg_ptr(1);
        const bool mem_copy = m.arg32(2) != 0;
        const GuestAddr cb = m.arg_ptr(3);
        if (stream == 0) return com::E_POINTER;
        std::vector<u8> bytes;
        if (const u32 hr = serialize(m, *p, mem_copy, bytes); hr != kSOk) return hr;
        if (bytes.empty()) return kSOk;   // an empty picture writes nothing, *pcbSize untouched
        if (const u32 hr = write_stream(m, stream, bytes); hr != kSOk) return hr;
        if (cb) (void)m.write_u32(cb, static_cast<u32>(bytes.size()));
        return kSOk;
    }
    if (name == "get_Attributes") {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return com::E_POINTER;
        (void)m.write_u32(out, p->attributes);
        return kSOk;
    }

    // IDispatch.
    if (name == "GetTypeInfoCount") {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return com::E_POINTER;
        (void)m.write_u32(out, 1);
        return kSOk;
    }
    if (name == "GetTypeInfo") {
        const GuestAddr out = m.arg_ptr(3);
        if (out == 0) return com::E_POINTER;
        (void)m.write_ptr(out, 0);
        if (m.arg32(1) != 0) return kDispEBadIndex;
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED oleaut32!IPictureDisp::GetTypeInfo: no stdole2.tlb "
                                 "Picture type information\n");
        });
        return kTypeECantLoadLibrary;
    }
    if (name == "GetIDsOfNames") return dispatch_ids(m);
    if (name == "Invoke") return dispatch_invoke(m, p);

    // IPersistStream.
    if (name == "GetClassID") {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return com::E_POINTER;
        (void)m.memory().write_bytes(out, reinterpret_cast<const Byte*>(&kClsidStdPicture), sizeof kClsidStdPicture);
        return kSOk;
    }
    if (name == "IsDirty") return kSOk;
    if (name == "Load") {
        const GuestAddr stream = m.arg_ptr(1);
        if (stream == 0) return com::E_POINTER;
        std::vector<u8> head;
        u64 start = 0;
        if (const u32 hr = read_stream(m, stream, 8, head, start); hr != kSOk) return hr;
        std::vector<u8> rest;
        u64 ignored = 0;
        if (head.size() == 8 && head[0] == 'l' && head[1] == 't' && head[2] == 0 && head[3] == 0) {
            const u32 len = static_cast<u32>(head[4] | (head[5] << 8) | (head[6] << 16) | (head[7] << 24));
            if (len) (void)read_stream(m, stream, len, rest, ignored);
        } else {
            (void)read_stream(m, stream, 0, rest, ignored);
        }
        head.insert(head.end(), rest.begin(), rest.end());
        std::shared_ptr<Picture> loaded;
        usize consumed = 0;
        const u32 hr = load_bytes(m, head, 0, 0, kLpDefault, false, loaded, consumed);
        (void)seek_stream(m, stream, start + (hr == kCtlEInvalidPicture ? 0 : consumed));
        if (hr != kSOk) return hr;
        // Move the loaded content into this object.
        if (p->own && p->type == kPicIcon && p->handle) (void)call(m, "user32.dll", "DestroyIcon", {p->handle});
        p->type = loaded->type;
        p->handle = loaded->handle;
        p->hpal = 0;
        p->own = true;
        p->himetric_x = loaded->himetric_x;
        p->himetric_y = loaded->himetric_y;
        p->attributes = loaded->attributes;
        p->wmf_ext_x = loaded->wmf_ext_x;
        p->wmf_ext_y = loaded->wmf_ext_y;
        p->wmf_logical_x = loaded->wmf_logical_x;
        p->wmf_logical_y = loaded->wmf_logical_y;
        p->mask_bitmap = loaded->mask_bitmap;
        p->masked_color = loaded->masked_color;
        loaded->own = false;
        loaded->mask_bitmap = loaded->masked_color = 0;
        loaded->type = kPicNone;
        (void)release(m, loaded);
        return kSOk;
    }
    if (name == "Save" || name == "GetSizeMax") {
        std::vector<u8> bytes;
        const bool original = p->keep_original && !p->original.empty();
        if (const u32 hr = serialize(m, *p, !original, bytes); hr != kSOk) return hr;
        if (name == "GetSizeMax") {
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return com::E_POINTER;
            (void)m.write_u64(out, 8 + bytes.size());
            return kSOk;
        }
        const GuestAddr stream = m.arg_ptr(1);
        if (stream == 0) return com::E_POINTER;
        return write_stream(m, stream, frame_persisted(bytes));
    }

    // IConnectionPointContainer.
    if (name == "EnumConnectionPoints") return kENotImpl;   // cp_enum 80004001
    if (name == "FindConnectionPoint") {
        auto iid = m.read_struct<Guid>(m.arg_ptr(1));
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return com::E_POINTER;
        if (iid.is_err() || !same(iid.value(), kIidPropertyNotifySink)) {
            (void)m.write_ptr(out, 0);
            return kConnectENoConnection;
        }
        p->refs.fetch_add(1);
        (void)m.write_ptr(out, p->cp);
        return kSOk;
    }
    (void)ps;
    return kENotImpl;
}

// ---- IDispatch ---------------------------------------------------------------

u32 OlePictureManager::dispatch_ids(Marshaler& m) {
    const GuestAddr names = m.arg_ptr(2);
    const u32 count = m.arg32(3);
    const GuestAddr ids = m.arg_ptr(5);
    if (names == 0 || ids == 0) return com::E_POINTER;
    const u32 ps = m.cpu_is_64bit() ? 8u : 4u;
    u32 hr = kSOk;
    i32 member = -1;
    for (u32 i = 0; i < count; ++i) {
        const std::string n = lower_ascii(guest_text::read_u16z(m.memory(), static_cast<GuestAddr>(m.read_ptr(names + i * ps).value_or(0)), kPathText).value_or(u""));
        i32 id = -1;
        if (i == 0) {
            for (const auto& [mn, mid] : kMembers)
                if (n == mn) id = mid;
            member = id;
        } else if (member == 6) {
            for (usize k = 0; k < kRenderParams.size(); ++k)
                if (n == kRenderParams[k]) id = static_cast<i32>(k);
        }
        if (id < 0) hr = kDispEUnknownName;
        (void)m.write_u32(ids + i * 4, static_cast<u32>(id));
    }
    return hr;
}

u32 OlePictureManager::dispatch_invoke(Marshaler& m, const std::shared_ptr<Picture>& p) {
    const bool is64 = m.cpu_is_64bit();
    const i32 dispid = static_cast<i32>(m.arg32(1));
    auto riid = m.read_struct<Guid>(m.arg_ptr(2));
    const u16 flags = static_cast<u16>(m.arg32(4));
    const GuestAddr params = m.arg_ptr(5);
    const GuestAddr result = m.arg_ptr(6);
    const GuestAddr excep = m.arg_ptr(7);
    const GuestAddr arg_err = m.arg_ptr(8);
    if (riid.is_ok() && !same(riid.value(), kIidNull)) return kDispEUnknownName;   // disp_get_badiid
    const u32 var_size = is64 ? 24u : 16u;
    const GuestAddr rgvarg = params ? static_cast<GuestAddr>(m.read_ptr(params).value_or(0)) : 0;
    const u32 cargs = params ? m.read_u32(params + (is64 ? 16u : 8u)).value_or(0) : 0;
    auto put_var = [&](u16 vt, u64 value) {
        if (result == 0) return;
        std::vector<u8> zero(var_size, 0);
        (void)m.memory().write_bytes(result, reinterpret_cast<const Byte*>(zero.data()), zero.size());
        (void)m.write_u16(result, vt);
        if (vt == kVtI8) (void)m.write_u64(result + 8, value);
        else if (vt == kVtI2) (void)m.write_u16(result + 8, static_cast<u16>(value));
        else (void)m.write_u32(result + 8, static_cast<u32>(value));
    };
    auto arg_i32 = [&](u32 index, i64& out) -> bool {   // rgvarg is reversed
        const GuestAddr v = rgvarg + (cargs - 1 - index) * var_size;
        const u16 vt = m.read_u16(v).value_or(0);
        switch (vt) {
        case kVtI2: out = static_cast<i16>(m.read_u16(v + 8).value_or(0)); return true;
        case kVtUi2: out = m.read_u16(v + 8).value_or(0); return true;
        case kVtI4: case kVtInt: out = static_cast<i32>(m.read_u32(v + 8).value_or(0)); return true;
        case kVtUi4: case kVtUint: out = m.read_u32(v + 8).value_or(0); return true;
        case kVtI8: out = static_cast<i64>(m.read_u64(v + 8).value_or(0)); return true;
        default: return false;
        }
    };
    if (flags & kDispatchPropertyGet) {
        if (dispid == 0 || dispid == 2 || dispid == 3 || dispid == 4 || dispid == 5 || dispid == 7) {
            if (result == 0) return kDispEParamNotOptional;   // disp_get_nullresult
            switch (dispid) {
            case 0: put_var(kVtI4, p->handle); return kSOk;
            case 2:
                put_var(kVtI4, 0);
                if (p->type != kPicBitmap) return kEFail;   // disp_get_2 hr=80004005 vt=3
                put_var(kVtI4, p->hpal);
                return kSOk;
            case 3: put_var(kVtI2, static_cast<u16>(p->type)); return kSOk;
            case 4: put_var(kVtI4, static_cast<u32>(p->himetric_x)); return kSOk;
            case 5: put_var(kVtI4, static_cast<u32>(p->himetric_y)); return kSOk;
            case 7:   // the handle as a sign-extended 64-bit value (get_7_i8_is_handle)
                put_var(kVtI8, static_cast<u64>(static_cast<i64>(static_cast<i32>(static_cast<u32>(p->handle)))));
                return kSOk;
            default: break;
            }
        }
        if (!(flags & kDispatchMethod) || dispid != 6) return kDispEMemberNotFound;
    }
    if (flags & (kDispatchPropertyPut | kDispatchPropertyPutRef)) {
        if (dispid != 2) return kDispEMemberNotFound;   // disp_put_width, disp_put_handle
        if (cargs < 1) return kDispEBadParamCount;
        i64 v = 0;
        if (!arg_i32(0, v)) {
            if (arg_err) (void)m.write_u32(arg_err, 0);
            return kDispETypeMismatch;
        }
        if (p->type != kPicBitmap) return kEFail;   // disp_put_hpal on an icon
        p->hpal = static_cast<u64>(v) & 0xFFFFFFFFu;
        return kSOk;
    }
    if (flags & kDispatchMethod) {
        if (dispid != 6) return kDispEMemberNotFound;
        if (cargs != 10) return kDispEBadParamCount;   // disp_render_noargs
        std::array<i64, 10> a{};
        for (u32 i = 0; i < 10; ++i) {
            if (!arg_i32(i, a[i])) {
                if (arg_err) (void)m.write_u32(arg_err, cargs - 1 - i);
                return kDispETypeMismatch;
            }
        }
        const u32 hr = render(m, *p, static_cast<u64>(a[0]) & (is64 ? ~0ull : 0xFFFFFFFFull),
                              static_cast<i32>(a[1]), static_cast<i32>(a[2]), static_cast<i32>(a[3]),
                              static_cast<i32>(a[4]), static_cast<i32>(a[5]), static_cast<i32>(a[6]),
                              static_cast<i32>(a[7]), static_cast<i32>(a[8]), static_cast<GuestAddr>(a[9]));
        if (hr == kSOk) return kSOk;
        if (excep) {
            const u32 size = is64 ? 64u : 32u;
            std::vector<u8> zero(size, 0);
            (void)m.memory().write_bytes(excep, reinterpret_cast<const Byte*>(zero.data()), zero.size());
            (void)m.write_u32(excep + (is64 ? 56u : 28u), hr);   // EXCEPINFO.scode
        }
        return kDispEException;   // disp_render_method
    }
    return kDispEMemberNotFound;
}

// ---- IConnectionPoint ----------------------------------------------------------

u32 OlePictureManager::cp_method(Marshaler& m, const std::string& name) {
    const GuestAddr self = m.arg_ptr(0);
    auto p = picture_of_cp(self);
    if (!p) return com::E_POINTER;
    const u32 ps = m.cpu_is_64bit() ? 8u : 4u;
    if (name == "QueryInterface") {
        auto iid = m.read_struct<Guid>(m.arg_ptr(1));
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return com::E_POINTER;
        if (iid.is_ok() && (same(iid.value(), kIID_IUnknown) || same(iid.value(), kIidCp))) {
            p->refs.fetch_add(1);
            (void)m.write_ptr(out, self);
            return kSOk;
        }
        (void)m.write_ptr(out, 0);
        return kENoInterface;
    }
    if (name == "AddRef") return p->refs.fetch_add(1) + 1;
    if (name == "Release") return release(m, p);
    if (name == "GetConnectionInterface") {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return com::E_POINTER;
        (void)m.memory().write_bytes(out, reinterpret_cast<const Byte*>(&kIidPropertyNotifySink),
                                     sizeof kIidPropertyNotifySink);
        return kSOk;
    }
    if (name == "GetConnectionPointContainer") {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return com::E_POINTER;
        p->refs.fetch_add(1);
        (void)m.write_ptr(out, p->base + kSlotCpc * ps);
        return kSOk;
    }
    if (name == "Advise") {
        const GuestAddr unk = m.arg_ptr(1), cookie = m.arg_ptr(2);
        if (unk == 0 || cookie == 0) return com::E_POINTER;
        const GuestAddr iid = alloc(m, 16 + 8);
        (void)m.memory().write_bytes(iid, reinterpret_cast<const Byte*>(&kIidPropertyNotifySink), 16);
        const u32 hr = static_cast<u32>(vcall(m, unk, 0, {iid, iid + 16}));
        const GuestAddr sink = static_cast<GuestAddr>(m.read_ptr(iid + 16).value_or(0));
        release_alloc(iid);
        if (hr != kSOk || sink == 0) {
            (void)m.write_u32(cookie, 0);
            return kConnectECannotConnect;
        }
        const u32 c = p->next_cookie++;
        p->sinks.push_back({c, sink});
        (void)m.write_u32(cookie, c);
        return kSOk;
    }
    if (name == "Unadvise") {
        const u32 c = m.arg32(1);
        auto it = std::find_if(p->sinks.begin(), p->sinks.end(), [c](const Sink& s) { return s.cookie == c; });
        if (it == p->sinks.end()) return kEInvalidArg;   // cp_unadvise again=80070057
        const GuestAddr sink = it->sink;
        p->sinks.erase(it);
        (void)vcall(m, sink, 2, {});
        return kSOk;
    }
    if (name == "EnumConnections") {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return com::E_POINTER;
        const GuestAddr obj = alloc(m, ps);
        if (obj == 0) return kEOutOfMemory;
        (void)m.write_ptr(obj, enum_vtable(m));
        auto e = std::make_shared<Enumerator>();
        e->items = p->sinks;
        for (const auto& s : e->items) (void)vcall(m, s.sink, 1, {});
        {
            std::lock_guard lock(m_mutex);
            m_enums[obj] = e;
        }
        (void)m.write_ptr(out, obj);
        return kSOk;
    }
    return kENotImpl;
}

u32 OlePictureManager::enum_method(Marshaler& m, const std::string& name) {
    const GuestAddr self = m.arg_ptr(0);
    std::shared_ptr<Enumerator> e;
    {
        std::lock_guard lock(m_mutex);
        auto it = m_enums.find(self);
        if (it != m_enums.end()) e = it->second;
    }
    if (!e) return com::E_POINTER;
    const bool is64 = m.cpu_is_64bit();
    const u32 ps = is64 ? 8u : 4u;
    if (name == "QueryInterface") {
        auto iid = m.read_struct<Guid>(m.arg_ptr(1));
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return com::E_POINTER;
        if (iid.is_ok() && (same(iid.value(), kIID_IUnknown) || same(iid.value(), kIidEnumConnections))) {
            e->refs.fetch_add(1);
            (void)m.write_ptr(out, self);
            return kSOk;
        }
        (void)m.write_ptr(out, 0);
        return kENoInterface;
    }
    if (name == "AddRef") return e->refs.fetch_add(1) + 1;
    if (name == "Release") {
        const u32 left = e->refs.fetch_sub(1) - 1;
        if (left == 0) {
            for (const auto& s : e->items) (void)vcall(m, s.sink, 2, {});
            {
                std::lock_guard lock(m_mutex);
                m_enums.erase(self);
            }
            release_alloc(self);
        }
        return left;
    }
    if (name == "Next") {
        const u32 want = m.arg32(1);
        const GuestAddr out = m.arg_ptr(2), fetched = m.arg_ptr(3);
        if (out == 0 || (fetched == 0 && want != 1)) return com::E_POINTER;
        const u32 stride = is64 ? 16u : 8u;
        u32 n = 0;
        while (n < want && e->position < e->items.size()) {
            const Sink& s = e->items[e->position++];
            (void)vcall(m, s.sink, 1, {});
            (void)m.write_ptr(out + n * stride, s.sink);
            (void)m.write_u32(out + n * stride + ps, s.cookie);
            ++n;
        }
        if (fetched) (void)m.write_u32(fetched, n);
        return n == want ? kSOk : kSFalse;
    }
    if (name == "Skip") {
        const u32 n = m.arg32(1);
        const usize left = e->items.size() - e->position;
        e->position += std::min<usize>(n, left);
        return n <= left ? kSOk : kSFalse;
    }
    if (name == "Reset") {
        e->position = 0;
        return kSOk;
    }
    if (name == "Clone") {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return com::E_POINTER;
        const GuestAddr obj = alloc(m, ps);
        if (obj == 0) return kEOutOfMemory;
        (void)m.write_ptr(obj, static_cast<GuestAddr>(m.read_ptr(self).value_or(0)));
        auto c = std::make_shared<Enumerator>();
        c->items = e->items;
        c->position = e->position;
        for (const auto& s : c->items) (void)vcall(m, s.sink, 1, {});
        {
            std::lock_guard lock(m_mutex);
            m_enums[obj] = c;
        }
        (void)m.write_ptr(out, obj);
        return kSOk;
    }
    return kENotImpl;
}

// ---- class factory ---------------------------------------------------------------

u32 OlePictureManager::factory_method(Marshaler& m, const std::string& name) {
    if (name == "QueryInterface") {
        auto iid = m.read_struct<Guid>(m.arg_ptr(1));
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) return com::E_POINTER;
        if (iid.is_ok() && (same(iid.value(), kIID_IUnknown) || same(iid.value(), kIID_IClassFactory))) {
            (void)m.write_ptr(out, m.arg_ptr(0));
            return kSOk;
        }
        (void)m.write_ptr(out, 0);
        return kENoInterface;
    }
    if (name == "AddRef") return 2;   // the factory lives as long as the process
    if (name == "Release") return 1;
    if (name == "CreateInstance") {
        auto iid = m.read_struct<Guid>(m.arg_ptr(2));
        if (iid.is_err()) return com::E_INVALIDARG;
        return create_instance(m, m.arg_ptr(1), iid.value(), m.arg_ptr(3));
    }
    if (name == "LockServer") return kSOk;
    return kENotImpl;
}

u32 OlePictureManager::get_class_object(Marshaler& m, const Guid& clsid, const Guid& iid, GuestAddr out) {
    if (out == 0) return com::E_POINTER;
    (void)m.write_ptr(out, 0);
    if (is_std_font_clsid(clsid)) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED oleaut32!DllGetClassObject: CLSID_StdFont (the OLE "
                                 "standard font object)\n");
        });
        return kClassEClassNotAvailable;
    }
    if (!is_std_picture_clsid(clsid)) return kClassEClassNotAvailable;
    if (!ensure_vtables(m)) return kEOutOfMemory;
    if (!same(iid, kIID_IUnknown) && !same(iid, kIID_IClassFactory)) return kENoInterface;
    (void)m.write_ptr(out, m_factory);
    return kSOk;
}

u32 OlePictureManager::create_instance(Marshaler& m, GuestAddr outer, const Guid& iid, GuestAddr out) {
    if (out == 0) return com::E_POINTER;
    (void)m.write_ptr(out, 0);
    if (outer != 0) return kClassENoAggregation;   // fresh_stdpicture_agg
    auto p = new_picture(m);
    if (!p) return kEOutOfMemory;
    p->type = kPicUninitialized;   // fresh_stdpicture type=-1
    const u32 hr = query(m, p, iid, out);
    (void)release(m, p);
    return hr;
}

// ---- API -----------------------------------------------------------------------

u32 OlePictureManager::ole_create_picture_indirect(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const GuestAddr desc = m.arg_ptr(0);
    auto iid = m.read_struct<Guid>(m.arg_ptr(1));
    const bool own = m.arg32(2) != 0;
    const GuestAddr out = m.arg_ptr(3);
    if (out == 0) return com::E_POINTER;   // Windows dereferences it (cpi_nullout crash)
    (void)m.write_ptr(out, 0);
    if (iid.is_err()) return com::E_INVALIDARG;
    const u32 type = desc ? m.read_u32(desc + 4).value_or(0) : 0;   // cbSizeofstruct is not checked (cpi_badsize)
    if (desc && (type == 0xFFFFFFFFu || type > 4)) return kEUnexpected;
    auto p = new_picture(m);
    if (!p) return kEOutOfMemory;
    p->type = static_cast<i16>(type);
    p->own = own;
    const GuestAddr u = desc + 8;   // the union, pointer-aligned on both bitnesses
    switch (type) {
    case kPicBitmap: {
        p->handle = m.read_ptr(u).value_or(0);
        p->hpal = m.read_ptr(u + (is64 ? 8u : 4u)).value_or(0);
        const GuestAddr bm = alloc(m, 32);
        (void)call(m, "gdi32.dll", "GetObjectW", {p->handle, is64 ? 32u : 24u, bm});
        p->himetric_x = himetric_from_pixels(static_cast<i32>(m.read_u32(bm + 4).value_or(0)), screen_dpi(m, false));
        p->himetric_y = himetric_from_pixels(static_cast<i32>(m.read_u32(bm + 8).value_or(0)), screen_dpi(m, true));
        release_alloc(bm);
        break;
    }
    case kPicMetafile:
        p->handle = m.read_ptr(u).value_or(0);
        p->wmf_ext_x = static_cast<i32>(m.read_u32(u + (is64 ? 8u : 4u)).value_or(0));
        p->wmf_ext_y = static_cast<i32>(m.read_u32(u + (is64 ? 12u : 8u)).value_or(0));
        p->wmf_logical_x = p->wmf_ext_x;
        p->wmf_logical_y = p->wmf_ext_y;
        // xExt / yExt are 1440ths of an inch (cpi_wmf: 1058 -> 1866 HIMETRIC).
        p->himetric_x = mul_div(p->wmf_ext_x, 2540, 1440);
        p->himetric_y = mul_div(p->wmf_ext_y, 2540, 1440);
        p->attributes = kAttrScalable | kAttrTransparent;
        break;
    case kPicIcon: {
        p->handle = m.read_ptr(u).value_or(0);
        p->attributes = kAttrTransparent;
        const GuestAddr ii = alloc(m, is64 ? 32u : 20u);
        if (call(m, "user32.dll", "GetIconInfo", {p->handle, ii}) != 0) {
            const u64 mask = is64 ? m.read_u64(ii + 16).value_or(0) : m.read_u32(ii + 12).value_or(0);
            const u64 color = is64 ? m.read_u64(ii + 24).value_or(0) : m.read_u32(ii + 16).value_or(0);
            const GuestAddr bm = alloc(m, 32);
            (void)call(m, "gdi32.dll", "GetObjectW", {color ? color : mask, is64 ? 32u : 24u, bm});
            const i32 w = static_cast<i32>(m.read_u32(bm + 4).value_or(0));
            i32 h = static_cast<i32>(m.read_u32(bm + 8).value_or(0));
            if (!color) h /= 2;
            release_alloc(bm);
            p->himetric_x = himetric_from_pixels(w, screen_dpi(m, false));
            p->himetric_y = himetric_from_pixels(h, screen_dpi(m, true));
            if (mask) (void)call(m, "gdi32.dll", "DeleteObject", {mask});
            if (color) (void)call(m, "gdi32.dll", "DeleteObject", {color});
        }
        release_alloc(ii);
        break;
    }
    case kPicEnhMetafile: {
        p->handle = m.read_ptr(u).value_or(0);
        p->attributes = kAttrScalable | kAttrTransparent;
        const GuestAddr hdr = alloc(m, 108);
        if (call(m, "gdi32.dll", "GetEnhMetaFileHeader", {p->handle, 108, hdr}) != 0) {
            p->himetric_x = static_cast<i32>(m.read_u32(hdr + 32).value_or(0)) - static_cast<i32>(m.read_u32(hdr + 24).value_or(0));
            p->himetric_y = static_cast<i32>(m.read_u32(hdr + 36).value_or(0)) - static_cast<i32>(m.read_u32(hdr + 28).value_or(0));
        }
        release_alloc(hdr);
        break;
    }
    default:
        break;
    }
    const u32 hr = query(m, p, iid.value(), out);
    if (hr != kSOk) p->own = false;   // a refused interface does not consume the handle
    (void)release(m, p);
    return hr;
}

u32 OlePictureManager::ole_load_picture(Marshaler& m, bool ex) {
    const GuestAddr stream = m.arg_ptr(0);
    const u32 size = m.arg32(1);
    const bool runmode = m.arg32(2) != 0;
    auto iid = m.read_struct<Guid>(m.arg_ptr(3));
    const i32 cx = ex ? static_cast<i32>(m.arg32(4)) : 0;
    const i32 cy = ex ? static_cast<i32>(m.arg32(5)) : 0;
    const u32 flags = ex ? m.arg32(6) : kLpDefault;
    const GuestAddr out = m.arg_ptr(ex ? 7 : 4);
    if (out == 0) return com::E_POINTER;
    (void)m.write_ptr(out, 0);
    if (stream == 0) return com::E_POINTER;   // load_nullstream 80004003
    if (iid.is_err()) return com::E_INVALIDARG;
    std::vector<u8> bytes;
    u64 start = 0;
    if (const u32 hr = read_stream(m, stream, size, bytes, start); hr != kSOk) return hr;
    std::shared_ptr<Picture> p;
    usize consumed = 0;
    const u32 hr = load_bytes(m, bytes, cx, cy, flags, !runmode, p, consumed);
    (void)seek_stream(m, stream, start + (hr == kCtlEInvalidPicture ? 0 : consumed));
    if (hr != kSOk) return hr;
    const u32 q = query(m, p, iid.value(), out);
    (void)release(m, p);
    return q == kSOk ? kSOk : kCtlEInvalidPicture;   // load_badiid 800a01e1
}

u32 OlePictureManager::ole_load_picture_path(Marshaler& m) {
    const GuestAddr path_ptr = m.arg_ptr(0);
    auto iid = m.read_struct<Guid>(m.arg_ptr(4));
    const GuestAddr out = m.arg_ptr(5);
    if (path_ptr == 0 || out == 0) return kEInvalidArg;   // path_null leaves *ppv, path_nullout
    (void)m.write_ptr(out, 0);
    if (iid.is_err()) return kEInvalidArg;
    const std::u16string wpath = guest_text::read_u16z(m.memory(), path_ptr, kPathText).value_or(u"");
    std::string path = utf8(wpath);
    std::string lower = path;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::vector<u8> bytes;
    auto read_file = [&](const std::string& file) -> u32 {
        if (m_mgr.m_vfs == nullptr) return kInetEResourceNotFound;
        auto h = m_mgr.m_vfs->open(file, capsule::AccessMode::Read, capsule::ShareMode::ReadWrite,
                                   capsule::CreationDisposition::OpenExisting);
        if (h.is_err()) return kInetEResourceNotFound;   // path_missing 800c0005
        std::vector<u8> chunk(65536);
        for (;;) {
            auto n = m_mgr.m_vfs->read(h.value(), chunk);
            if (n.is_err() || n.value() == 0) break;
            bytes.insert(bytes.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(n.value()));
        }
        (void)m_mgr.m_vfs->close(h.value());
        return kSOk;
    };
    u32 hr = kSOk;
    const bool drive = path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':' &&
                       (path[2] == '\\' || path[2] == '/');
    const bool unc = path.size() >= 2 && (path[0] == '\\' && path[1] == '\\');
    if (drive || unc) {
        hr = read_file(path);
    } else if (lower.rfind("file:", 0) == 0) {
        std::string rest = path.substr(5);
        while (!rest.empty() && rest[0] == '/') rest.erase(0, 1);
        std::string decoded;
        for (usize i = 0; i < rest.size(); ++i) {
            if (rest[i] == '%' && i + 2 < rest.size() && std::isxdigit(static_cast<unsigned char>(rest[i + 1])) &&
                std::isxdigit(static_cast<unsigned char>(rest[i + 2]))) {
                decoded.push_back(static_cast<char>(std::stoi(rest.substr(i + 1, 2), nullptr, 16)));
                i += 2;
            } else {
                decoded.push_back(rest[i] == '/' ? '\\' : rest[i]);
            }
        }
        hr = read_file(decoded);
    } else if (lower.rfind("http://", 0) == 0 || lower.rfind("https://", 0) == 0) {
        const auto r = platform::macos::http_request("GET", path);
        if (!r.success || r.status_code == 0) hr = kInetEResourceNotFound;          // path_status_3
        else if (r.status_code == 404) hr = kInetEObjectNotFound;                   // path_https_404
        else if (r.status_code < 200 || r.status_code >= 300) hr = kInetEDownloadFailure;   // 403, 500
        else bytes = r.body;
    } else {
        const auto colon = path.find(':');
        if (colon != std::string::npos && colon > 1) {
            static std::once_flag once;
            std::call_once(once, [&] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED oleaut32!OleLoadPicturePath: URL scheme of \"%s\"\n",
                             path.c_str());
            });
        }
        hr = kInetEUnknownProtocol;   // path_relative_existing / missing: 800c000d
    }
    if (hr != kSOk) return hr;
    std::shared_ptr<Picture> p;
    usize consumed = 0;
    if (load_bytes(m, bytes, 0, 0, kLpDefault, true, p, consumed) != kSOk) return kEFail;   // path_png, path_junk
    const u32 q = query(m, p, iid.value(), out);
    (void)release(m, p);
    return q;   // path_badiid 80004002
}

u32 OlePictureManager::ole_load_picture_file(Marshaler& m, bool ex) {
    const bool is64 = m.cpu_is_64bit();
    // VARIANT by value: four stack slots on x86, a pointer on x64.
    u16 vt = 0;
    GuestAddr bstr = 0;
    u32 next = 0;
    if (is64) {
        const GuestAddr v = m.arg_ptr(0);
        vt = v ? m.read_u16(v).value_or(0) : 0;
        bstr = v ? static_cast<GuestAddr>(m.read_u64(v + 8).value_or(0)) : 0;
        next = 1;
    } else {
        vt = static_cast<u16>(m.arg32(0));
        bstr = m.arg32(2);
        next = 4;
    }
    const i32 cx = ex ? static_cast<i32>(m.arg32(next)) : 0;
    const i32 cy = ex ? static_cast<i32>(m.arg32(next + 1)) : 0;
    const u32 flags = ex ? m.arg32(next + 2) : kLpDefault;
    const GuestAddr out = m.arg_ptr(ex ? next + 3 : next);
    if (vt != kVtBstr) return kCtlEFileNotFound;   // file_i4 800a0035, *ppdisp untouched
    if (out == 0) return com::E_POINTER;
    const std::string path = utf8(guest_text::read_u16z(m.memory(), bstr, kPathText).value_or(u""));
    if (m_mgr.m_vfs == nullptr) return kCtlEPathNotFound;
    auto h = m_mgr.m_vfs->open(path, capsule::AccessMode::Read, capsule::ShareMode::ReadWrite,
                               capsule::CreationDisposition::OpenExisting);
    if (h.is_err()) {
        return h.error() == capsule::VfsError::FileNotFound ? kCtlEFileNotFound : kCtlEPathNotFound;   // file_missing
    }
    std::vector<u8> bytes, chunk(65536);
    for (;;) {
        auto n = m_mgr.m_vfs->read(h.value(), chunk);
        if (n.is_err() || n.value() == 0) break;
        bytes.insert(bytes.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(n.value()));
    }
    (void)m_mgr.m_vfs->close(h.value());
    std::shared_ptr<Picture> p;
    usize consumed = 0;
    if (const u32 hr = load_bytes(m, bytes, cx, cy, flags, false, p, consumed); hr != kSOk) return hr;
    const u32 q = query(m, p, kIidPictureDisp, out);
    (void)release(m, p);
    return q;
}

u32 OlePictureManager::ole_save_picture_file(Marshaler& m) {
    const GuestAddr disp = m.arg_ptr(0);
    const GuestAddr name = m.arg_ptr(1);
    if (name == 0) return kCtlEFileNotFound;   // save_file_null 800a0035
    auto p = picture_of(disp);
    if (!p) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED oleaut32!OleSavePictureFile: a picture object that is "
                                 "not the OLE standard picture\n");
        });
        return kENotImpl;
    }
    std::vector<u8> bytes;
    if (const u32 hr = serialize(m, *p, true, bytes); hr != kSOk) return hr;
    if (m_mgr.m_vfs == nullptr) return kCtlEPathNotFound;
    const std::string path = utf8(guest_text::read_u16z(m.memory(), name, kPathText).value_or(u""));
    auto h = m_mgr.m_vfs->open(path, capsule::AccessMode::Write, capsule::ShareMode::None,
                               capsule::CreationDisposition::CreateAlways);
    if (h.is_err()) return h.error() == capsule::VfsError::FileNotFound ? kCtlEFileNotFound : kCtlEPathNotFound;
    auto w = m_mgr.m_vfs->write(h.value(), bytes);
    (void)m_mgr.m_vfs->close(h.value());
    return w.is_ok() ? kSOk : kEFail;
}

u64 OlePictureManager::ole_icon_to_cursor(Marshaler& m) {
    const u64 icon = m.arg(1);
    if (icon == 0) return 0;   // icon_to_cursor_null
    // A copy at the system cursor size, hotspot at the centre
    // (icon_to_cursor: fIcon=1 hot=16,16 mask 32x32).
    const u64 cx = call(m, "user32.dll", "GetSystemMetrics", {13});   // SM_CXCURSOR
    const u64 cy = call(m, "user32.dll", "GetSystemMetrics", {14});   // SM_CYCURSOR
    return call(m, "user32.dll", "CopyImage", {icon, 1 /*IMAGE_ICON*/, cx, cy, 0});
}

u32 OlePictureManager::ole_translate_color(Marshaler& m) {
    const u32 color = m.arg32(0);
    const u64 pal = m.arg(1);
    const GuestAddr out = m.arg_ptr(2);
    u32 result = 0;
    switch (color >> 24) {
    case 0x00:   // RGB; relative to the palette when one is given (translate_rgb_pal)
        result = pal ? (0x02000000u | (color & 0xFFFFFFu)) : color;
        break;
    case 0x01: {   // palette index
        if (pal) {
            const GuestAddr n = alloc(m, 4);
            (void)call(m, "gdi32.dll", "GetObjectW", {pal, 2, n});
            const u32 entries = m.read_u16(n).value_or(0);
            release_alloc(n);
            if ((color & 0xFFFFu) >= entries) return kEInvalidArg;   // translate_palidx_big_pal
        }
        result = color;
        break;
    }
    case 0x02:   // palette-relative RGB
        result = color;
        break;
    case 0x80: {   // system colour COLOR_* up to COLOR_INFOBK (translate_80000019 refused)
        const u32 index = color & 0xFFFFFFu;
        if (index > 0x18) return kEInvalidArg;
        result = static_cast<u32>(call(m, "user32.dll", "GetSysColor", {index}));
        break;
    }
    default:
        return kEInvalidArg;
    }
    if (out) (void)m.write_u32(out, result);
    return kSOk;
}

// ---- exports ---------------------------------------------------------------------

void OlePictureManager::add_exports(DllExports& exports) {
    auto api = [&](const char* name, u16 ordinal, u16 bytes, std::function<void(Marshaler&)> fn) {
        exports.entries.push_back(ExportEntry{name, ordinal, std::move(fn), bytes});
    };
    api("OleCreatePictureIndirect", 419, 16, [this](Marshaler& m) { m.set_return(ole_create_picture_indirect(m)); });
    api("OleLoadPicture", 418, 20, [this](Marshaler& m) { m.set_return(ole_load_picture(m, false)); });
    api("OleLoadPictureEx", 401, 32, [this](Marshaler& m) { m.set_return(ole_load_picture(m, true)); });
    api("OleLoadPicturePath", 424, 24, [this](Marshaler& m) { m.set_return(ole_load_picture_path(m)); });
    api("OleLoadPictureFile", 422, 20, [this](Marshaler& m) { m.set_return(ole_load_picture_file(m, false)); });
    api("OleLoadPictureFileEx", 402, 32, [this](Marshaler& m) { m.set_return(ole_load_picture_file(m, true)); });
    api("OleSavePictureFile", 423, 8, [this](Marshaler& m) { m.set_return(ole_save_picture_file(m)); });
    api("OleIconToCursor", 415, 8, [this](Marshaler& m) { m.set_return(ole_icon_to_cursor(m)); });
    api("OleTranslateColor", 421, 12, [this](Marshaler& m) { m.set_return(ole_translate_color(m)); });
    // DllGetClassObject's ordinal differs by bitness (x64 302, x86 145):
    // exported by name.
    api("DllGetClassObject", 0, 12, [this](Marshaler& m) {
        auto clsid = m.read_struct<Guid>(m.arg_ptr(0));
        auto iid = m.read_struct<Guid>(m.arg_ptr(1));
        const GuestAddr out = m.arg_ptr(2);
        if (clsid.is_err() || iid.is_err()) {
            if (out) (void)m.write_ptr(out, 0);
            m.set_return(com::E_INVALIDARG);
            return;
        }
        m.set_return(get_class_object(m, clsid.value(), iid.value(), out));
    });

    // Method thunks the vtables point at.
    auto picture_method = [&](const char* full, u16 bytes) {
        const std::string name = std::string(full).substr(std::string("Vitreo_StdPicture_").size());
        exports.entries.push_back(ExportEntry{full, 0, [this, name](Marshaler& m) { m.set_return(method(m, name)); },
                                              bytes});
    };
    for (const auto& [full, bytes] : std::initializer_list<std::pair<const char*, u16>>{
             {"Vitreo_StdPicture_QueryInterface", 12}, {"Vitreo_StdPicture_AddRef", 4},
             {"Vitreo_StdPicture_Release", 4}, {"Vitreo_StdPicture_get_Handle", 8},
             {"Vitreo_StdPicture_get_hPal", 8}, {"Vitreo_StdPicture_get_Type", 8},
             {"Vitreo_StdPicture_get_Width", 8}, {"Vitreo_StdPicture_get_Height", 8},
             {"Vitreo_StdPicture_Render", 44}, {"Vitreo_StdPicture_set_hPal", 8},
             {"Vitreo_StdPicture_get_CurDC", 8}, {"Vitreo_StdPicture_SelectPicture", 16},
             {"Vitreo_StdPicture_get_KeepOriginalFormat", 8}, {"Vitreo_StdPicture_put_KeepOriginalFormat", 8},
             {"Vitreo_StdPicture_PictureChanged", 4}, {"Vitreo_StdPicture_SaveAsFile", 16},
             {"Vitreo_StdPicture_get_Attributes", 8}, {"Vitreo_StdPicture_GetTypeInfoCount", 8},
             {"Vitreo_StdPicture_GetTypeInfo", 16}, {"Vitreo_StdPicture_GetIDsOfNames", 24},
             {"Vitreo_StdPicture_Invoke", 36}, {"Vitreo_StdPicture_GetClassID", 8},
             {"Vitreo_StdPicture_IsDirty", 4}, {"Vitreo_StdPicture_Load", 8}, {"Vitreo_StdPicture_Save", 12},
             {"Vitreo_StdPicture_GetSizeMax", 8}, {"Vitreo_StdPicture_EnumConnectionPoints", 8},
             {"Vitreo_StdPicture_FindConnectionPoint", 12}}) {
        picture_method(full, bytes);
    }
    auto sub_method = [&](const char* full, u16 bytes, const char* prefix, int kind) {
        const std::string name = std::string(full).substr(std::string(prefix).size());
        exports.entries.push_back(ExportEntry{full, 0,
                                              [this, name, kind](Marshaler& m) {
                                                  m.set_return(kind == 0   ? cp_method(m, name)
                                                               : kind == 1 ? enum_method(m, name)
                                                                           : factory_method(m, name));
                                              },
                                              bytes});
    };
    for (const auto& [full, bytes] : std::initializer_list<std::pair<const char*, u16>>{
             {"Vitreo_StdPictureCP_QueryInterface", 12}, {"Vitreo_StdPictureCP_AddRef", 4},
             {"Vitreo_StdPictureCP_Release", 4}, {"Vitreo_StdPictureCP_GetConnectionInterface", 8},
             {"Vitreo_StdPictureCP_GetConnectionPointContainer", 8}, {"Vitreo_StdPictureCP_Advise", 12},
             {"Vitreo_StdPictureCP_Unadvise", 8}, {"Vitreo_StdPictureCP_EnumConnections", 8}}) {
        sub_method(full, bytes, "Vitreo_StdPictureCP_", 0);
    }
    for (const auto& [full, bytes] : std::initializer_list<std::pair<const char*, u16>>{
             {"Vitreo_StdPictureEnum_QueryInterface", 12}, {"Vitreo_StdPictureEnum_AddRef", 4},
             {"Vitreo_StdPictureEnum_Release", 4}, {"Vitreo_StdPictureEnum_Next", 16},
             {"Vitreo_StdPictureEnum_Skip", 8}, {"Vitreo_StdPictureEnum_Reset", 4},
             {"Vitreo_StdPictureEnum_Clone", 8}}) {
        sub_method(full, bytes, "Vitreo_StdPictureEnum_", 1);
    }
    for (const auto& [full, bytes] : std::initializer_list<std::pair<const char*, u16>>{
             {"Vitreo_StdPictureFactory_QueryInterface", 12}, {"Vitreo_StdPictureFactory_AddRef", 4},
             {"Vitreo_StdPictureFactory_Release", 4}, {"Vitreo_StdPictureFactory_CreateInstance", 16},
             {"Vitreo_StdPictureFactory_LockServer", 8}}) {
        sub_method(full, bytes, "Vitreo_StdPictureFactory_", 2);
    }
}

} // namespace vitreo::winapi::oleaut32
