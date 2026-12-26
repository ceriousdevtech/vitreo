// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_string_wide_registration.cpp
/// @brief The wide UTF-16 string and memory exports: wmem*, wcscmp / wcsncmp / wcsstr /
///        wcsrchr / wcscat / wcsncat / wcsnlen / strnlen, the restartable conversions
///        (mbrtowc, wcrtomb, mbsrtowcs) and wcsspn / wcscspn.
///
/// Split out of crt_string_registration.cpp.

#include "winapi/msvcrt/text/crt_string_registration_internal.hpp"
#include "winapi/msvcrt/text/crt_string_internal.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/mem_watch.hpp"
#include "winapi/msvcrt/memory/vcruntime_interpose.hpp"
#include <algorithm>
#include <cstring>
#include <limits>
#include <vector>

namespace vitreo::winapi::inline msvcrt {

namespace {

// ------------------------------------------------------------------
// Missing wide UTF-16 string / memory ops (cdecl)
//
// Apple wchar_t is 32-bit.  Guest wchar_t is UTF-16 (16-bit).
// We must use 16-bit accessors, never host wcs*/wmem*.
// ------------------------------------------------------------------

// wmemcpy(u16* dst, const u16* src, size_t n) -> u16*
void crt_wmemcpy(Marshaler& m) {
    GuestAddr dst = m.arg_ptr(0);
    GuestAddr src = m.arg_ptr(1);
    usize n = static_cast<usize>(m.arg(2));
    usize bytes = n * 2;
    if (bytes > 0) {
        Byte* dp = m.memory().host_ptr_mut(dst, bytes);
        const Byte* sp = m.memory().host_ptr(src, bytes);
        if (dp && sp) {
            std::memcpy(dp, sp, bytes);
            if (store_ring_enabled()) mem_watch_bytes(dst, dp, bytes, "crt.wmemcpy");
        } else {
            std::vector<Byte> buf(bytes);
            (void)m.memory().read_bytes(src, buf.data(), bytes);
            (void)m.memory().write_bytes(dst, buf.data(), bytes);
        }
    }
    m.set_return(dst);
}

// wmemmove(u16* dst, const u16* src, size_t n) -> u16*
void crt_wmemmove(Marshaler& m) {
    GuestAddr dst = m.arg_ptr(0);
    GuestAddr src = m.arg_ptr(1);
    usize n = static_cast<usize>(m.arg(2));
    usize bytes = n * 2;
    if (bytes > 0) {
        Byte* dp = m.memory().host_ptr_mut(dst, bytes);
        const Byte* sp = m.memory().host_ptr(src, bytes);
        if (dp && sp) {
            std::memmove(dp, sp, bytes);
            if (store_ring_enabled()) mem_watch_bytes(dst, dp, bytes, "crt.wmemmove");
        } else {
            std::vector<Byte> buf(bytes);
            (void)m.memory().read_bytes(src, buf.data(), bytes);
            (void)m.memory().write_bytes(dst, buf.data(), bytes);
        }
    }
    m.set_return(dst);
}

// wmemset(u16* dst, u16 val, size_t n) -> u16*
void crt_wmemset(Marshaler& m) {
    GuestAddr dst = m.arg_ptr(0);
    u16 val = static_cast<u16>(m.arg(1));
    usize n = static_cast<usize>(m.arg(2));
    for (usize i = 0; i < n; ++i) {
        (void)m.write_u16(dst + i * 2, val);
    }
    m.set_return(dst);
}

// wmemcmp(const u16* a, const u16* b, size_t n) -> int
void crt_wmemcmp(Marshaler& m) {
    GuestAddr a = m.arg_ptr(0);
    GuestAddr b = m.arg_ptr(1);
    usize n = static_cast<usize>(m.arg(2));
    for (usize i = 0; i < n; ++i) {
        u16 ca = m.read_u16(a + i * 2).value_or(0);
        u16 cb = m.read_u16(b + i * 2).value_or(0);
        if (ca != cb) {
            m.set_return(static_cast<u64>(static_cast<i64>(
                ca < cb ? -1 : 1)));
            return;
        }
    }
    m.set_return(0);
}

// wmemchr(const u16* s, u16 c, size_t n) -> u16*
void crt_wmemchr(Marshaler& m) {
    GuestAddr s = m.arg_ptr(0);
    u16 ch = static_cast<u16>(m.arg(1));
    usize n = static_cast<usize>(m.arg(2));
    for (usize i = 0; i < n; ++i) {
        u16 c = m.read_u16(s + i * 2).value_or(0);
        if (c == ch) { m.set_return(s + i * 2); return; }
    }
    m.set_return(0);
}

// wcscmp(const u16* a, const u16* b) -> int
void crt_wcscmp(Marshaler& m) {
    GuestAddr a = m.arg_ptr(0);
    GuestAddr b = m.arg_ptr(1);
    for (usize i = 0; i < (1u << 22); ++i) {
        u16 ca = m.read_u16(a + i * 2).value_or(0);
        u16 cb = m.read_u16(b + i * 2).value_or(0);
        if (ca != cb) {
            m.set_return(static_cast<u64>(static_cast<i64>(
                ca < cb ? -1 : 1)));
            return;
        }
        if (ca == 0) break;
    }
    m.set_return(0);
}

// wcsncmp(const u16* a, const u16* b, size_t n) -> int
void crt_wcsncmp(Marshaler& m) {
    GuestAddr a = m.arg_ptr(0);
    GuestAddr b = m.arg_ptr(1);
    usize n = static_cast<usize>(m.arg(2));
    for (usize i = 0; i < n; ++i) {
        u16 ca = m.read_u16(a + i * 2).value_or(0);
        u16 cb = m.read_u16(b + i * 2).value_or(0);
        if (ca != cb) {
            m.set_return(static_cast<u64>(static_cast<i64>(
                ca < cb ? -1 : 1)));
            return;
        }
        if (ca == 0) break;
    }
    m.set_return(0);
}

// wcsstr(const u16* haystack, const u16* needle) -> u16*
// wcsrchr(const u16* s, wchar_t c) -> u16*
// Shared checked bodies: no length cap, and a fault raises
// STATUS_ACCESS_VIOLATION instead of reading as a terminator.
void crt_wcsstr(Marshaler& m) {
    vcrt::run_body(vcrt::Fn::Wcsstr, m);
}

void crt_wcsrchr(Marshaler& m) {
    vcrt::run_body(vcrt::Fn::Wcsrchr, m);
}

// wcsncat(u16* dst, const u16* src, size_t n) -> u16*
void crt_wcsncat(Marshaler& m) {
    GuestAddr dst = m.arg_ptr(0);
    GuestAddr src = m.arg_ptr(1);
    usize n = static_cast<usize>(m.arg(2));
    usize end = 0;
    for (; end < (1u << 22); ++end) {
        u16 c = m.read_u16(dst + end * 2).value_or(0);
        if (c == 0) break;
    }
    usize i = 0;
    for (; i < n; ++i) {
        u16 c = m.read_u16(src + i * 2).value_or(0);
        if (c == 0) break;
        (void)m.write_u16(dst + (end + i) * 2, c);
    }
    (void)m.write_u16(dst + (end + i) * 2, 0);
    m.set_return(dst);
}

// wcscat(u16* dst, const u16* src) -> u16*
//
// Was missing entirely, so a guest calling it silently got a no-op: the
// destination came back unchanged and every wide path built by
// concatenation stayed truncated at its prefix. Measured against real
// Windows -- FindFirstFileW(dir + L"pattern") found nothing under Vitreo
// and one match on Windows, because the pattern was still just the dir.
void crt_wcscat(Marshaler& m) {
    const GuestAddr dst = m.arg_ptr(0);
    const GuestAddr src = m.arg_ptr(1);
    usize end = 0;
    for (; end < (1u << 22); ++end) {
        if (m.read_u16(dst + end * 2).value_or(0) == 0) break;
    }
    usize i = 0;
    for (; i < (1u << 22); ++i) {
        const u16 c = m.read_u16(src + i * 2).value_or(0);
        if (c == 0) break;
        (void)m.write_u16(dst + (end + i) * 2, c);
    }
    (void)m.write_u16(dst + (end + i) * 2, 0);
    m.set_return(dst);   // returns dst, not the end
}

// size_t wcsnlen(const u16* s, size_t max) -> length, never scanning past max
void crt_wcsnlen(Marshaler& m) {
    const GuestAddr s2 = m.arg_ptr(0);
    const usize maxn = static_cast<usize>(m.arg(1));
    usize i = 0;
    for (; i < maxn; ++i) {
        if (m.read_u16(s2 + i * 2).value_or(0) == 0) break;
    }
    m.set_return(static_cast<u32>(i));
}

// size_t strnlen(const char* s, size_t max) -- length, never scanning
// past max. Learn: strnlen never inspects s[max], so it is safe on a
// buffer that is not NUL-terminated.
void crt_strnlen(Marshaler& m) {
    const GuestAddr s2 = m.arg_ptr(0);
    const usize maxn = static_cast<usize>(m.arg(1));
    usize i = 0;
    for (; i < maxn; ++i) {
        if (m.read_u8(s2 + i).value_or(0) == 0) break;
    }
    m.set_return(static_cast<u32>(i));
}

// size_t mbrtowc(wchar_t* wc, const char* mb, size_t count,
//                mbstate_t* state)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/mbrtowc
// Single-byte "C" locale, matching wcstombs/mbstowcs above, so one byte is
// always one whole character and the shift state stays empty.
//   mb == NULL  -> same as mbrtowc(NULL, "", 1, state), i.e. 0
//   count == 0  -> (size_t)-2, the "incomplete" answer
//   *mb == 0    -> 0, and the null wide character is stored
//   otherwise   -> 1 byte consumed
void crt_mbrtowc(Marshaler& m) {
    const GuestAddr wc = m.arg_ptr(0);
    const GuestAddr mb = m.arg_ptr(1);
    const usize count = static_cast<usize>(m.arg(2));
    if (mb == 0) {
        m.set_return(0u);
        return;
    }
    if (count == 0) {
        // (size_t)-2: the bytes seen so far are a valid prefix.
        m.set_return(std::numeric_limits<u32>::max() - 1);
        return;
    }
    const auto byte = m.read_u8(mb);
    if (byte.is_err()) {
        m.set_return(std::numeric_limits<u32>::max());
        return;
    }
    if (wc != 0) (void)m.write_u16(wc, byte.value());
    m.set_return(byte.value() == 0 ? 0u : 1u);
}

// size_t mbrlen(const char* mb, size_t count, mbstate_t* state)
//
// Learn mbrlen; measured in the "C" locale (ucrt_gimp_probe "mbrlen"):
// NULL, a count of 0 and an empty string are all 0, any other byte is one
// whole character (1); errno is untouched.
void crt_mbrlen(Marshaler& m) {
    const GuestAddr mb = m.arg_ptr(0);
    const usize count = static_cast<usize>(m.arg(1));
    if (mb == 0 || count == 0) {
        m.set_return(0u);
        return;
    }
    const auto byte = m.read_u8(mb);
    m.set_return(byte.is_ok() && byte.value() != 0 ? 1u : 0u);
}

// size_t wcrtomb(char* mb, wchar_t wc, mbstate_t* state)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/wcrtomb
// mb == NULL is defined as wcrtomb(internal, L'\0', state), which writes
// one byte and so returns 1. A wide value with no single-byte form is
// EILSEQ -> (size_t)-1, matching wcstombs above.
//
// mingw's static printf converts %ls through this function, so a failing
// stub here prints an empty string rather than the argument.
void crt_wcrtomb(Marshaler& m) {
    const GuestAddr mb = m.arg_ptr(0);
    const auto wc = static_cast<u32>(m.arg(1)) & 0xFFFFu;
    if (mb == 0) {
        m.set_return(1u);
        return;
    }
    if (wc > 0xFF) {
        m.set_return(std::numeric_limits<u32>::max());
        return;
    }
    if (m.write_u8(mb, static_cast<u8>(wc)).is_err()) {
        m.set_return(std::numeric_limits<u32>::max());
        return;
    }
    m.set_return(1u);
}

// size_t mbsrtowcs(wchar_t* dst, const char** src, size_t count,
//                  mbstate_t* state)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/mbsrtowcs
// Returns the wide characters written, excluding the terminator.
//   dst == NULL -> length query; *src is left alone
//   stopped at the terminator -> write it and set *src = NULL
//   stopped because count ran out -> *src points at the next byte
void crt_mbsrtowcs(Marshaler& m) {
    const GuestAddr dst = m.arg_ptr(0);
    const GuestAddr src_pp = m.arg_ptr(1);
    const usize count = static_cast<usize>(m.arg(2));
    if (src_pp == 0) {
        m.set_return(std::numeric_limits<u32>::max());
        return;
    }
    const auto src_value = m.read_ptr(src_pp);
    if (src_value.is_err()) {
        m.set_return(std::numeric_limits<u32>::max());
        return;
    }
    const auto src = static_cast<GuestAddr>(src_value.value());
    if (src == 0) {
        m.set_return(std::numeric_limits<u32>::max());
        return;
    }
    usize written = 0;
    while (written < MAX_BULK_SIZE) {
        if (dst != 0 && written == count) {
            // Ran out of room: leave *src at the unconsumed byte.
            (void)m.write_ptr(src_pp, src + written);
            m.set_return(static_cast<u32>(written));
            return;
        }
        const auto byte = m.read_u8(src + written);
        if (byte.is_err()) {
            m.set_return(std::numeric_limits<u32>::max());
            return;
        }
        if (byte.value() == 0) {
            if (dst != 0) {
                (void)m.write_u16(dst + written * 2, 0);
                (void)m.write_ptr(src_pp, 0);
            }
            m.set_return(static_cast<u32>(written));
            return;
        }
        if (dst != 0) {
            (void)m.write_u16(dst + written * 2, byte.value());
        }
        ++written;
    }
    m.set_return(std::numeric_limits<u32>::max());
}

// size_t wcsspn(const u16* s, const u16* accept)
//   -- length of the initial run made up only of characters from accept.
void crt_wcsspn(Marshaler& m) {
    const GuestAddr s2 = m.arg_ptr(0);
    const GuestAddr set = m.arg_ptr(1);
    std::vector<u16> accept;
    for (usize i = 0; i < 4096; ++i) {
        const u16 c = m.read_u16(set + i * 2).value_or(0);
        if (c == 0) break;
        accept.push_back(c);
    }
    usize i = 0;
    for (; i < (1u << 22); ++i) {
        const u16 c = m.read_u16(s2 + i * 2).value_or(0);
        if (c == 0) break;
        if (std::find(accept.begin(), accept.end(), c) == accept.end()) break;
    }
    m.set_return(static_cast<u32>(i));
}

// size_t wcscspn(const u16* s, const u16* reject)
//   -- length of the initial run containing no character from reject.
void crt_wcscspn(Marshaler& m) {
    const GuestAddr s2 = m.arg_ptr(0);
    const GuestAddr set = m.arg_ptr(1);
    std::vector<u16> reject;
    for (usize i = 0; i < 4096; ++i) {
        const u16 c = m.read_u16(set + i * 2).value_or(0);
        if (c == 0) break;
        reject.push_back(c);
    }
    usize i = 0;
    for (; i < (1u << 22); ++i) {
        const u16 c = m.read_u16(s2 + i * 2).value_or(0);
        if (c == 0) break;
        if (std::find(reject.begin(), reject.end(), c) != reject.end()) break;
    }
    m.set_return(static_cast<u32>(i));
}

constexpr ExportRow<void> kCrtWideStringExports[] = {
    row<void, crt_wmemcpy>("wmemcpy", 0, 0),
    row<void, crt_wmemmove>("wmemmove", 0, 0),
    row<void, crt_wmemset>("wmemset", 0, 0),
    row<void, crt_wmemcmp>("wmemcmp", 0, 0),
    row<void, crt_wmemchr>("wmemchr", 0, 0),
    row<void, crt_wcscmp>("wcscmp", 0, 0),
    row<void, crt_wcsncmp>("wcsncmp", 0, 0),
    row<void, crt_wcsstr>("wcsstr", 0, 0),
    row<void, crt_wcsrchr>("wcsrchr", 0, 0),
    row<void, crt_wcsncat>("wcsncat", 0, 0),
    row<void, crt_wcscat>("wcscat", 0, 0),
    row<void, crt_wcsnlen>("wcsnlen", 0, 0),
    row<void, crt_strnlen>("strnlen", 0, 0),
    row<void, crt_mbrtowc>("mbrtowc", 0, 0),
    row<void, crt_wcrtomb>("wcrtomb", 0, 0),
    row<void, crt_mbrlen>("mbrlen", 0, 0),
    row<void, crt_mbsrtowcs>("mbsrtowcs", 0, 0),
    row<void, crt_wcsspn>("wcsspn", 0, 0),
    row<void, crt_wcscspn>("wcscspn", 0, 0),
};

}  // namespace

void add_crt_wide_string_exports(DllExports& exports) {
    append_rows(exports, kCrtWideStringExports);
}

} // namespace vitreo::winapi::msvcrt
