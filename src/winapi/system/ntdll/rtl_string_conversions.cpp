// SPDX-License-Identifier: LGPL-2.1-only

/// @file rtl_string_conversions.cpp
/// @brief ntdll's Rtl code-page conversions: the ANSI / OEM / console / UTF-8
///        / caller-table (CPTABLEINFO) translations, their size queries, the
///        counted-string wrappers that allocate on the process heap, and
///        RtlIsTextUnicode.
///
/// The ANSI and OEM code pages are the process's (GetACP / GetOEMCP) and
/// convert through kernel32's measured code-page machinery
/// (locale/codepage_convert.hpp), the same tables MultiByteToWideChar and
/// WideCharToMultiByte use (no best-fit suppression, '?' default).
///
/// Behaviour Learn leaves open is measured (rtl_strings_internal.hpp); the
/// comment above each routine names the probe lines. Two measured facts that
/// documentation alone would not suggest:
///  * RtlUnicodeToOemN, RtlUnicodeStringToOemString and
///    RtlUnicodeStringToCountedOemString encode with the ANSI table (probe
///    detail "UToOemN": U+00C7 -> 0xC7, U+2591 -> 0xA6 under ACP 1252 /
///    OEMCP 437), while the RtlUpcase*Oem* forms and every OEM decode use
///    the OEM table (U+00C7 -> 0x80, 0x80 -> U+00C7).
///  * Only RtlUnicodeStringToAnsiString truncates into a short caller buffer;
///    every other wrapper returns STATUS_BUFFER_OVERFLOW untouched.

#include "winapi/system/ntdll/rtl_strings_internal.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "vitreo/case_fold.hpp"

#include <algorithm>
#include <cstdlib>

