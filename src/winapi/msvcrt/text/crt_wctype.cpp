// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_wctype.cpp
/// @brief Wide-character classification, and the wide ctype exports built on it
///        (iswalpha, iswspace, towlower, ...).
///
/// Split out of crt_string_registration.cpp. win_iswxdigit and win_wctype_bits
/// are declared in crt_wctype_internal.hpp because the strtol parser, iswxdigit
/// and iswctype (in sibling files) use them.

#include "winapi/msvcrt/text/crt_wctype_internal.hpp"
#include "winapi/msvcrt/text/crt_string_registration_internal.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include <xlocale.h>
#include <locale.h>
#include <cwctype>
#include <cwchar>

namespace vitreo::winapi::inline msvcrt {

namespace {

// ---------------------------------------------------------------------------
// Wide character classification, measured against real Windows.
//
// Three separate behaviours, and they do not come from one locale:
//
//   * CLASSIFICATION is Unicode-aware regardless of the CRT locale. The host's
//     iswalpha in the "C" locale answers 0 for every non-ASCII character, so
//     delegating to it made E-acute, sharp-s and Greek Alpha all non-alpha.
//     A persistent UTF-8 locale reproduces Windows exactly here.
//   * CASE MAPPING is ASCII-only. Windows leaves E-acute, Greek Alpha and
//     fullwidth A unchanged; a UTF-8 locale would map all three, so the host
//     cannot be used for this half.
//   * iswxdigit is its own rule: ASCII hex digits plus their FULLWIDTH forms,
//     but not other scripts' digits. Windows accepts U+FF21 and rejects the
//     Arabic-Indic zero U+0660, which no single locale setting reproduces.
// ---------------------------------------------------------------------------
[[nodiscard]] locale_t unicode_ctype_locale() noexcept {
    static locale_t loc = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", (locale_t)0);
    return loc;
}

} // namespace

[[nodiscard]] bool win_iswxdigit(u32 c) noexcept {
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'))
        return true;
    return (c >= 0xFF10 && c <= 0xFF19) ||   // fullwidth 0-9
           (c >= 0xFF21 && c <= 0xFF26) ||   // fullwidth A-F
           (c >= 0xFF41 && c <= 0xFF46);     // fullwidth a-f
}

namespace {

[[nodiscard]] u32 win_towlower(u32 c) noexcept {
    return (c >= 'A' && c <= 'Z') ? c + 32u : c;
}
[[nodiscard]] u32 win_towupper(u32 c) noexcept {
    return (c >= 'a' && c <= 'z') ? c - 32u : c;
}

} // namespace

/// The MSVC ctype property bits for a wide character.
///
///   _UPPER 0x01  _LOWER 0x02  _DIGIT 0x04  _SPACE 0x08  _PUNCT 0x10
///   _CONTROL 0x20  _BLANK 0x40  _HEX 0x80  _ALPHA 0x100
///
/// iswctype(c, desc) is a bitwise AND against these, which is how mingw
/// implements iswalpha/iswdigit/iswspace/iswxdigit -- they are macros over
/// iswctype, so this one function decides all of them.
[[nodiscard]] u32 win_wctype_bits(u32 c) noexcept {
    const locale_t loc = unicode_ctype_locale();
    u32 b = 0;
    if (loc != nullptr) {
        if (iswupper_l(c, loc)) b |= 0x01u;
        if (iswlower_l(c, loc)) b |= 0x02u;
        if (iswdigit_l(c, loc)) b |= 0x04u;
        if (iswspace_l(c, loc)) b |= 0x08u;
        if (iswpunct_l(c, loc)) b |= 0x10u;
        if (iswcntrl_l(c, loc)) b |= 0x20u;
        if (iswalpha_l(c, loc)) b |= 0x100u;
    } else {
        // No UTF-8 locale available: fall back to ASCII rather than
        // classifying everything as nothing.
        if (c < 0x80) {
            if (c >= 'A' && c <= 'Z') b |= 0x01u | 0x100u;
            if (c >= 'a' && c <= 'z') b |= 0x02u | 0x100u;
            if (c >= '0' && c <= '9') b |= 0x04u;
            if (c == ' ' || (c >= 0x09 && c <= 0x0D)) b |= 0x08u;
            if (c < 0x20 || c == 0x7F) b |= 0x20u;
        }
    }
    if (c == ' ' || c == '\t') b |= 0x40u;
    if (win_iswxdigit(c)) b |= 0x80u;
    return b;
}

namespace {

// ---------------------------------------------------------------------
// Wide ctype helpers.
// ---------------------------------------------------------------------
// Windows `wint_t` is `unsigned short`. On x64 the high 16 bits of the
// argument register are undefined after a 16-bit move, so classify only
// the low 16 bits (Learn iswctype / wint_t).
wint_t arg_wint(Marshaler& m) {
    return static_cast<wint_t>(static_cast<u16>(m.arg(0) & 0xFFFFu));
}

// _iswalpha_l ... _iswxdigit_l (wint_t c, _locale_t): Windows wide
// classification does not depend on the locale (the "C" locale is the only
// one here anyway). Measured (ucrt_gimp_probe "_isw*_l"): the result is the
// ctype bits under the macro's mask (_ALPHA = 0x103, _PRINT = 0x157, ...),
// equal to the non-_l function; of the blanks only U+0020 carries _BLANK.
template <u32 Mask>
void crt_iswctype_l(Marshaler& m) {
    const u32 c = static_cast<u16>(m.arg(0) & 0xFFFFu);
    if (c == 0xFFFFu) {  // WEOF
        m.set_return(0u);
        return;
    }
    u32 bits = win_wctype_bits(c) & ~0x40u;
    if (c == 0x20) bits |= 0x40u;
    m.set_return(bits & Mask);
}

void crt_iswspace(Marshaler& m) {
    m.set_return(iswspace_l(arg_wint(m), unicode_ctype_locale()) ? 1 : 0);
}

void crt_iswalpha(Marshaler& m) {
    m.set_return(iswalpha_l(arg_wint(m), unicode_ctype_locale()) ? 1 : 0);
}

// int iswascii(wint_t c) -- Microsoft extension, true for U+0000..U+007F.
// Purely a range test: it does not consult the locale, so it must not go
// through iswctype.
void crt_iswascii(Marshaler& m) {
    const u16 c = static_cast<u16>(m.arg(0) & 0xFFFFu);
    m.set_return(c <= 0x7Fu ? 1u : 0u);
}

void crt_iswdigit(Marshaler& m) {
    m.set_return(iswdigit_l(arg_wint(m), unicode_ctype_locale()) ? 1 : 0);
}

void crt_iswalnum(Marshaler& m) {
    m.set_return(iswalnum_l(arg_wint(m), unicode_ctype_locale()) ? 1 : 0);
}

void crt_iswlower(Marshaler& m) {
    m.set_return(iswlower_l(arg_wint(m), unicode_ctype_locale()) ? 1 : 0);
}

void crt_iswupper(Marshaler& m) {
    m.set_return(iswupper_l(arg_wint(m), unicode_ctype_locale()) ? 1 : 0);
}

void crt_iswcntrl(Marshaler& m) {
    m.set_return(iswcntrl_l(arg_wint(m), unicode_ctype_locale()) ? 1 : 0);
}

void crt_iswpunct(Marshaler& m) {
    m.set_return(iswpunct_l(arg_wint(m), unicode_ctype_locale()) ? 1 : 0);
}

// iswgraph is "printable and not a space"; iswprint is "printable",
// which includes the space. Both are separate msvcrt exports rather than
// iswctype macros, so neither is covered by win_wctype_bits.
void crt_iswgraph(Marshaler& m) {
    m.set_return(iswgraph_l(arg_wint(m), unicode_ctype_locale()) ? 1 : 0);
}

void crt_iswprint(Marshaler& m) {
    m.set_return(iswprint_l(arg_wint(m), unicode_ctype_locale()) ? 1 : 0);
}

void crt_towlower(Marshaler& m) {
    m.set_return(win_towlower(static_cast<u32>(arg_wint(m))));
}

void crt_towupper(Marshaler& m) {
    m.set_return(win_towupper(static_cast<u32>(arg_wint(m))));
}

constexpr ExportRow<void> kWideCtypeExports[] = {
    row<void, crt_iswspace>("iswspace", 0, 0),
    row<void, crt_iswctype_l<0x103u>>("_iswalpha_l", 0, 0),
    row<void, crt_iswctype_l<0x020u>>("_iswcntrl_l", 0, 0),
    row<void, crt_iswctype_l<0x004u>>("_iswdigit_l", 0, 0),
    row<void, crt_iswctype_l<0x002u>>("_iswlower_l", 0, 0),
    row<void, crt_iswctype_l<0x157u>>("_iswprint_l", 0, 0),
    row<void, crt_iswctype_l<0x010u>>("_iswpunct_l", 0, 0),
    row<void, crt_iswctype_l<0x008u>>("_iswspace_l", 0, 0),
    row<void, crt_iswctype_l<0x001u>>("_iswupper_l", 0, 0),
    row<void, crt_iswctype_l<0x080u>>("_iswxdigit_l", 0, 0),
    row<void, crt_iswalpha>("iswalpha", 0, 0),
    row<void, crt_iswascii>("iswascii", 0, 0),
    row<void, crt_iswdigit>("iswdigit", 0, 0),
    row<void, crt_iswalnum>("iswalnum", 0, 0),
    row<void, crt_iswlower>("iswlower", 0, 0),
    row<void, crt_iswupper>("iswupper", 0, 0),
    row<void, crt_iswcntrl>("iswcntrl", 0, 0),
    row<void, crt_iswpunct>("iswpunct", 0, 0),
    row<void, crt_iswgraph>("iswgraph", 0, 0),
    row<void, crt_iswprint>("iswprint", 0, 0),
    row<void, crt_towlower>("towlower", 0, 0),
    row<void, crt_towupper>("towupper", 0, 0),
};

}  // namespace

void add_crt_wide_ctype_exports(DllExports& exports) {
    append_rows(exports, kWideCtypeExports);
}


} // namespace vitreo::winapi::msvcrt
