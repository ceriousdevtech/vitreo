// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_string_ansi_registration.cpp
/// @brief strcmp / strncmp / strchr / _mbschr / _mbsnbcpy / strrchr / strncpy / strncat.
///
/// Split out of crt_string_registration.cpp.

#include "winapi/msvcrt/text/crt_string_registration_internal.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

namespace vitreo::winapi::inline msvcrt {

namespace {

// ------------------------------------------------------------------
// Missing ANSI string ops (cdecl, stdcall_bytes=0)
//
// Implemented as bounded byte-level loops.  Apps inline these
// through MSVC CRT all the time; missing exports = IAT failure.
// ------------------------------------------------------------------

// strcmp(const char* a, const char* b) -> int
void msvcrt_strcmp(Marshaler& m) {
    GuestAddr a = m.arg_ptr(0);
    GuestAddr b = m.arg_ptr(1);
    for (usize i = 0; i < (1u << 24); ++i) {
        u8 ca = m.read_u8(a + i).value_or(0);
        u8 cb = m.read_u8(b + i).value_or(0);
        if (ca != cb) {
            m.set_return(static_cast<u64>(static_cast<i64>(
                ca < cb ? -1 : 1)));
            return;
        }
        if (ca == 0) break;
    }
    m.set_return(0);
}

// strncmp(const char* a, const char* b, size_t n) -> int
void msvcrt_strncmp(Marshaler& m) {
    GuestAddr a = m.arg_ptr(0);
    GuestAddr b = m.arg_ptr(1);
    usize n = static_cast<usize>(m.arg(2));
    for (usize i = 0; i < n; ++i) {
        u8 ca = m.read_u8(a + i).value_or(0);
        u8 cb = m.read_u8(b + i).value_or(0);
        if (ca != cb) {
            m.set_return(static_cast<u64>(static_cast<i64>(
                ca < cb ? -1 : 1)));
            return;
        }
        if (ca == 0) break;
    }
    m.set_return(0);
}

// strchr(const char* s, int c) -> char*
void msvcrt_strchr(Marshaler& m) {
    GuestAddr s = m.arg_ptr(0);
    u8 ch = static_cast<u8>(m.arg(1) & 0xFF);
    for (usize i = 0; i < (1u << 24); ++i) {
        u8 c = m.read_u8(s + i).value_or(0);
        if (c == ch) { m.set_return(s + i); return; }
        if (c == 0) break;
    }
    // strchr matches the terminator if ch == 0
    if (ch == 0) {
        // fall through; loop already broke at terminator
    }
    m.set_return(0);
}

// unsigned char* _mbschr(const unsigned char* str, unsigned int c)
// Learn: multibyte strchr; NULL → invalid-parameter + NULL + EINVAL.
// Vitreo's MBCS page is single-byte, so this is strchr with validation.
void msvcrt_mbschr(Marshaler& m, CrtMemoryManager& mem_mgr) {
    constexpr u32 EINVAL_VALUE = 22;
    const GuestAddr s = m.arg_ptr(0);
    const u8 ch = static_cast<u8>(m.arg(1) & 0xFF);
    if (s == 0) {
        mem_mgr.set_errno(EINVAL_VALUE);
        (void)mem_mgr.invalid_parameter();
        m.set_return(0);
        return;
    }
    for (usize i = 0;; ++i) {
        const auto c = m.read_u8(s + static_cast<GuestAddr>(i));
        if (c.is_err()) {
            m.set_return(0);
            return;
        }
        if (c.value() == ch) {
            m.set_return(s + static_cast<GuestAddr>(i));
            return;
        }
        if (c.value() == 0) break;
    }
    m.set_return(0);
}

// unsigned char* _mbsrchr(const unsigned char* str, unsigned int c)
// Learn: the last occurrence of c (the terminator when c is 0); NULL ->
// invalid-parameter + NULL + EINVAL. With msvcrt's single-byte multibyte
// code page it is strrchr on the low byte of c
// (crt_legacy_exports_probe mbsrchr: 0x162 and 0xffffff62 find 'b').
void msvcrt_mbsrchr(Marshaler& m, CrtMemoryManager& mem_mgr) {
    constexpr u32 EINVAL_VALUE = 22;
    const GuestAddr s = m.arg_ptr(0);
    const u8 ch = static_cast<u8>(m.arg(1) & 0xFF);
    if (s == 0) {
        mem_mgr.set_errno(EINVAL_VALUE);
        (void)mem_mgr.invalid_parameter();
        m.set_return(0);
        return;
    }
    GuestAddr last = 0;
    for (usize i = 0;; ++i) {
        const auto c = m.read_u8(s + static_cast<GuestAddr>(i));
        if (c.is_err()) {
            (void)m.raise_access_violation(false, s + static_cast<GuestAddr>(i));
            return;
        }
        if (c.value() == ch) last = s + static_cast<GuestAddr>(i);
        if (c.value() == 0) break;
    }
    m.set_return(last);
}

// unsigned char* _mbsdec(const unsigned char* start, const unsigned char* current)
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/strdec-wcsdec-mbsdec-mbsdec-l
// The character before current, or NULL when current <= start (errno
// untouched); a NULL start or current: the invalid-parameter handler, NULL,
// EINVAL (msvcrt_ioinfo_probe mbsdec rows, x86 = x64). With msvcrt's
// single-byte multibyte code page (no lead bytes, as _mbsrchr) that is
// current - 1.
void msvcrt_mbsdec(Marshaler& m, CrtMemoryManager& mem_mgr) {
    constexpr u32 EINVAL_VALUE = 22;
    const GuestAddr start = m.arg_ptr(0);
    const GuestAddr current = m.arg_ptr(1);
    if (start == 0 || current == 0) {
        mem_mgr.set_errno(EINVAL_VALUE);
        if (!mem_mgr.invalid_parameter()) return;
        m.set_return(0);
        return;
    }
    m.set_return(current > start ? current - 1 : 0);
}

// unsigned char* _mbsinc(const unsigned char* current) (Learn _mbsinc): the
// next character, one byte on in the single-byte model (crt_misc_gimp_probe:
// +1 for 'a' and for 0x81 in the "C" locale, +1 past the terminator). NULL:
// errno EINVAL and NULL; ucrtbase calls the invalid-parameter handler first,
// msvcrt.dll does not.
void msvcrt_mbsinc(Marshaler& m, CrtMemoryManager& mem_mgr) {
    constexpr u32 EINVAL_VALUE = 22;
    const GuestAddr current = m.arg_ptr(0);
    if (current == 0) {
        mem_mgr.set_errno(EINVAL_VALUE);
        if (CrtDllFlavorScope::current() != CrtDllFlavor::Msvcrt && !mem_mgr.invalid_parameter()) return;
        m.set_return(0);
        return;
    }
    m.set_return(current + 1);
}

// unsigned char* _mbsnbcpy(unsigned char* dest, const unsigned char* src,
//                          size_t count) -- strncpy-style byte copy with
// null padding to `count` (Learn _mbsnbcpy; maps to strncpy when !_MBCS).
void msvcrt_mbsnbcpy(Marshaler& m, CrtMemoryManager& mem_mgr) {
    constexpr u32 EINVAL_VALUE = 22;
    const GuestAddr dst = m.arg_ptr(0);
    const GuestAddr src = m.arg_ptr(1);
    const usize count = static_cast<usize>(m.arg(2));
    if (dst == 0 || src == 0) {
        mem_mgr.set_errno(EINVAL_VALUE);
        (void)mem_mgr.invalid_parameter();
        m.set_return(0);
        return;
    }
    usize i = 0;
    for (; i < count; ++i) {
        const auto c = m.read_u8(src + static_cast<GuestAddr>(i));
        const u8 b = c.value_or(0);
        (void)m.write_u8(dst + static_cast<GuestAddr>(i), b);
        if (b == 0) {
            ++i;
            break;
        }
    }
    for (; i < count; ++i) {
        (void)m.write_u8(dst + static_cast<GuestAddr>(i), 0);
    }
    m.set_return(static_cast<u64>(dst));
}

// strrchr(const char* s, int c) -> char*
void msvcrt_strrchr(Marshaler& m) {
    GuestAddr s = m.arg_ptr(0);
    u8 ch = static_cast<u8>(m.arg(1) & 0xFF);
    GuestAddr last = 0;
    for (usize i = 0; i < (1u << 24); ++i) {
        u8 c = m.read_u8(s + i).value_or(0);
        if (c == ch) last = s + i;
        if (c == 0) break;
    }
    m.set_return(last);
}

// strncpy(char* dst, const char* src, size_t n) -> char*
void msvcrt_strncpy(Marshaler& m) {
    GuestAddr dst = m.arg_ptr(0);
    GuestAddr src = m.arg_ptr(1);
    usize n = static_cast<usize>(m.arg(2));
    bool hit_zero = false;
    for (usize i = 0; i < n; ++i) {
        u8 c = hit_zero ? 0 : m.read_u8(src + i).value_or(0);
        if (c == 0) hit_zero = true;
        (void)m.write_u8(dst + i, c);
    }
    m.set_return(dst);
}

// strncat(char* dst, const char* src, size_t n) -> char*
void msvcrt_strncat(Marshaler& m) {
    GuestAddr dst = m.arg_ptr(0);
    GuestAddr src = m.arg_ptr(1);
    usize n = static_cast<usize>(m.arg(2));
    usize end = 0;
    for (; end < (1u << 24); ++end) {
        u8 c = m.read_u8(dst + end).value_or(0);
        if (c == 0) break;
    }
    usize i = 0;
    for (; i < n; ++i) {
        u8 c = m.read_u8(src + i).value_or(0);
        if (c == 0) break;
        (void)m.write_u8(dst + end + i, c);
    }
    (void)m.write_u8(dst + end + i, 0);
    m.set_return(dst);
}

constexpr ExportRow<CrtMemoryManager> kCrtAnsiStringExports[] = {
    row<CrtMemoryManager, msvcrt_strcmp>("strcmp", 0, 0),
    row<CrtMemoryManager, msvcrt_strncmp>("strncmp", 0, 0),
    row<CrtMemoryManager, msvcrt_strchr>("strchr", 0, 0),
    row<CrtMemoryManager, msvcrt_mbschr>("_mbschr", 0, 0),
    row<CrtMemoryManager, msvcrt_mbsrchr>("_mbsrchr", 0, 0),
    row<CrtMemoryManager, msvcrt_mbsdec>("_mbsdec", 0, 0),
    row<CrtMemoryManager, msvcrt_mbsinc>("_mbsinc", 0, 0),
    row<CrtMemoryManager, msvcrt_mbsnbcpy>("_mbsnbcpy", 0, 0),
    row<CrtMemoryManager, msvcrt_strrchr>("strrchr", 0, 0),
    row<CrtMemoryManager, msvcrt_strncpy>("strncpy", 0, 0),
    row<CrtMemoryManager, msvcrt_strncat>("strncat", 0, 0),
};

}  // namespace

void add_crt_ansi_string_exports(DllExports& exports, CrtMemoryManager& mem_mgr) {
    append_rows(exports, kCrtAnsiStringExports, mem_mgr);
}

} // namespace vitreo::winapi::msvcrt
