// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_combase_strings.cpp
/// @brief HSTRING services over combase's WindowsCreateString,
/// WindowsGetStringRawBuffer and WindowsDeleteString.

#include "winapi/media/mfplat/mf_combase_strings.hpp"

#include "winapi/core/marshaler.hpp"

#include <memory>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::winapi::inline mfplat {

void install_combase_hstring_services(MfPlatServices& s, MfGuestExportCall call) {
    using hresult::E_NOTIMPL;
    using hresult::E_OUTOFMEMORY;
    auto shared = std::make_shared<MfGuestExportCall>(std::move(call));
    auto alloc = s.task_alloc;
    auto release = s.task_free;
    // WindowsCreateString(sourceString, length, &string): the text is copied,
    // so the staging buffer is freed on return. Empty text gives NULL.
    s.create_hstring = [shared, alloc, release](Marshaler& m, std::u16string_view text, GuestAddr& out) -> u32 {
        out = 0;
        if (!alloc) return E_OUTOFMEMORY;
        const u64 ptr = m.cpu_is_64bit() ? 8 : 4;
        const u64 chars = (text.size() + 1) * 2;
        const u64 cell = (chars + 7) & ~u64{7};
        const GuestAddr buf = alloc(cell + ptr);
        if (buf == 0) return E_OUTOFMEMORY;
        for (usize i = 0; i < text.size(); ++i) (void)m.write_u16(buf + i * 2, text[i]);
        (void)m.write_u16(buf + text.size() * 2, 0);
        const GuestAddr hs = buf + cell;
        (void)m.write_ptr(hs, 0);
        u64 ret = E_NOTIMPL;
        const bool ok = (*shared)("combase.dll", "WindowsCreateString", {buf, text.size(), hs}, ret);
        out = ok ? static_cast<GuestAddr>(m.read_ptr(hs).value_or(0)) : 0;
        if (release) release(buf);
        return ok ? static_cast<u32>(ret) : E_NOTIMPL;
    };
    // WindowsGetStringRawBuffer(string, &length): NULL is the empty string;
    // a non-NULL handle that gives no buffer is not a readable HSTRING.
    s.read_hstring = [shared, alloc, release](Marshaler& m, GuestAddr hstring) -> std::optional<std::u16string> {
        if (hstring == 0) return std::u16string{};
        if (!alloc) return std::nullopt;
        const GuestAddr len = alloc(8);
        if (len == 0) return std::nullopt;
        (void)m.write_u32(len, 0);
        u64 ret = 0;
        const bool ok = (*shared)("combase.dll", "WindowsGetStringRawBuffer", {hstring, len}, ret);
        const u32 n = m.read_u32(len).value_or(0);
        if (release) release(len);
        if (!ok) return std::nullopt;
        const GuestAddr text = static_cast<GuestAddr>(m.cpu_is_64bit() ? ret : (ret & 0xFFFFFFFFu));
        if (text == 0) return n == 0 ? std::optional<std::u16string>(std::u16string{}) : std::nullopt;
        std::u16string out(n, u'\0');
        for (u32 i = 0; i < n; ++i) {
            const auto c = m.read_u16(text + i * 2);
            if (c.is_err()) return std::nullopt;
            out[i] = static_cast<char16_t>(c.value());
        }
        return out;
    };
    // WindowsDeleteString(string): releases one reference; NULL is a no-op.
    s.delete_hstring = [shared](Marshaler&, GuestAddr hstring) {
        if (hstring == 0) return;
        u64 ignored = 0;
        (void)(*shared)("combase.dll", "WindowsDeleteString", {hstring}, ignored);
    };
}

}  // namespace vitreo::winapi::mfplat
