// SPDX-License-Identifier: LGPL-2.1-only
/// @file crt_wctype_ucrt.cpp
/// @brief UCRT wide classification and UTF-16/32 conversion exports in the
///        "C" locale: wctob, wctype, is_wctype, _iswctype_l, wctrans,
///        towctrans, iswblank, _iswblank_l, _isblank_l, __iswcsym,
///        __iswcsymf, _iswcsym_l, _iswcsymf_l, __iscsym, __iscsymf,
///        __toascii, ___mb_cur_max_l_func, __pwctype_func, c16rtomb,
///        c32rtomb, mbrtoc16, mbrtoc32.
///
/// Every value is the Windows 11 ucrtbase.dll recording of
/// tools/oracle_probe/crt_wctype_probe.c (tests/oracle_data/
/// crt_wctype_probe{,.x86}.expected, x64 and x86 identical):
///   * The wide ctype bits are ucrtbase's 256-entry table (__pwctype_func,
///     reproduced below) for U+0000-U+00FF and GetStringTypeW CT_CTYPE1 above
///     (so they carry C1_DEFINED 0x200); WEOF has none. The *_l forms and
///     is_wctype answer the masked bits, the __*csym* forms 0 or 1.
///   * iswblank / _iswblank_l add U+0009 (_BLANK, 0x40) to the table's blanks;
///     the narrow _isblank_l does not.
///   * The narrow forms (__iscsym, __iscsymf, _isblank_l) read the "C" locale
///     table through the low byte of their argument: ASCII as the wide table,
///     nothing above 0x7F.
///   * wctob: the byte as a signed char for U+0000-U+00FF, EOF with EILSEQ
///     above, EOF without errno for WEOF.
///   * wctype / wctrans: exact, case-sensitive names; towctrans maps ASCII
///     only, with any descriptor but 1 (toupper) lowering.
///   * c16rtomb / c32rtomb / mbrtoc16 / mbrtoc32 are UTF-8 whatever the locale.
///     mbstate_t {u32 _Wchar; u16 _Byte; u16 _State}: a partial sequence keeps
///     the bits so far in _Wchar, its total length in _Byte and the bytes
///     still needed in _State; c16rtomb keeps a high surrogate as its
///     supplementary base (0x10000 + (hi - 0xD800) << 10) in _Wchar. Overlong
///     forms, surrogates, code points above U+10FFFF, stray continuation bytes
///     and 0xF8-0xFF are EILSEQ (and reset the state).

#include "winapi/msvcrt/text/crt_string_registration_internal.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <mutex>
#include <string>