namespace vitreo::winapi::rtl_str {

namespace {

enum class Table { Ansi, Oem };

u32 code_page_of(Table t) { return t == Table::Ansi ? codepage::kCpAcp : codepage::kCpOemcp; }

bool single_byte(Table t) {
    codepage::CpInfo info;
    return codepage::code_page_info(codepage::resolve_pseudo(code_page_of(t)), info) &&
           info.max_char_size == 1;
}

/// Decode bytes through a code page table (each byte of a single-byte page is
/// one unit).
std::vector<u16> decode(Table t, const std::vector<u8>& bytes) {
    std::vector<u16> out;
    if (bytes.empty()) return out;
    out.resize(bytes.size());
    const auto r = codepage::multi_byte_to_wide(code_page_of(t), 0, bytes.data(), bytes.size(),
                                                out.data(), out.size());
    out.resize(r.ok() ? r.count : r.written);
    return out;
}

/// One character (a unit or a surrogate pair) to bytes; `unmapped` is set
/// when the default character stood in for something other than '?'.
struct Encoded { u8 bytes[8]; u32 count; bool unmapped; };
Encoded encode_char(Table t, const u16* units, usize n) {
    Encoded e{};
    const auto r = codepage::wide_to_multi_byte(code_page_of(t), 0, units, n, e.bytes, sizeof e.bytes,
                                                nullptr, true);
    e.count = r.ok() ? r.count : 0;
    e.unmapped = r.used_default && !(n == 1 && units[0] == '?');
    return e;
}

usize char_units(const std::vector<u16>& u, usize i) {
    return (u[i] >= 0xD800 && u[i] < 0xDC00 && i + 1 < u.size() && u[i + 1] >= 0xDC00 && u[i + 1] < 0xE000) ? 2 : 1;
}

/// Encode units into at most `cap` bytes (whole characters only).
struct EncodedRun { std::vector<u8> bytes; bool truncated = false; bool unmapped = false; };
EncodedRun encode(Table t, const std::vector<u16>& units, bool to_upper, u64 cap) {
    EncodedRun run;
    for (usize i = 0; i < units.size();) {
        const usize n = char_units(units, i);
        u16 c[2] = {units[i], n == 2 ? units[i + 1] : u16{0}};
        if (to_upper && n == 1) c[0] = rtl_upcase(c[0]);
        const Encoded e = encode_char(t, c, n);
        if (run.bytes.size() + e.count > cap) { run.truncated = true; break; }
        run.bytes.insert(run.bytes.end(), e.bytes, e.bytes + e.count);
        run.unmapped |= e.unmapped;
        i += n;
    }
    return run;
}

// -----------------------------------------------------------------------------
// UTF-8 (RtlUTF8ToUnicodeN's measured decoding, RtlUnicodeToUTF8N's encoding)
// -----------------------------------------------------------------------------

/// UTF-8 to UTF-16 with RtlUTF8ToUnicodeN's replacement rules
/// (tools/oracle_probe/rtl_utf8_probe.c, implemented in ntdll.cpp): an
/// invalid lead, a missing continuation or an out-of-range second byte
/// becomes U+FFFD.
std::vector<u16> decode_utf8(const std::vector<u8>& s) {
    std::vector<u16> out;
    usize pos = 0;
    while (pos < s.size()) {
        const u8 lead = s[pos++];
        u32 code = lead;
        unsigned following = 0;
        bool valid = true;
        if (lead >= 0xc2 && lead <= 0xdf) { code = lead & 0x1f; following = 1; }
        else if (lead >= 0xe0 && lead <= 0xef) { code = lead & 0x0f; following = 2; }
        else if (lead >= 0xf0 && lead <= 0xf4) { code = lead & 0x07; following = 3; }
        else if (lead >= 0x80) valid = false;
        for (unsigned i = 0; valid && i < following; ++i) {
            if (pos == s.size()) { valid = false; break; }
            const u8 byte = s[pos];
            if ((byte & 0xc0) != 0x80) { valid = false; break; }
            ++pos;
            if (i == 0 && ((lead == 0xe0 && byte < 0xa0) || (lead == 0xed && byte >= 0xa0) ||
                           (lead == 0xf0 && byte < 0x90) || (lead == 0xf4 && byte >= 0x90))) {
                valid = false; break;
            }
            code = (code << 6) | (byte & 0x3f);
        }
        if (!valid) code = 0xfffd;
        if (code > 0xffff) {
            code -= 0x10000;
            out.push_back(static_cast<u16>(0xd800 + (code >> 10)));
            out.push_back(static_cast<u16>(0xdc00 + (code & 0x3ff)));
        } else {
            out.push_back(static_cast<u16>(code));
        }
    }
    return out;
}

/// UTF-16 to UTF-8 into at most `cap` bytes, whole sequences only. probe
/// "UToUTF8N": an unpaired surrogate becomes EF BF BD and sets
/// STATUS_SOME_NOT_MAPPED.
struct Utf8Run { std::vector<u8> bytes; bool truncated = false; bool unmapped = false; };
Utf8Run encode_utf8(const std::vector<u16>& u, u64 cap) {
    Utf8Run run;
    for (usize i = 0; i < u.size();) {
        u32 code = u[i];
        usize n = 1;
        bool bad = false;
        if (code >= 0xD800 && code < 0xDC00 && i + 1 < u.size() && u[i + 1] >= 0xDC00 && u[i + 1] < 0xE000) {
            code = 0x10000 + ((code - 0xD800) << 10) + (u[i + 1] - 0xDC00);
            n = 2;
        } else if (code >= 0xD800 && code < 0xE000) {
            code = 0xFFFD;
            bad = true;
        }
        u8 b[4];
        u32 len;
        if (code < 0x80) { b[0] = static_cast<u8>(code); len = 1; }
        else if (code < 0x800) { b[0] = static_cast<u8>(0xC0 | (code >> 6)); b[1] = static_cast<u8>(0x80 | (code & 0x3F)); len = 2; }
        else if (code < 0x10000) {
            b[0] = static_cast<u8>(0xE0 | (code >> 12)); b[1] = static_cast<u8>(0x80 | ((code >> 6) & 0x3F));
            b[2] = static_cast<u8>(0x80 | (code & 0x3F)); len = 3;
        } else {
            b[0] = static_cast<u8>(0xF0 | (code >> 18)); b[1] = static_cast<u8>(0x80 | ((code >> 12) & 0x3F));
            b[2] = static_cast<u8>(0x80 | ((code >> 6) & 0x3F)); b[3] = static_cast<u8>(0x80 | (code & 0x3F)); len = 4;
        }
        if (run.bytes.size() + len > cap) { run.truncated = true; break; }
        run.bytes.insert(run.bytes.end(), b, b + len);
        run.unmapped |= bad;
        i += n;
    }
    return run;
}

// =============================================================================
// Character and size queries
// =============================================================================

// WCHAR RtlAnsiCharToUnicodeChar(PUCHAR* SourceCharacter): the character at
// *SourceCharacter through the ANSI code page; the pointer advances past it
// (one byte under every single-byte page, probe "AnsiCharToUnicodeChar").
void ansi_char_to_unicode_char(Marshaler& m) {
    Guest g(m);
    const GuestAddr pp = m.arg_ptr(0);
    GuestAddr p = 0;
    u8 b = 0;
    if (!g.rptr(pp, p) || !g.r8(p, b)) return;
    if (!single_byte(Table::Ansi) && b >= 0x80) {
        unimplemented_once("RtlAnsiCharToUnicodeChar", "multi-byte ANSI code page lead byte (one byte consumed)");
    }
    const std::vector<u16> u = decode(Table::Ansi, std::vector<u8>{b});
    if (!g.wptr(pp, p + 1)) return;
    m.set_return(u.empty() ? 0 : u[0]);
}

/// Units the bytes of a counted narrow string decode to.
bool narrow_units(Guest& g, Table t, GuestAddr s, u64& units) {
    Counted c;
    if (!read_counted(g, s, c)) return false;
    if (single_byte(t)) { units = c.length; return true; }
    std::vector<u8> bytes;
    if (!g.rbytes(c.buffer, bytes, c.length)) return false;
    units = decode(t, bytes).size();
    return true;
}

/// Bytes the whole characters of a counted UNICODE_STRING encode to.
bool wide_bytes(Guest& g, Table t, GuestAddr s, u64& bytes) {
    Counted c;
    if (!read_counted(g, s, c)) return false;
    if (single_byte(t)) { bytes = c.length / 2u; return true; }
    std::vector<u16> units;
    if (!g.runits(c.buffer, units, c.length / 2u)) return false;
    bytes = encode(t, units, false, ~u64{0}).bytes.size();
    return true;
}

// ULONG Rtl(x)AnsiStringToUnicodeSize / Rtl(x)OemStringToUnicodeSize: bytes
// of the UTF-16 result including its NUL (probe "AnsiSize": "abc" -> 8).
void narrow_to_unicode_size(Marshaler& m, Table t) {
    Guest g(m);
    u64 units = 0;
    if (!narrow_units(g, t, m.arg_ptr(0), units)) return;
    m.set_return(static_cast<u32>((units + 1) * 2));
}

// ULONG Rtl(x)UnicodeStringToAnsiSize / Rtl(x)UnicodeStringToOemSize: bytes
// including the NUL, over Length / 2 whole characters (probe "UniSize").
void unicode_to_narrow_size(Marshaler& m, Table t) {
    Guest g(m);
    u64 bytes = 0;
    if (!wide_bytes(g, t, m.arg_ptr(0), bytes)) return;
    m.set_return(static_cast<u32>(bytes + 1));
}

// NTSTATUS RtlMultiByteToUnicodeSize(PULONG, const CHAR*, ULONG): UTF-16
// bytes, no NUL.
void multi_byte_to_unicode_size(Marshaler& m) {
    Guest g(m);
    const GuestAddr out = m.arg_ptr(0), src = m.arg_ptr(1);
    const u32 len = m.arg32(2);
    u64 units = len;
    if (!single_byte(Table::Ansi)) {
        std::vector<u8> bytes;
        if (!g.rbytes(src, bytes, len)) return;
        units = decode(Table::Ansi, bytes).size();
    }
    if (!g.w32(out, static_cast<u32>(units * 2))) return;
    m.set_return(kSuccess);
}

// NTSTATUS RtlUnicodeToMultiByteSize(PULONG, PCWCH, ULONG): ANSI bytes of
// BytesInUnicodeString / 2 whole characters (probe "UToMBSize odd").
void unicode_to_multi_byte_size(Marshaler& m) {
    Guest g(m);
    const GuestAddr out = m.arg_ptr(0), src = m.arg_ptr(1);
    const u32 len = m.arg32(2);
    u64 bytes = len / 2u;
    if (!single_byte(Table::Ansi)) {
        std::vector<u16> units;
        if (!g.runits(src, units, len / 2u)) return;
        bytes = encode(Table::Ansi, units, false, ~u64{0}).bytes.size();
    }
    if (!g.w32(out, static_cast<u32>(bytes))) return;
    m.set_return(kSuccess);
}

// =============================================================================
// The *N buffer conversions
// =============================================================================

// NTSTATUS RtlMultiByteToUnicodeN / RtlOemToUnicodeN(PWCH, ULONG
// MaxBytesInUnicodeString, PULONG BytesInUnicodeString OPTIONAL, const CHAR*,
// ULONG): as many characters as fit in MaxBytes / 2 units. probe "MBToUN" /
// "OemToUN": a short buffer is a silent success for the ANSI form and
// STATUS_BUFFER_OVERFLOW for the OEM form.
// RtlConsoleMultiByteToUnicodeN adds PULONG pdwSpecialChar (required): 1 when
// a converted byte is below 0x20, else 0 (probe detail "ConsoleSpecial").
void multi_byte_to_unicode_n(Marshaler& m, Table t, bool overflow_status, bool console) {
    Guest g(m);
    const GuestAddr dst = m.arg_ptr(0), count = m.arg_ptr(2), src = m.arg_ptr(3);
    const u32 cap = m.arg32(1), len = m.arg32(4);
    std::vector<u8> bytes;
    if (!g.rbytes(src, bytes, len)) return;
    std::vector<u16> units = decode(t, bytes);
    const usize fit = cap / 2u;
    const bool truncated = units.size() > fit;
    usize consumed = bytes.size();
    if (truncated) {
        units.resize(fit);
        consumed = single_byte(t) ? fit : bytes.size();
    }
    if (!g.wunits(dst, units.data(), units.size())) return;
    if (count != 0 && !g.w32(count, static_cast<u32>(units.size() * 2))) return;
    if (console) {
        u32 special = 0;
        for (usize i = 0; i < consumed; ++i) special |= bytes[i] < 0x20 ? 1u : 0u;
        if (!g.w32(m.arg_ptr(5), special)) return;
    }
    m.set_return(truncated && overflow_status ? kBufferOverflow : kSuccess);
}

// NTSTATUS RtlUnicodeToMultiByteN / RtlUnicodeToOemN /
// RtlUpcaseUnicodeToMultiByteN / RtlUpcaseUnicodeToOemN(PCHAR, ULONG
// MaxBytes, PULONG BytesOut OPTIONAL, PCWCH, ULONG BytesInUnicodeString):
// whole characters of BytesInUnicodeString / 2 units that fit. probe
// "UToMBN" / "UToOemN" / "UpUToMBN": only RtlUnicodeToMultiByteN is silent
// about a short buffer; the others return STATUS_BUFFER_OVERFLOW.
void unicode_to_multi_byte_n(Marshaler& m, Table t, bool to_upper, bool overflow_status) {
    Guest g(m);
    const GuestAddr dst = m.arg_ptr(0), count = m.arg_ptr(2), src = m.arg_ptr(3);
    const u32 cap = m.arg32(1), len = m.arg32(4);
    std::vector<u16> units;
    if (!g.runits(src, units, len / 2u)) return;
    const EncodedRun run = encode(t, units, to_upper, cap);
    if (!g.wbytes(dst, run.bytes.data(), run.bytes.size())) return;
    if (count != 0 && !g.w32(count, static_cast<u32>(run.bytes.size()))) return;
    m.set_return(run.truncated && overflow_status ? kBufferOverflow : kSuccess);
}

// NTSTATUS RtlUnicodeToUTF8N(PCHAR, ULONG, PULONG, PCWCH, ULONG). probe
// "UToUTF8N": a NULL source is STATUS_INVALID_PARAMETER_4; a NULL
// destination and count STATUS_INVALID_PARAMETER; with a destination an odd
// byte count is STATUS_INVALID_PARAMETER_5. A NULL destination is a size
// query over whole characters. A short buffer keeps the whole sequences
// that fit and is STATUS_BUFFER_TOO_SMALL; else an unpaired surrogate gives
// STATUS_SOME_NOT_MAPPED.
void unicode_to_utf8_n(Marshaler& m) {
    Guest g(m);
    const GuestAddr dst = m.arg_ptr(0), actual = m.arg_ptr(2), src = m.arg_ptr(3);
    const u32 cap = m.arg32(1), len = m.arg32(4);
    if (src == 0) { m.set_return(kInvalidParameter4); return; }
    if (dst == 0 && actual == 0) { m.set_return(kInvalidParameter); return; }
    if (dst != 0 && (len & 1)) { m.set_return(kInvalidParameter5); return; }
    std::vector<u16> units;
    if (!g.runits(src, units, len / 2u)) return;
    const Utf8Run run = encode_utf8(units, dst == 0 ? ~u64{0} : cap);
    if (dst != 0 && !g.wbytes(dst, run.bytes.data(), run.bytes.size())) return;
    if (actual != 0 && !g.w32(actual, static_cast<u32>(run.bytes.size()))) return;
    if (dst == 0 && actual == 0) return;
    m.set_return(run.truncated ? kBufferTooSmall : run.unmapped ? kSomeNotMapped : kSuccess);
}

// =============================================================================
// Caller code page tables (ntnls.h CPTABLEINFO)
// =============================================================================

// CPTABLEINFO: seven USHORTs, UCHAR LeadByte[12], then MultiByteTable,
// WideCharTable, DBCSRanges, DBCSOffsets (sizeof 64 on x64, probe
// "CustomCP sizeof=64"; 44 on x86).
struct CpTable {
    u16 max_char_size = 1;
    GuestAddr multi_byte = 0, wide_char = 0, dbcs_offsets = 0;
};
bool read_cp_table(Guest& g, GuestAddr info, CpTable& t) {
    const u32 base = g.x64() ? 32u : 28u, step = g.ptr_size();
    return g.r16(info + 2, t.max_char_size) && g.rptr(info + base, t.multi_byte) &&
           g.rptr(info + base + step, t.wide_char) && g.rptr(info + base + 3 * step, t.dbcs_offsets);
}

// NTSTATUS RtlCustomCPToUnicodeN(PCPTABLEINFO, PWCH, ULONG MaxBytes, PULONG
// BytesOut OPTIONAL, PCH, ULONG). Single-byte: MultiByteTable[b]. Double-byte
// (MaximumCharacterSize 2): a byte with DBCSOffsets[b] != 0 is a lead byte
// (LeadByte[] is not consulted, probe detail "DbcsToUN noLeadRange") whose
// character is DBCSOffsets[DBCSOffsets[b] + trail]; a lead byte with no
// trail byte left becomes U+0000 (probe detail "DbcsToUN loneLead"). A short
// buffer is STATUS_BUFFER_OVERFLOW.
void custom_cp_to_unicode_n(Marshaler& m) {
    Guest g(m);
    const GuestAddr dst = m.arg_ptr(1), count = m.arg_ptr(3), src = m.arg_ptr(4);
    const u32 cap = m.arg32(2), len = m.arg32(5);
    CpTable t;
    std::vector<u8> bytes;
    if (!read_cp_table(g, m.arg_ptr(0), t) || !g.rbytes(src, bytes, len)) return;
    const usize fit = cap / 2u;
    std::vector<u16> out;
    bool truncated = false;
    for (usize i = 0; i < bytes.size();) {
        if (out.size() == fit) { truncated = true; break; }
        const u8 b = bytes[i];
        u16 w = 0;
        u16 offset = 0;
        if (t.max_char_size == 2 && !g.r16(t.dbcs_offsets + 2u * b, offset)) return;
        if (offset != 0) {
            if (i + 1 < bytes.size()) {
                if (!g.r16(t.dbcs_offsets + 2u * (offset + bytes[i + 1]), w)) return;
                i += 2;
            } else {
                w = 0;
                i += 1;
            }
        } else {
            if (!g.r16(t.multi_byte + 2u * b, w)) return;
            i += 1;
        }
        out.push_back(w);
    }
    if (!g.wunits(dst, out.data(), out.size())) return;
    if (count != 0 && !g.w32(count, static_cast<u32>(out.size() * 2))) return;
    m.set_return(truncated ? kBufferOverflow : kSuccess);
}

// NTSTATUS RtlUnicodeToCustomCPN / RtlUpcaseUnicodeToCustomCPN(PCPTABLEINFO,
// PCH, ULONG MaxBytes, PULONG BytesOut OPTIONAL, PWCH, ULONG): WideCharTable
// is a byte table (single-byte) or a USHORT table whose values above 0xFF are
// two bytes, high first (probe "UToCustomCPN 1": U+3042 -> 82 A0). A
// character that does not fit ends the conversion with
// STATUS_BUFFER_OVERFLOW.
void unicode_to_custom_cp_n(Marshaler& m, bool to_upper) {
    Guest g(m);
    const GuestAddr dst = m.arg_ptr(1), count = m.arg_ptr(3), src = m.arg_ptr(4);
    const u32 cap = m.arg32(2), len = m.arg32(5);
    CpTable t;
    std::vector<u16> units;
    if (!read_cp_table(g, m.arg_ptr(0), t) || !g.runits(src, units, len / 2u)) return;
    std::vector<u8> out;
    bool truncated = false;
    for (u16 c : units) {
        if (to_upper) c = rtl_upcase(c);
        u8 b[2];
        u32 n = 1;
        if (t.max_char_size == 2) {
            u16 w = 0;
            if (!g.r16(t.wide_char + 2u * c, w)) return;
            if (w > 0xFF) { b[0] = static_cast<u8>(w >> 8); b[1] = static_cast<u8>(w); n = 2; }
            else b[0] = static_cast<u8>(w);
        } else if (!g.r8(t.wide_char + c, b[0])) {
            return;
        }
        if (out.size() + n > cap) { truncated = true; break; }
        out.insert(out.end(), b, b + n);
    }
    if (!g.wbytes(dst, out.data(), out.size())) return;
    if (count != 0 && !g.w32(count, static_cast<u32>(out.size()))) return;
    m.set_return(truncated ? kBufferOverflow : kSuccess);
}

// =============================================================================
// Counted-string wrappers
// =============================================================================

// NTSTATUS RtlAnsiStringToUnicodeString / RtlOemStringToUnicodeString /
// RtlUTF8StringToUnicodeString(PUNICODE_STRING, PC*_STRING, BOOLEAN
// Allocate). probe "AnsiToU": the result is NUL-terminated; more than 0xFFFE
// bytes with the NUL is STATUS_INVALID_PARAMETER_2 ("big7fff"); allocation
// gives MaximumLength = Length + 2; a caller buffer without room for the NUL
// is STATUS_BUFFER_OVERFLOW with the string untouched. UTF-8 replaces bad
// sequences with U+FFFD and still succeeds ("UTF8ToU bad").
enum class Narrow { Ansi, Oem, Utf8 };
void narrow_to_unicode_string(NtdllExtManager& mgr, Marshaler& m, Narrow kind) {
    Guest g(m);
    const GuestAddr dest = m.arg_ptr(0), src = m.arg_ptr(1);
    const bool allocate = (m.arg32(2) & 0xFF) != 0;
    Counted s;
    std::vector<u8> bytes;
    if (!read_counted(g, src, s) || !g.rbytes(s.buffer, bytes, s.length)) return;
    std::vector<u16> units = kind == Narrow::Utf8 ? decode_utf8(bytes)
                                                  : decode(kind == Narrow::Ansi ? Table::Ansi : Table::Oem, bytes);
    const u64 size = units.size() * 2 + 2;
    if (size > 0xFFFF) { m.set_return(kInvalidParameter2); return; }
    units.push_back(0);
    Counted d;
    if (allocate) {
        d.buffer = heap_alloc(mgr, size);
        if (d.buffer == 0) { m.set_return(kNoMemory); return; }
        d.maximum = static_cast<u16>(size);
    } else {
        if (!read_counted(g, dest, d)) return;
        if (d.maximum < size) { m.set_return(kBufferOverflow); return; }
    }
    d.length = static_cast<u16>(size - 2);
    if (!g.wunits(d.buffer, units.data(), units.size())) return;
    if (!(allocate ? write_counted(g, dest, d) : write_length(g, dest, d.length))) return;
    m.set_return(kSuccess);
}

// NTSTATUS RtlUnicodeStringTo{Ansi,Oem,CountedOem}String and
// RtlUpcaseUnicodeStringTo{Ansi,Oem,CountedOem}String(P*_STRING,
// PCUNICODE_STRING, BOOLEAN Allocate), over Length / 2 whole characters.
// probe "UToAnsi" / "UToOem" / "UToCOem" / "UpUTo*":
//  * plain forms are NUL-terminated (allocation: MaximumLength = Length + 1);
//    counted forms are not (MaximumLength = Length) and an empty source
//    gives {0, 0, NULL} even into a caller buffer;
//  * a short caller buffer is STATUS_BUFFER_OVERFLOW untouched, except that
//    RtlUnicodeStringToAnsiString stores MaximumLength - 1 bytes, the NUL
//    and that Length (a zero MaximumLength stays untouched);
//  * the counted forms and RtlUpcaseUnicodeStringToOemString report a
//    character that took the default '?' as STATUS_UNMAPPABLE_CHARACTER: a
//    caller buffer keeps the text, an allocation is released and the string
//    becomes {Length, 0, NULL}.
struct Wide { Table table; bool upper, counted, unmappable_check, truncates; };
void unicode_to_narrow_string(NtdllExtManager& mgr, Marshaler& m, Wide kind) {
    Guest g(m);
    const GuestAddr dest = m.arg_ptr(0), src = m.arg_ptr(1);
    const bool allocate = (m.arg32(2) & 0xFF) != 0;
    Counted s;
    std::vector<u16> units;
    if (!read_counted(g, src, s) || !g.runits(s.buffer, units, s.length / 2u)) return;
    EncodedRun run = encode(kind.table, units, kind.upper, ~u64{0});
    const u64 n = run.bytes.size();
    if (kind.counted && n == 0) {
        if (write_counted(g, dest, Counted{})) m.set_return(kSuccess);
        return;
    }
    const u64 size = kind.counted ? n : n + 1;
    if (size > 0xFFFF) { m.set_return(kInvalidParameter2); return; }
    if (!kind.counted) run.bytes.push_back(0);
    const bool unmappable = kind.unmappable_check && run.unmapped;
    if (allocate) {
        if (unmappable) {
            if (write_counted(g, dest, Counted{static_cast<u16>(n), 0, 0})) m.set_return(kUnmappableCharacter);
            return;
        }
        const GuestAddr block = heap_alloc(mgr, size);
        if (block == 0) { m.set_return(kNoMemory); return; }
        if (!g.wbytes(block, run.bytes.data(), run.bytes.size())) return;
        if (write_counted(g, dest, Counted{static_cast<u16>(n), static_cast<u16>(size), block})) m.set_return(kSuccess);
        return;
    }
    Counted d;
    if (!read_counted(g, dest, d)) return;
    if (d.maximum < size) {
        if (!kind.truncates || d.maximum == 0) { m.set_return(kBufferOverflow); return; }
        std::vector<u8> head(run.bytes.begin(), run.bytes.begin() + (d.maximum - 1));
        head.push_back(0);
        if (!g.wbytes(d.buffer, head.data(), head.size()) || !write_length(g, dest, static_cast<u16>(d.maximum - 1))) return;
        m.set_return(kBufferOverflow);
        return;
    }
    if (!g.wbytes(d.buffer, run.bytes.data(), run.bytes.size()) || !write_length(g, dest, static_cast<u16>(n))) return;
    m.set_return(unmappable ? kUnmappableCharacter : kSuccess);
}

// NTSTATUS RtlUnicodeStringToUTF8String(PUTF8_STRING, PCUNICODE_STRING,
// BOOLEAN Allocate): RtlUnicodeToUTF8N over Length bytes. probe "UToUTF8":
// NUL-terminated, MaximumLength = Length + 1 on allocation; more than
// 0xFFFF bytes with the NUL is STATUS_INVALID_PARAMETER_2 (detail "UToUTF8
// euro"); a zero caller MaximumLength is STATUS_BUFFER_OVERFLOW; otherwise the
// caller buffer receives the whole sequences that fit in MaximumLength - 1
// and STATUS_BUFFER_TOO_SMALL (Length untouched, no NUL); an odd Length is
// STATUS_INVALID_PARAMETER_5 and an allocating call then leaves {Length, 0,
// NULL}; unpaired surrogates give STATUS_SOME_NOT_MAPPED.
void unicode_to_utf8_string(NtdllExtManager& mgr, Marshaler& m) {
    Guest g(m);
    const GuestAddr dest = m.arg_ptr(0), src = m.arg_ptr(1);
    const bool allocate = (m.arg32(2) & 0xFF) != 0;
    Counted s;
    std::vector<u16> units;
    if (!read_counted(g, src, s) || !g.runits(s.buffer, units, s.length / 2u)) return;
    const Utf8Run whole = encode_utf8(units, ~u64{0});
    const u64 n = whole.bytes.size();
    if (n + 1 > 0xFFFF) { m.set_return(kInvalidParameter2); return; }
    const u32 status = whole.unmapped ? kSomeNotMapped : kSuccess;
    if (allocate) {
        if (s.length & 1) {
            if (g.wptr(buffer_field(g, dest), 0) && g.w16(dest + 2, 0)) m.set_return(kInvalidParameter5);
            return;
        }
        const GuestAddr block = heap_alloc(mgr, n + 1);
        if (block == 0) { m.set_return(kNoMemory); return; }
        std::vector<u8> bytes = whole.bytes;
        bytes.push_back(0);
        if (!g.wbytes(block, bytes.data(), bytes.size())) return;
        if (write_counted(g, dest, Counted{static_cast<u16>(n), static_cast<u16>(n + 1), block})) m.set_return(status);
        return;
    }
    Counted d;
    if (!read_counted(g, dest, d)) return;
    if (d.maximum == 0) { m.set_return(kBufferOverflow); return; }
    if (s.length & 1) { m.set_return(kInvalidParameter5); return; }
    const Utf8Run run = encode_utf8(units, d.maximum - 1u);
    if (!g.wbytes(d.buffer, run.bytes.data(), run.bytes.size())) return;
    if (run.truncated) { m.set_return(kBufferTooSmall); return; }
    if (!g.w8(d.buffer + n, 0) || !write_length(g, dest, static_cast<u16>(n))) return;
    m.set_return(status);
}

// NTSTATUS RtlUpcaseUnicodeString / RtlDowncaseUnicodeString(PUNICODE_STRING,
// PCUNICODE_STRING, BOOLEAN Allocate). probe "UpcaseU": no NUL; allocation
// gives MaximumLength = Length (a zero-byte block for an empty source);
// Length / 2 whole characters are mapped and an odd last byte is not
// written; a caller buffer shorter than Length is STATUS_BUFFER_OVERFLOW
// untouched. Source and destination may be the same string.
void map_unicode_string(NtdllExtManager& mgr, Marshaler& m, bool up) {
    Guest g(m);
    const GuestAddr dest = m.arg_ptr(0), src = m.arg_ptr(1);
    const bool allocate = (m.arg32(2) & 0xFF) != 0;
    Counted s;
    std::vector<u16> units;
    if (!read_counted(g, src, s) || !g.runits(s.buffer, units, s.length / 2u)) return;
    for (auto& c : units) c = up ? rtl_upcase(c) : downcase(c);
    Counted d;
    if (allocate) {
        d.buffer = heap_alloc(mgr, s.length);
        if (d.buffer == 0) { m.set_return(kNoMemory); return; }
        d.maximum = s.length;
    } else {
        if (!read_counted(g, dest, d)) return;
        if (d.maximum < s.length) { m.set_return(kBufferOverflow); return; }
    }
    d.length = s.length;
    if (!g.wunits(d.buffer, units.data(), units.size())) return;
    if (!(allocate ? write_counted(g, dest, d) : write_length(g, dest, d.length))) return;
    m.set_return(kSuccess);
}

// =============================================================================
// RtlIsTextUnicode
// =============================================================================

// BOOLEAN RtlIsTextUnicode(PVOID Buffer, INT Size, PINT Result). Learn
// (IsTextUnicode, winnt.h IS_TEXT_UNICODE_*) defines the tests; which bytes
// they examine is measured (rtl_is_text_unicode_probe, _tail_probe and the
// IsText lines of rtl_strings_probe):
//  * Size is unsigned; under 2 bytes, *Result = 5 and FALSE. The tests read
//    at most the first 512 bytes, as whole UTF-16 units (n of them).
//  * Exactly 2 bytes holding a unit below 0x100 other than 0: *Result = 5
//    (ASCII16 | CONTROLS, not masked by the request) and FALSE.
//  * STATISTICS / REVERSE_STATISTICS: with lo[] and hi[] the low and high
//    bytes, SL = sum |lo[i] - lo[i-1]| and SH likewise (lo[-1] = hi[-1] = 0)
//    over every unit except a last unit whose high byte is 0;
//    3 * SH < SL -> STATISTICS, 3 * SL < SH -> REVERSE_STATISTICS.
//  * ASCII16: every high byte 0 and SL over units [0, n-1) below 127.
//    REVERSE_ASCII16: every low byte 0 and some high byte not 0.
//  * CONTROLS: U+000D/000A/0009/0020 among units [0, n-1), or U+3000.
//    REVERSE_CONTROLS: 0x0D00/0x0A00/0x0900/0x2000 anywhere.
//  * SIGNATURE / REVERSE_SIGNATURE: first unit U+FEFF / U+FFFE.
//  * ILLEGAL_CHARS: U+FFFE, U+FFFF or 0x0A0D (ANSI CR LF) anywhere; the
//    bytes 0D 0A at an odd offset; 0x0000 among units [0, n-1) (or the only
//    unit); 0x0D0A as one of the last two units.
//  * ODD_LENGTH: odd Size. NULL_BYTES: a zero low byte; a zero high byte
//    among units [0, n-2); or a zero high byte in unit n-2 when unit n-1's
//    high byte (or an odd trailing byte) is not 0.
//  * DBCS_LEADBYTE is never reported (Vitreo's ANSI code pages are
//    single-byte or UTF-8).
// The requested tests (all when Result is NULL) mask what is reported; the
// return is TRUE when a requested Unicode or NOT_ASCII bit is found and no
// requested REVERSE or NOT_UNICODE bit is.
// Measured but not reproduced: the probe's "F2 l=* s=7" family (32 units
// whose high bytes step by 7 through 0xFE -> 0x05) reports ILLEGAL_CHARS on
// Windows for no test above; Vitreo reports it without that bit.
u32 is_text_unicode_tests(const std::vector<u8>& b, u64 size) {
    const usize n = b.size() / 2;
    std::vector<u16> u(n);
    std::vector<u8> lo(n), hi(n);
    for (usize i = 0; i < n; ++i) {
        lo[i] = b[2 * i];
        hi[i] = b[2 * i + 1];
        u[i] = static_cast<u16>(lo[i] | (hi[i] << 8));
    }
    u32 r = 0;
    if (size & 1) r |= 0x200;
    if (u[0] == 0xFEFF) r |= 0x8;
    if (u[0] == 0xFFFE) r |= 0x80;
    u32 sl = 0, sh = 0;
    u8 pl = 0, ph = 0;
    for (usize i = 0; i < n; ++i) {
        if (i == n - 1 && i > 0 && hi[i] == 0) break;
        sl += static_cast<u32>(std::abs(lo[i] - pl));
        sh += static_cast<u32>(std::abs(hi[i] - ph));
        pl = lo[i];
        ph = hi[i];
    }
    if (3 * sh < sl) r |= 0x2;
    if (3 * sl < sh) r |= 0x20;
    u32 slx = 0;
    pl = 0;
    for (usize i = 0; i + 1 < n; ++i) {
        slx += static_cast<u32>(std::abs(lo[i] - pl));
        pl = lo[i];
    }
    const bool all_hi_zero = std::all_of(hi.begin(), hi.end(), [](u8 x) { return x == 0; });
    const bool all_lo_zero = std::all_of(lo.begin(), lo.end(), [](u8 x) { return x == 0; });
    if (all_hi_zero && slx < 127) r |= 0x1;
    if (all_lo_zero && !all_hi_zero) r |= 0x10;
    for (usize i = 0; i < n; ++i) {
        const u16 c = u[i];
        const bool last = i + 1 == n;
        if ((!last && (c == 0x000D || c == 0x000A || c == 0x0009 || c == 0x0020)) || c == 0x3000) r |= 0x4;
        if (c == 0x0D00 || c == 0x0A00 || c == 0x0900 || c == 0x2000) r |= 0x40;
        if (c == 0xFFFE || c == 0xFFFF || c == 0x0A0D || (c == 0 && (!last || n == 1)) ||
            (c == 0x0D0A && i + 2 >= n)) {
            r |= 0x100;
        }
    }
    for (usize j = 1; j + 1 < 2 * n; j += 2) {
        if (b[j] == 0x0D && b[j + 1] == 0x0A) r |= 0x100;
    }
    bool nulls = std::any_of(lo.begin(), lo.end(), [](u8 x) { return x == 0; });
    for (usize i = 0; i + 2 < n; ++i) nulls = nulls || hi[i] == 0;
    if (n >= 2 && hi[n - 2] == 0) {
        const bool odd_tail = (size & 1) && b.size() > 2 * n && b[2 * n] != 0;
        nulls = nulls || hi[n - 1] != 0 || odd_tail;
    }
    if (nulls) r |= 0x1000;
    return r;
}

void is_text_unicode(Marshaler& m) {
    Guest g(m);
    const GuestAddr buffer = m.arg_ptr(0), result = m.arg_ptr(2);
    const u64 size = m.arg32(1);
    if (size < 2) {
        if (result != 0 && !g.w32(result, 5)) return;
        m.set_return(0);
        return;
    }
    std::vector<u8> bytes;
    // The tests see the first 512 bytes; keep the odd trailing byte when the
    // buffer ends within them.
    const u64 window = std::min<u64>(size, 512);
    if (!g.rbytes(buffer, bytes, window)) return;
    if (size == 2 && bytes[1] == 0 && bytes[0] != 0) {
        if (result != 0 && !g.w32(result, 5)) return;
        m.set_return(0);
        return;
    }
    u32 requested = 0xFFFF;
    if (result != 0) {
        if (!g.r32(result, requested)) return;
    }
    const std::vector<u8> even(bytes.begin(), bytes.begin() + (window & ~u64{1}));
    std::vector<u8> examined = even;
    if (window & 1) examined.push_back(bytes[window - 1]);
    const u32 found = is_text_unicode_tests(examined, size) & requested;
    if (result != 0 && !g.w32(result, found)) return;
    const bool unicode = (found & 0xF00F) != 0 && (found & 0x0FF0) == 0;
    m.set_return(unicode ? 1 : 0);
}

// ---- export handlers (the bodies append_rtl_conversion_exports registered) ----

void ntdll_RtlAnsiStringToUnicodeSize(Marshaler& m) { narrow_to_unicode_size(m, Table::Ansi); }
void ntdll_RtlxAnsiStringToUnicodeSize(Marshaler& m) { narrow_to_unicode_size(m, Table::Ansi); }
void ntdll_RtlOemStringToUnicodeSize(Marshaler& m) { narrow_to_unicode_size(m, Table::Oem); }
void ntdll_RtlxOemStringToUnicodeSize(Marshaler& m) { narrow_to_unicode_size(m, Table::Oem); }
void ntdll_RtlUnicodeStringToAnsiSize(Marshaler& m) { unicode_to_narrow_size(m, Table::Ansi); }
void ntdll_RtlxUnicodeStringToAnsiSize(Marshaler& m) { unicode_to_narrow_size(m, Table::Ansi); }
void ntdll_RtlUnicodeStringToOemSize(Marshaler& m) { unicode_to_narrow_size(m, Table::Ansi); }
void ntdll_RtlxUnicodeStringToOemSize(Marshaler& m) { unicode_to_narrow_size(m, Table::Ansi); }
void ntdll_RtlMultiByteToUnicodeN(Marshaler& m) { multi_byte_to_unicode_n(m, Table::Ansi, false, false); }
void ntdll_RtlOemToUnicodeN(Marshaler& m) { multi_byte_to_unicode_n(m, Table::Oem, true, false); }
void ntdll_RtlConsoleMultiByteToUnicodeN(Marshaler& m) { multi_byte_to_unicode_n(m, Table::Ansi, false, true); }
void ntdll_RtlUnicodeToMultiByteN(Marshaler& m) { unicode_to_multi_byte_n(m, Table::Ansi, false, false); }
void ntdll_RtlUnicodeToOemN(Marshaler& m) { unicode_to_multi_byte_n(m, Table::Ansi, false, true); }
void ntdll_RtlUpcaseUnicodeToMultiByteN(Marshaler& m) { unicode_to_multi_byte_n(m, Table::Ansi, true, true); }
void ntdll_RtlUpcaseUnicodeToOemN(Marshaler& m) { unicode_to_multi_byte_n(m, Table::Oem, true, true); }
void ntdll_RtlUnicodeToCustomCPN(Marshaler& m) { unicode_to_custom_cp_n(m, false); }
void ntdll_RtlUpcaseUnicodeToCustomCPN(Marshaler& m) { unicode_to_custom_cp_n(m, true); }
void ntdll_RtlAnsiStringToUnicodeString(Marshaler& m, NtdllExtManager& mgr) { narrow_to_unicode_string(mgr, m, Narrow::Ansi); }
void ntdll_RtlOemStringToUnicodeString(Marshaler& m, NtdllExtManager& mgr) { narrow_to_unicode_string(mgr, m, Narrow::Oem); }
void ntdll_RtlUTF8StringToUnicodeString(Marshaler& m, NtdllExtManager& mgr) { narrow_to_unicode_string(mgr, m, Narrow::Utf8); }
void ntdll_RtlCreateUnicodeStringFromAsciiz(Marshaler& m, NtdllExtManager& mgr) {
        // BOOLEAN RtlCreateUnicodeStringFromAsciiz(PUNICODE_STRING, PCSZ):
        // RtlInitAnsiString (a NULL source is empty, probe detail "CreateUA
        // null") then RtlAnsiStringToUnicodeString(..., TRUE); FALSE on any
        // failure, the destination then untouched ("CreateUA 32767").
        Guest g(m);
        const GuestAddr dest = m.arg_ptr(0), src = m.arg_ptr(1);
        u64 n = 0;
        std::vector<u8> bytes;
        if (src != 0 && (!g.strlen8(src, n) || !g.rbytes(src, bytes, std::min<u64>(n, 0xFFFE)))) return;
        std::vector<u16> units = decode(Table::Ansi, bytes);
        const u64 size = units.size() * 2 + 2;
        if (size > 0xFFFF) { m.set_return(0); return; }
        units.push_back(0);
        const GuestAddr block = heap_alloc(mgr, size);
        if (block == 0) { m.set_return(0); return; }
        if (!g.wunits(block, units.data(), units.size())) return;
        if (write_counted(g, dest, Counted{static_cast<u16>(size - 2), static_cast<u16>(size), block})) m.set_return(1);
}
void ntdll_RtlUnicodeStringToAnsiString(Marshaler& m, NtdllExtManager& mgr) {
        unicode_to_narrow_string(mgr, m, Wide{Table::Ansi, false, false, false, true});
}
void ntdll_RtlUnicodeStringToOemString(Marshaler& m, NtdllExtManager& mgr) {
        unicode_to_narrow_string(mgr, m, Wide{Table::Ansi, false, false, false, false});
}
void ntdll_RtlUnicodeStringToCountedOemString(Marshaler& m, NtdllExtManager& mgr) {
        unicode_to_narrow_string(mgr, m, Wide{Table::Ansi, false, true, true, false});
}
void ntdll_RtlUpcaseUnicodeStringToAnsiString(Marshaler& m, NtdllExtManager& mgr) {
        unicode_to_narrow_string(mgr, m, Wide{Table::Ansi, true, false, false, false});
}
void ntdll_RtlUpcaseUnicodeStringToOemString(Marshaler& m, NtdllExtManager& mgr) {
        unicode_to_narrow_string(mgr, m, Wide{Table::Oem, true, false, true, false});
}
void ntdll_RtlUpcaseUnicodeStringToCountedOemString(Marshaler& m, NtdllExtManager& mgr) {
        unicode_to_narrow_string(mgr, m, Wide{Table::Oem, true, true, true, false});
}
void ntdll_RtlUnicodeStringToUTF8String(Marshaler& m, NtdllExtManager& mgr) { unicode_to_utf8_string(mgr, m); }
void ntdll_RtlUpcaseUnicodeString(Marshaler& m, NtdllExtManager& mgr) { map_unicode_string(mgr, m, true); }
void ntdll_RtlDowncaseUnicodeString(Marshaler& m, NtdllExtManager& mgr) { map_unicode_string(mgr, m, false); }

using Ctx = NtdllExtManager;

/// In the order the entries were always registered (thunk addresses follow it).
constexpr ExportRow<Ctx> kRtlConversionExports[] = {
    row<Ctx, ansi_char_to_unicode_char>("RtlAnsiCharToUnicodeChar", 0, 4),
    row<Ctx, ntdll_RtlAnsiStringToUnicodeSize>("RtlAnsiStringToUnicodeSize", 0, 4),
    row<Ctx, ntdll_RtlxAnsiStringToUnicodeSize>("RtlxAnsiStringToUnicodeSize", 0, 4),
    row<Ctx, ntdll_RtlOemStringToUnicodeSize>("RtlOemStringToUnicodeSize", 0, 4),
    row<Ctx, ntdll_RtlxOemStringToUnicodeSize>("RtlxOemStringToUnicodeSize", 0, 4),
    row<Ctx, ntdll_RtlUnicodeStringToAnsiSize>("RtlUnicodeStringToAnsiSize", 0, 4),
    row<Ctx, ntdll_RtlxUnicodeStringToAnsiSize>("RtlxUnicodeStringToAnsiSize", 0, 4),
    row<Ctx, ntdll_RtlUnicodeStringToOemSize>("RtlUnicodeStringToOemSize", 0, 4),
    row<Ctx, ntdll_RtlxUnicodeStringToOemSize>("RtlxUnicodeStringToOemSize", 0, 4),
    row<Ctx, multi_byte_to_unicode_size>("RtlMultiByteToUnicodeSize", 0, 12),
    row<Ctx, unicode_to_multi_byte_size>("RtlUnicodeToMultiByteSize", 0, 12),
    row<Ctx, ntdll_RtlMultiByteToUnicodeN>("RtlMultiByteToUnicodeN", 0, 20),
    row<Ctx, ntdll_RtlOemToUnicodeN>("RtlOemToUnicodeN", 0, 20),
    row<Ctx, ntdll_RtlConsoleMultiByteToUnicodeN>("RtlConsoleMultiByteToUnicodeN", 0, 24),
    row<Ctx, ntdll_RtlUnicodeToMultiByteN>("RtlUnicodeToMultiByteN", 0, 20),
    row<Ctx, ntdll_RtlUnicodeToOemN>("RtlUnicodeToOemN", 0, 20),
    row<Ctx, ntdll_RtlUpcaseUnicodeToMultiByteN>("RtlUpcaseUnicodeToMultiByteN", 0, 20),
    row<Ctx, ntdll_RtlUpcaseUnicodeToOemN>("RtlUpcaseUnicodeToOemN", 0, 20),
    row<Ctx, unicode_to_utf8_n>("RtlUnicodeToUTF8N", 0, 20),
    row<Ctx, custom_cp_to_unicode_n>("RtlCustomCPToUnicodeN", 0, 24),
    row<Ctx, ntdll_RtlUnicodeToCustomCPN>("RtlUnicodeToCustomCPN", 0, 24),
    row<Ctx, ntdll_RtlUpcaseUnicodeToCustomCPN>("RtlUpcaseUnicodeToCustomCPN", 0, 24),
    row<Ctx, ntdll_RtlAnsiStringToUnicodeString>("RtlAnsiStringToUnicodeString", 0, 12),
    row<Ctx, ntdll_RtlOemStringToUnicodeString>("RtlOemStringToUnicodeString", 0, 12),
    row<Ctx, ntdll_RtlUTF8StringToUnicodeString>("RtlUTF8StringToUnicodeString", 0, 12),
    row<Ctx, ntdll_RtlCreateUnicodeStringFromAsciiz>("RtlCreateUnicodeStringFromAsciiz", 0, 8),
    row<Ctx, ntdll_RtlUnicodeStringToAnsiString>("RtlUnicodeStringToAnsiString", 0, 12),
    row<Ctx, ntdll_RtlUnicodeStringToOemString>("RtlUnicodeStringToOemString", 0, 12),
    row<Ctx, ntdll_RtlUnicodeStringToCountedOemString>("RtlUnicodeStringToCountedOemString", 0, 12),
    row<Ctx, ntdll_RtlUpcaseUnicodeStringToAnsiString>("RtlUpcaseUnicodeStringToAnsiString", 0, 12),
    row<Ctx, ntdll_RtlUpcaseUnicodeStringToOemString>("RtlUpcaseUnicodeStringToOemString", 0, 12),
    row<Ctx, ntdll_RtlUpcaseUnicodeStringToCountedOemString>("RtlUpcaseUnicodeStringToCountedOemString", 0, 12),
    row<Ctx, ntdll_RtlUnicodeStringToUTF8String>("RtlUnicodeStringToUTF8String", 0, 12),
    row<Ctx, ntdll_RtlUpcaseUnicodeString>("RtlUpcaseUnicodeString", 0, 12),
    row<Ctx, ntdll_RtlDowncaseUnicodeString>("RtlDowncaseUnicodeString", 0, 12),
    row<Ctx, is_text_unicode>("RtlIsTextUnicode", 0, 12),
};

}  // namespace

void append_rtl_conversion_exports(NtdllExtManager& mgr, DllExports& exports) {
    append_rows(exports, kRtlConversionExports, mgr);
}

void rtl_is_text_unicode(Marshaler& m) { is_text_unicode(m); }

}  // namespace vitreo::winapi::rtl_str
