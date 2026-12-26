#pragma once
/// @file ntdll_crt.hpp
/// @brief ntdll.dll's own C runtime: the ~185 (x64) / ~205 (x86) CRT exports
///        of System32\ntdll.dll and SysWOW64\ntdll.dll.
///
/// Contract source: real Windows 10.0.26200, measured by
/// tests/winapi/ntdll/oracle/ntdll_crt_probe.c (x86 and x64 .expected).
///
/// ntdll's CRT is not msvcrt's. What the probe measured and this code
/// reproduces:
///  * errno lives in the TEB at TlsSlots[16] (TEB+0xE50 x86, TEB+0x1500 x64);
///    ntdll's _errno returns that address. It is independent of msvcrt's.
///    The integer parsers (strtol family, _atoi64, _wtoi64) and the math
///    functions set it; nothing else does.
///  * The _s functions never fail fast and never call an invalid-parameter
///    handler: they return EINVAL / ERANGE / STRUNCATE (and the output rules
///    of the UCRT templates) without touching errno.
///  * Character classification is ASCII only for char and Latin-1 only for
///    wchar_t; tolower/_strlwr/_stricmp and the wide case-insensitive
///    functions fold ASCII only; toupper is RtlUpperChar (the ANSI code page);
///    towupper is the full Unicode upcase table, towlower Latin-1 only.
///  * printf has no floating point (the conversion character is printed and
///    no argument is consumed), no %n, and supports %Z / %wZ (ANSI_STRING /
///    UNICODE_STRING); scanf has no floating point either.
///  * mbstowcs / wcstombs convert through the ANSI code page.
///  * NULL pointers are dereferenced: the caller takes the access violation.
///
/// Not implemented here (left to the missing-export path): the x86 SEH4
/// internals _except_handler4_common / _local_unwind4, and vDbgPrintEx /
/// vDbgPrintExWithPrefix. Logged UNIMPLEMENTED divergences: x86 sin/cos/tan
/// for |x| >= 2^63 (Windows' own reduction), longjmp with jmp_buf.Frame != 0
/// (no RtlUnwindEx of the frames in between), and cross-width %S/%C stores
/// in sscanf_s/swscanf_s (Windows stores uninitialized units).

#include "winapi/core/thunk_registry.hpp"

#include <vitreo/common.hpp>

#include <functional>

namespace vitreo::winapi::ntdll_crt {

/// TEB offset of ntdll's errno cell (TEB.TlsSlots[16]); measured: the address
/// _errno returns minus NtCurrentTeb().
inline constexpr u32 kErrnoTebOffset32 = 0xE50;
inline constexpr u32 kErrnoTebOffset64 = 0x1500;

struct Services {
    /// Calls a guest __cdecl function (qsort/bsearch comparators). Required
    /// for the comparator-taking exports.
    std::function<u64(GuestAddr function, const u64* args, usize count)> call_guest;
};

/// Appends every ntdll CRT export of the guest's bitness to @p exports (names
/// only; Vitreo's ntdll applies no Windows ordinals).
void add_ntdll_crt_exports(DllExports& exports, bool guest_is_64bit, Services services);

namespace detail {
// The families, one per translation unit (ntdll_crt*.cpp).
void add_string_exports(DllExports& exports, bool is64, const Services& services);
void add_format_exports(DllExports& exports, bool is64);
void add_math_exports(DllExports& exports, bool is64);
}  // namespace detail

}  // namespace vitreo::winapi::ntdll_crt