namespace vitreo::winapi::inline msvcrt {

namespace {

constexpr u32 kEILSEQ = 42;
constexpr u16 kWEOF = 0xFFFF;
constexpr u16 kBlank = 0x40;
constexpr u16 kAlnum = 0x107, kAlpha = 0x103;

/// ucrtbase's wide ctype table (__pwctype_func), recorded.
constexpr u16 kWideTable[256] = {
    0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x028, 0x028, 0x028, 0x028, 0x028, 0x020, 0x020, 
    0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 
    0x048, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 
    0x084, 0x084, 0x084, 0x084, 0x084, 0x084, 0x084, 0x084, 0x084, 0x084, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 
    0x010, 0x181, 0x181, 0x181, 0x181, 0x181, 0x181, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 
    0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x010, 0x010, 0x010, 0x010, 0x010, 
    0x010, 0x182, 0x182, 0x182, 0x182, 0x182, 0x182, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 
    0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x010, 0x010, 0x010, 0x010, 0x020, 
    0x020, 0x020, 0x020, 0x020, 0x020, 0x028, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 
    0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 0x020, 
    0x008, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 0x010, 0x112, 0x010, 0x010, 0x030, 0x010, 0x010, 
    0x010, 0x010, 0x014, 0x014, 0x010, 0x112, 0x010, 0x010, 0x010, 0x014, 0x112, 0x010, 0x010, 0x010, 0x010, 0x010, 
    0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 
    0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x010, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x102, 
    0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 
    0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x010, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 0x102, 
};

u16 wide_bits(u32 c) noexcept {
    c &= 0xFFFF;
    if (c < 256) return kWideTable[c];
    if (c == kWEOF) return 0;
    return codepage::ctype1_flags(static_cast<u16>(c));
}

/// The narrow "C" locale table through the argument's low byte.
u16 narrow_bits(i32 c) noexcept {
    const u32 b = static_cast<u32>(c) & 0xFFu;
    return b < 0x80 ? kWideTable[b] : 0;
}

u64 size_t_return(Marshaler& m, i64 v) {
    return m.cpu_is_64bit() ? static_cast<u64>(v) : static_cast<u32>(static_cast<i32>(v));
}

// --- mbstate_t ---------------------------------------------------------------------

struct State {
    u32 wchar = 0;
    u16 byte = 0;
    u16 state = 0;
};

/// The caller's mbstate_t, or the function's own internal one for NULL.
struct StateRef {
    Marshaler& m;
    GuestAddr at;
    State* internal;
    State load() const {
        if (at == 0) return *internal;
        State s;
        s.wchar = m.read_u32(at).value_or(0);
        s.byte = m.read_u16(at + 4).value_or(0);
        s.state = m.read_u16(at + 6).value_or(0);
        return s;
    }
    void store(const State& s) const {
        if (at == 0) {
            *internal = s;
            return;
        }
        (void)m.write_u32(at, s.wchar);
        (void)m.write_u16(at + 4, s.byte);
        (void)m.write_u16(at + 6, s.state);
    }
};

std::mutex g_state_mutex;
State g_mbrtoc16_state, g_mbrtoc32_state, g_c16rtomb_state, g_c32rtomb_state;

/// A pending low surrogate in mbrtoc16's state (handed out as (size_t)-3).
constexpr u16 kPendingLow = 0xFFFF;

usize utf8_encode(u32 cp, u8 out[4]) {
    if (cp < 0x80) {
        out[0] = static_cast<u8>(cp);
        return 1;
    }
    if (cp < 0x800) {
        out[0] = static_cast<u8>(0xC0 | (cp >> 6));
        out[1] = static_cast<u8>(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = static_cast<u8>(0xE0 | (cp >> 12));
        out[1] = static_cast<u8>(0x80 | ((cp >> 6) & 0x3F));
        out[2] = static_cast<u8>(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = static_cast<u8>(0xF0 | (cp >> 18));
    out[1] = static_cast<u8>(0x80 | ((cp >> 12) & 0x3F));
    out[2] = static_cast<u8>(0x80 | ((cp >> 6) & 0x3F));
    out[3] = static_cast<u8>(0x80 | (cp & 0x3F));
    return 4;
}

enum class Decode { Done, Partial, Invalid };

/// Feed bytes of @p s (at most @p n) into @p st. On Done, @p cp holds the
/// code point and @p used the bytes taken from this call.
Decode utf8_decode(Marshaler& m, GuestAddr s, usize n, State& st, u32& cp, usize& used) {
    used = 0;
    while (used < n) {
        const auto rb = m.read_u8(s + used);
        if (rb.is_err()) return Decode::Invalid;
        const u8 b = rb.value();
        ++used;
        if (st.state == 0) {
            if (b < 0x80) {
                cp = b;
                return Decode::Done;
            }
            u16 len = 0;
            u32 bits = 0;
            if ((b & 0xE0) == 0xC0) { len = 2; bits = b & 0x1F; }
            else if ((b & 0xF0) == 0xE0) { len = 3; bits = b & 0x0F; }
            else if ((b & 0xF8) == 0xF0) { len = 4; bits = b & 0x07; }
            else return Decode::Invalid;
            st = State{bits, len, static_cast<u16>(len - 1)};
            continue;
        }
        if ((b & 0xC0) != 0x80) return Decode::Invalid;
        st.wchar = (st.wchar << 6) | (b & 0x3F);
        if (--st.state != 0) continue;
        cp = st.wchar;
        const u16 len = st.byte;
        st = State{};
        const bool overlong = (len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000);
        if (overlong || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return Decode::Invalid;
        return Decode::Done;
    }
    return Decode::Partial;
}

/// mbrtoc16 / mbrtoc32 (size_t f(charNN_t* pc, const char* s, size_t n, mbstate_t* ps)).
void mbrtoc(Marshaler& m, CrtMemoryManager& mem, bool utf16) {
    const GuestAddr pc = m.arg_ptr(0);
    GuestAddr s = m.arg_ptr(1);
    usize n = static_cast<usize>(m.arg(2));
    std::lock_guard lock(g_state_mutex);
    const StateRef ref{m, m.arg_ptr(3), utf16 ? &g_mbrtoc16_state : &g_mbrtoc32_state};
    State st = ref.load();
    if (utf16 && st.byte == kPendingLow) {
        if (pc != 0) (void)m.write_u16(pc, static_cast<u16>(st.wchar));
        ref.store(State{});
        m.set_return(size_t_return(m, -3));
        return;
    }
    bool null_text = false;
    if (s == 0) {  // as mbrtoc(NULL, "", 1, ps)
        null_text = true;
        n = 1;
    }
    if (n == 0) {
        m.set_return(size_t_return(m, -2));
        return;
    }
    u32 cp = 0;
    usize used = 0;
    Decode d = Decode::Done;
    if (null_text) {
        st = State{};
    } else {
        d = utf8_decode(m, s, n, st, cp, used);
    }
    if (d == Decode::Invalid) {
        ref.store(State{});
        mem.set_errno(kEILSEQ);
        m.set_return(size_t_return(m, -1));
        return;
    }
    if (d == Decode::Partial) {
        ref.store(st);
        m.set_return(size_t_return(m, -2));
        return;
    }

    if (utf16) {
        if (cp >= 0x10000) {
            const u32 v = cp - 0x10000;
            if (pc != 0) (void)m.write_u16(pc, static_cast<u16>(0xD800 + (v >> 10)));
            ref.store(State{0xDC00 + (v & 0x3FF), kPendingLow, 0});
        } else {
            if (pc != 0 && !null_text) (void)m.write_u16(pc, static_cast<u16>(cp));
            ref.store(State{});
        }
    } else {
        if (pc != 0 && !null_text) (void)m.write_u32(pc, cp);
        ref.store(State{});
    }
    m.set_return(size_t_return(m, cp == 0 ? 0 : static_cast<i64>(used)));
}

void write_bytes(Marshaler& m, GuestAddr s, const u8* b, usize n) {
    for (usize i = 0; i < n; ++i) (void)m.write_u8(s + i, b[i]);
}

/// c32rtomb(char* s, char32_t c32, mbstate_t* ps)
void crt_c32rtomb(Marshaler& m, CrtMemoryManager& mem) {
    const GuestAddr s = m.arg_ptr(0);
    const u32 c = s == 0 ? 0 : static_cast<u32>(m.arg(1));
    std::lock_guard lock(g_state_mutex);
    const StateRef ref{m, m.arg_ptr(2), &g_c32rtomb_state};
    ref.store(State{});
    if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) {
        mem.set_errno(kEILSEQ);
        m.set_return(size_t_return(m, -1));
        return;
    }
    u8 out[4];
    const usize n = utf8_encode(c, out);
    if (s != 0) write_bytes(m, s, out, n);
    m.set_return(size_t_return(m, static_cast<i64>(n)));
}

/// c16rtomb(char* s, char16_t c16, mbstate_t* ps)
void crt_c16rtomb(Marshaler& m, CrtMemoryManager& mem) {
    const GuestAddr s = m.arg_ptr(0);
    const u16 c = s == 0 ? 0 : static_cast<u16>(m.arg(1));
    std::lock_guard lock(g_state_mutex);
    const StateRef ref{m, m.arg_ptr(2), &g_c16rtomb_state};
    const State st = ref.load();
    const auto fail = [&] {
        ref.store(State{});
        mem.set_errno(kEILSEQ);
        m.set_return(size_t_return(m, -1));
    };
    u32 cp = c;
    if (st.wchar != 0) {  // a high surrogate is waiting
        if (c < 0xDC00 || c > 0xDFFF) return fail();
        cp = st.wchar + (c - 0xDC00u);
    } else if (c >= 0xD800 && c <= 0xDBFF) {
        ref.store(State{0x10000u + ((c - 0xD800u) << 10), 0, 0});
        m.set_return(0);
        return;
    } else if (c >= 0xDC00 && c <= 0xDFFF) {
        return fail();
    }
    ref.store(State{});
    u8 out[4];
    const usize n = utf8_encode(cp, out);
    if (s != 0) write_bytes(m, s, out, n);
    m.set_return(size_t_return(m, static_cast<i64>(n)));
}

void crt_mbrtoc16(Marshaler& m, CrtMemoryManager& mem) { mbrtoc(m, mem, true); }
void crt_mbrtoc32(Marshaler& m, CrtMemoryManager& mem) { mbrtoc(m, mem, false); }

// --- classification ------------------------------------------------------------------

std::string read_name(Marshaler& m, GuestAddr at) {
    std::string out;
    if (at == 0) return out;
    for (usize i = 0; i < 64; ++i) {
        const auto b = m.read_u8(at + i);
        if (b.is_err() || b.value() == 0) break;
        out.push_back(static_cast<char>(b.value()));
    }
    return out;
}

// int wctob(wint_t c)
void crt_wctob(Marshaler& m, CrtMemoryManager& mem) {
    const u16 c = static_cast<u16>(m.arg(0));
    if (c == kWEOF) {
        m.set_return(static_cast<u32>(-1));
        return;
    }
    if (c > 0xFF) {
        mem.set_errno(kEILSEQ);
        m.set_return(static_cast<u32>(-1));
        return;
    }
    m.set_return(static_cast<u32>(static_cast<i32>(static_cast<i8>(c))));
}

// wctype_t wctype(const char* property)
void crt_wctype(Marshaler& m) {
    static const std::pair<const char*, u16> kNames[] = {
        {"alnum", 0x107}, {"alpha", 0x103}, {"blank", 0x40}, {"cntrl", 0x20},
        {"digit", 0x04},  {"graph", 0x117}, {"lower", 0x02}, {"print", 0x157},
        {"punct", 0x10},  {"space", 0x08},  {"upper", 0x01}, {"xdigit", 0x80}};
    const std::string name = read_name(m, m.arg_ptr(0));
    u16 desc = 0;
    for (const auto& [n, d] : kNames) {
        if (name == n) desc = d;
    }
    m.set_return(desc);
}

// int is_wctype(wint_t c, wctype_t desc) / _iswctype_l(c, desc, locale)
void crt_iswctype_masked(Marshaler& m) {
    m.set_return(static_cast<u32>(wide_bits(static_cast<u32>(m.arg(0))) & static_cast<u16>(m.arg(1))));
}

// wctrans_t wctrans(const char* property)
void crt_wctrans(Marshaler& m) {
    const std::string name = read_name(m, m.arg_ptr(0));
    m.set_return(name == "tolower" ? 2u : name == "toupper" ? 1u : 0u);
}

// wint_t towctrans(wint_t c, wctrans_t desc): ASCII case mapping in "C".
void crt_towctrans(Marshaler& m) {
    const u16 c = static_cast<u16>(m.arg(0));
    const u16 desc = static_cast<u16>(m.arg(1));
    u16 r = c;
    if (desc == 1) {
        if (c >= 'a' && c <= 'z') r = static_cast<u16>(c - 32);
    } else if (c >= 'A' && c <= 'Z') {
        r = static_cast<u16>(c + 32);
    }
    m.set_return(r);
}

// int iswblank(wint_t c) / _iswblank_l(c, locale)
void crt_iswblank(Marshaler& m) {
    const u16 c = static_cast<u16>(m.arg(0));
    m.set_return(c == '\t' ? kBlank : static_cast<u32>(wide_bits(c) & kBlank));
}

// int _isblank_l(int c, _locale_t locale)
void crt_isblank_l(Marshaler& m) {
    const i32 c = static_cast<i32>(m.arg(0));
    m.set_return(c < 0 ? 0u : static_cast<u32>(narrow_bits(c) & kBlank));
}

// int __iswcsym(wint_t c) / _iswcsym_l(c, locale): alphanumeric or '_'.
void crt_iswcsym(Marshaler& m) {
    const u16 c = static_cast<u16>(m.arg(0));
    m.set_return(c == '_' || (wide_bits(c) & kAlnum) != 0 ? 1u : 0u);
}

// int __iswcsymf(wint_t c) / _iswcsymf_l(c, locale): alphabetic or '_'.
void crt_iswcsymf(Marshaler& m) {
    const u16 c = static_cast<u16>(m.arg(0));
    m.set_return(c == '_' || (wide_bits(c) & kAlpha) != 0 ? 1u : 0u);
}

// int __iscsym(int c) / __iscsymf(int c)
void crt_iscsym(Marshaler& m) {
    const i32 c = static_cast<i32>(m.arg(0));
    m.set_return((c & 0xFF) == '_' || (narrow_bits(c) & kAlnum) != 0 ? 1u : 0u);
}
void crt_iscsymf(Marshaler& m) {
    const i32 c = static_cast<i32>(m.arg(0));
    m.set_return((c & 0xFF) == '_' || (narrow_bits(c) & kAlpha) != 0 ? 1u : 0u);
}

// int __toascii(int c)
void crt_toascii(Marshaler& m) { m.set_return(static_cast<u32>(m.arg(0)) & 0x7Fu); }

// int ___mb_cur_max_l_func(_locale_t): Vitreo's locales are "C" (one byte).
void crt_mb_cur_max_l(Marshaler& m) { m.set_return(1u); }

// const unsigned short* __pwctype_func(void): a guest copy of the table.
void crt_pwctype_func(Marshaler& m, CrtMemoryManager& mem) {
    static std::mutex mutex;
    static GuestAddr table = 0;
    std::lock_guard lock(mutex);
    if (table == 0) {
        const GuestAddr at = mem.crt_malloc(sizeof(kWideTable));
        if (at != 0) {
            for (usize i = 0; i < 256; ++i) (void)m.write_u16(at + i * 2, kWideTable[i]);
            table = at;
        }
    }
    m.set_return(table);
}

constexpr ExportRow<CrtMemoryManager> kUcrtWideCtypeExports[] = {
    row<CrtMemoryManager, crt_wctob>("wctob", 0, 0),
    row<CrtMemoryManager, crt_c16rtomb>("c16rtomb", 0, 0),
    row<CrtMemoryManager, crt_c32rtomb>("c32rtomb", 0, 0),
    row<CrtMemoryManager, crt_mbrtoc16>("mbrtoc16", 0, 0),
    row<CrtMemoryManager, crt_mbrtoc32>("mbrtoc32", 0, 0),
    row<CrtMemoryManager, crt_pwctype_func>("__pwctype_func", 0, 0),
};

constexpr ExportRow<void> kUcrtWideCtypePlainExports[] = {
    row<void, crt_wctype>("wctype", 0, 0),
    row<void, crt_iswctype_masked>("is_wctype", 0, 0),
    row<void, crt_iswctype_masked>("_iswctype_l", 0, 0),
    row<void, crt_wctrans>("wctrans", 0, 0),
    row<void, crt_towctrans>("towctrans", 0, 0),
    row<void, crt_iswblank>("iswblank", 0, 0),
    row<void, crt_iswblank>("_iswblank_l", 0, 0),
    row<void, crt_isblank_l>("_isblank_l", 0, 0),
    row<void, crt_iswcsym>("__iswcsym", 0, 0),
    row<void, crt_iswcsymf>("__iswcsymf", 0, 0),
    row<void, crt_iswcsym>("_iswcsym_l", 0, 0),
    row<void, crt_iswcsymf>("_iswcsymf_l", 0, 0),
    row<void, crt_iscsym>("__iscsym", 0, 0),
    row<void, crt_iscsymf>("__iscsymf", 0, 0),
    row<void, crt_toascii>("__toascii", 0, 0),
    row<void, crt_mb_cur_max_l>("___mb_cur_max_l_func", 0, 0),
};

}  // namespace

void add_crt_ucrt_wide_ctype_exports(DllExports& exports, CrtMemoryManager& mem_mgr) {
    append_rows(exports, kUcrtWideCtypeExports, mem_mgr);
    append_rows(exports, kUcrtWideCtypePlainExports);
}

} // namespace vitreo::winapi::msvcrt
