// SPDX-License-Identifier: LGPL-2.1-only

/// @file rtl_strings.cpp
/// @brief ntdll's Rtl counted-string family: initialization, case mapping,
///        comparison, copy/append, create/duplicate/free, search, GUID text,
///        hashing, integer text and validation. The code-page conversions
///        are in rtl_string_conversions.cpp.
///
/// Contract: Microsoft Learn (wdm.h, ntifs.h, winternl.h) plus the Windows
/// measurements named in rtl_strings_internal.hpp. Where Learn is silent the
/// comment names the measurement line ("probe: <tag>") the rule comes from.

#include "winapi/system/ntdll/rtl_strings_internal.hpp"

#include "winapi/common/guid_text.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/heap/heap.hpp"
#include "winapi/kernel32/memory/heap_ext.hpp"
#include "winapi/system/ntdll/ntdll_crt_internal.hpp"
#include "winapi/system/ntdll/ntdll_registration_parts.hpp"
#include "vitreo/case_fold.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <set>
#include <string>

namespace vitreo::winapi::rtl_str {

namespace {

struct DowncaseRun { u16 first, last; i32 delta; };
#include "winapi/system/ntdll/rtl_downcase_runs.inc"

}  // namespace

// =============================================================================
// Shared helpers
// =============================================================================

bool Guest::rbytes(GuestAddr a, std::vector<u8>& out, usize n) {
    out.assign(n, 0);
    if (faulted_) return false;
    if (n == 0) return true;
    if (m_.memory().read_bytes(a, out.data(), n).is_ok()) return true;
    for (usize i = 0; i < n; ++i) {
        if (!r8(a + i, out[i])) return false;
    }
    return true;
}

bool Guest::runits(GuestAddr a, std::vector<u16>& out, usize n) {
    std::vector<u8> bytes;
    if (!rbytes(a, bytes, n * 2)) return false;
    out.resize(n);
    for (usize i = 0; i < n; ++i) out[i] = static_cast<u16>(bytes[2 * i] | (bytes[2 * i + 1] << 8));
    return true;
}

bool Guest::wbytes(GuestAddr a, const u8* data, usize n) {
    if (faulted_) return false;
    if (n == 0) return true;
    if (m_.memory().write_bytes(a, data, n).is_ok()) return true;
    for (usize i = 0; i < n; ++i) {
        if (!w8(a + i, data[i])) return false;
    }
    return true;
}

bool Guest::wunits(GuestAddr a, const u16* data, usize n) {
    std::vector<u8> bytes(n * 2);
    for (usize i = 0; i < n; ++i) {
        bytes[2 * i] = static_cast<u8>(data[i]);
        bytes[2 * i + 1] = static_cast<u8>(data[i] >> 8);
    }
    return wbytes(a, bytes.data(), bytes.size());
}

bool Guest::strlen8(GuestAddr a, u64& n) {
    n = 0;
    for (;; ++n) {
        u8 c = 0;
        if (!r8(a + n, c)) return false;
        if (c == 0) return true;
    }
}

bool Guest::strlen16(GuestAddr a, u64& n) {
    n = 0;
    for (;; ++n) {
        u16 c = 0;
        if (!r16(a + 2 * n, c)) return false;
        if (c == 0) return true;
    }
}

bool read_counted(Guest& g, GuestAddr s, Counted& out) {
    return g.r16(s, out.length) && g.r16(s + 2, out.maximum) &&
           g.rptr(buffer_field(g, s), out.buffer);
}

bool write_counted(Guest& g, GuestAddr s, const Counted& c) {
    return g.wptr(buffer_field(g, s), c.buffer) && g.w16(s, c.length) &&
           g.w16(s + 2, c.maximum);
}

bool write_length(Guest& g, GuestAddr s, u16 length) { return g.w16(s, length); }

GuestAddr heap_alloc(NtdllExtManager& mgr, u64 size) {
    HeapManager* heaps = mgr.heap_manager();
    if (heaps == nullptr) {
        unimplemented_once("RtlAllocateHeap", "no process heap wired to the Rtl string routines");
        return 0;
    }
    return heaps->heap_alloc(heaps->get_process_heap(), 0, size);
}

bool heap_free(NtdllExtManager& mgr, Marshaler& m, GuestAddr block) {
    HeapManager* heaps = mgr.heap_manager();
    if (heaps == nullptr) {
        unimplemented_once("RtlFreeHeap", "no process heap wired to the Rtl string routines");
        return false;
    }
    const GuestAddr heap = heaps->get_process_heap();
    if (heaps->heap_free(heap, 0, block)) return true;
    // RtlFreeHeap of a block that is not on the heap (create_rtl_heap_thunks).
    if (auto* cpu = m.cpu()) arm_heap_corruption(*cpu);
    return false;
}

u16 downcase(u16 c) noexcept {
    usize lo = 0, hi = std::size(kDowncaseRuns);
    while (lo < hi) {
        const usize mid = (lo + hi) / 2;
        if (kDowncaseRuns[mid].last < c) lo = mid + 1;
        else hi = mid;
    }
    if (lo < std::size(kDowncaseRuns) && kDowncaseRuns[lo].first <= c) {
        return static_cast<u16>(c + kDowncaseRuns[lo].delta);
    }
    return c;
}

u8 upper_char(u8 c) noexcept {
    // probe "UpperChar": under the 1252 ANSI code page only a-z change; the
    // Latin-1 letters (0xE0-0xFE, 0xFF) are returned unchanged.
    return (c >= 'a' && c <= 'z') ? static_cast<u8>(c - 0x20) : c;
}

void unimplemented_once(const char* api, const char* what) {
    static std::mutex lock;
    static std::set<std::string> seen;
    std::string key = std::string(api) + ":" + what;
    {
        std::lock_guard guard(lock);
        if (!seen.insert(key).second) return;
    }
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!%s: %s\n", api, what);
}

namespace {

u8 arg_u8(Marshaler& m, usize i) { return static_cast<u8>(m.arg32(i)); }

// =============================================================================
// RtlInit*String / RtlInit*StringEx
// =============================================================================

// VOID RtlInitString / RtlInitAnsiString / RtlInitUTF8String(PSTRING, PCSZ).
// probe "InitString len*": Length saturates at 0xFFFE and MaximumLength is
// Length + 1; a NULL source gives {0, 0, NULL}.
void init_narrow(Marshaler& m) {
    Guest g(m);
    const GuestAddr dest = m.arg_ptr(0), src = m.arg_ptr(1);
    Counted c;
    if (src != 0) {
        u64 n = 0;
        if (!g.strlen8(src, n)) return;
        c.length = static_cast<u16>(std::min<u64>(n, 0xFFFE));
        c.maximum = static_cast<u16>(c.length + 1);
        c.buffer = src;
    }
    (void)write_counted(g, dest, c);
}

// NTSTATUS RtlInitStringEx / RtlInitAnsiStringEx / RtlInitUTF8StringEx.
// probe "InitStringEx len65535": a source longer than 0xFFFE bytes is
// STATUS_NAME_TOO_LONG with {0, 0, SourceString}; no encoding check.
void init_narrow_ex(Marshaler& m) {
    Guest g(m);
    const GuestAddr dest = m.arg_ptr(0), src = m.arg_ptr(1);
    Counted c;
    u32 status = kSuccess;
    if (src != 0) {
        u64 n = 0;
        if (!g.strlen8(src, n)) return;
        c.buffer = src;
        if (n > 0xFFFE) {
            status = kNameTooLong;
        } else {
            c.length = static_cast<u16>(n);
            c.maximum = static_cast<u16>(n + 1);
        }
    }
    if (!write_counted(g, dest, c)) return;
    m.set_return(status);
}

// NTSTATUS RtlInitUnicodeStringEx(PUNICODE_STRING, PCWSTR). probe
// "InitUnicodeStringEx len32767": more than 32766 characters is
// STATUS_NAME_TOO_LONG with {0, 0, SourceString}.
void init_unicode_ex(Marshaler& m) {
    Guest g(m);
    const GuestAddr dest = m.arg_ptr(0), src = m.arg_ptr(1);
    Counted c;
    u32 status = kSuccess;
    if (src != 0) {
        u64 n = 0;
        if (!g.strlen16(src, n)) return;
        c.buffer = src;
        if (n > 32766) {
            status = kNameTooLong;
        } else {
            c.length = static_cast<u16>(n * 2);
            c.maximum = static_cast<u16>(n * 2 + 2);
        }
    }
    if (!write_counted(g, dest, c)) return;
    m.set_return(status);
}

// =============================================================================
// Free
// =============================================================================

// VOID RtlFreeAnsiString / RtlFreeUTF8String: free Buffer and zero the whole
// structure (probe "FreeAnsi after": x64 zeroes the padding too); a NULL
// Buffer leaves the structure alone. RtlFreeOemString frees Buffer but
// leaves every field as it was (probe "FreeOem after").
void free_narrow(NtdllExtManager& mgr, Marshaler& m, bool zero_structure) {
    Guest g(m);
    const GuestAddr s = m.arg_ptr(0);
    GuestAddr buffer = 0;
    if (!g.rptr(buffer_field(g, s), buffer)) return;
    if (buffer == 0) return;
    if (!heap_free(mgr, m, buffer)) return;
    if (!zero_structure) return;
    (void)g.wptr(s, 0);
    if (g.x64()) (void)g.wptr(s + 8, 0);
    else (void)g.w32(s + 4, 0);
}

// =============================================================================
// Comparison
// =============================================================================

i32 compare_bytes(const std::vector<u8>& a, const std::vector<u8>& b, bool ci) {
    const usize n = std::min(a.size(), b.size());
    for (usize i = 0; i < n; ++i) {
        const u8 x = ci ? upper_char(a[i]) : a[i];
        const u8 y = ci ? upper_char(b[i]) : b[i];
        if (x != y) return static_cast<i32>(x) - static_cast<i32>(y);
    }
    return static_cast<i32>(a.size()) - static_cast<i32>(b.size());
}

i32 compare_units(const std::vector<u16>& a, const std::vector<u16>& b, bool ci) {
    const usize n = std::min(a.size(), b.size());
    for (usize i = 0; i < n; ++i) {
        const u16 x = ci ? rtl_upcase(a[i]) : a[i];
        const u16 y = ci ? rtl_upcase(b[i]) : b[i];
        if (x != y) return static_cast<i32>(x) - static_cast<i32>(y);
    }
    return static_cast<i32>(a.size()) - static_cast<i32>(b.size());
}

bool read_bytes_of(Guest& g, GuestAddr s, std::vector<u8>& out, Counted* fields = nullptr) {
    Counted c;
    if (!read_counted(g, s, c)) return false;
    if (fields) *fields = c;
    return g.rbytes(c.buffer, out, c.length);
}

bool read_units_of(Guest& g, GuestAddr s, std::vector<u16>& out, Counted* fields = nullptr) {
    Counted c;
    if (!read_counted(g, s, c)) return false;
    if (fields) *fields = c;
    return g.runits(c.buffer, out, c.length / 2);
}

// LONG RtlCompareString(const STRING*, const STRING*, BOOLEAN). probe
// "CmpStr": the first differing byte pair as unsigned values (RtlUpperChar
// applied for CaseInSensitive), else Length1 - Length2.
void compare_string(Marshaler& m) {
    Guest g(m);
    std::vector<u8> a, b;
    if (!read_bytes_of(g, m.arg_ptr(0), a) || !read_bytes_of(g, m.arg_ptr(1), b)) return;
    m.set_return(static_cast<u32>(compare_bytes(a, b, arg_u8(m, 2) != 0)));
}

// LONG RtlCompareUnicodeString. probe "CmpU": the first differing UTF-16 unit
// pair (RtlUpcaseUnicodeChar for CaseInSensitive), else the difference in
// whole characters (Length / 2; an odd last byte is not compared).
void compare_unicode_string(Marshaler& m) {
    Guest g(m);
    std::vector<u16> a, b;
    if (!read_units_of(g, m.arg_ptr(0), a) || !read_units_of(g, m.arg_ptr(1), b)) return;
    m.set_return(static_cast<u32>(compare_units(a, b, arg_u8(m, 2) != 0)));
}

// LONG RtlCompareUnicodeStrings(PCWCH, SIZE_T, PCWCH, SIZE_T, BOOLEAN).
void compare_unicode_strings(Marshaler& m) {
    Guest g(m);
    const u64 mask = m.cpu_is_64bit() ? ~u64{0} : 0xFFFFFFFFull;
    const u64 n1 = m.arg(1) & mask, n2 = m.arg(3) & mask;
    std::vector<u16> a, b;
    if (!g.runits(m.arg_ptr(0), a, n1) || !g.runits(m.arg_ptr(2), b, n2)) return;
    m.set_return(static_cast<u32>(compare_units(a, b, arg_u8(m, 4) != 0)));
}

// BOOLEAN RtlEqualString / RtlPrefixString.
void equal_or_prefix_string(Marshaler& m, bool prefix) {
    Guest g(m);
    std::vector<u8> a, b;
    if (!read_bytes_of(g, m.arg_ptr(0), a) || !read_bytes_of(g, m.arg_ptr(1), b)) return;
    const bool ci = arg_u8(m, 2) != 0;
    if (prefix ? a.size() > b.size() : a.size() != b.size()) { m.set_return(0); return; }
    for (usize i = 0; i < a.size(); ++i) {
        const u8 x = ci ? upper_char(a[i]) : a[i];
        const u8 y = ci ? upper_char(b[i]) : b[i];
        if (x != y) { m.set_return(0); return; }
    }
    m.set_return(1);
}

// BOOLEAN RtlEqualUnicodeString / RtlPrefixUnicodeString. probe "EqU oddhi":
// a case-sensitive test compares Length (String1's for a prefix) bytes; a
// case-insensitive one compares (Length + 1) / 2 whole characters, so an odd
// last byte brings in its full character.
void equal_or_prefix_unicode(Marshaler& m, bool prefix) {
    Guest g(m);
    Counted a, b;
    if (!read_counted(g, m.arg_ptr(0), a) || !read_counted(g, m.arg_ptr(1), b)) return;
    const bool ci = arg_u8(m, 2) != 0;
    if (prefix ? a.length > b.length : a.length != b.length) { m.set_return(0); return; }
    if (!ci) {
        std::vector<u8> x, y;
        if (!g.rbytes(a.buffer, x, a.length) || !g.rbytes(b.buffer, y, a.length)) return;
        m.set_return(x == y ? 1 : 0);
        return;
    }
    const usize chars = (a.length + 1u) / 2u;
    std::vector<u16> x, y;
    if (!g.runits(a.buffer, x, chars) || !g.runits(b.buffer, y, chars)) return;
    for (usize i = 0; i < chars; ++i) {
        if (rtl_upcase(x[i]) != rtl_upcase(y[i])) { m.set_return(0); return; }
    }
    m.set_return(1);
}

// =============================================================================
// Copy / append / upper
// =============================================================================

// VOID RtlCopyString(PSTRING, const STRING*). probe "CopyString": copies
// min(Source.Length, Destination.MaximumLength) bytes, never NUL-terminates;
// a NULL source sets Length 0.
void copy_string(Marshaler& m) {
    Guest g(m);
    const GuestAddr dest = m.arg_ptr(0), src = m.arg_ptr(1);
    Counted d;
    if (!read_counted(g, dest, d)) return;
    if (src == 0) { (void)write_length(g, dest, 0); return; }
    std::vector<u8> bytes;
    Counted s;
    if (!read_counted(g, src, s)) return;
    const u16 n = std::min(s.length, d.maximum);
    if (!g.rbytes(s.buffer, bytes, n) || !g.wbytes(d.buffer, bytes.data(), n)) return;
    (void)write_length(g, dest, n);
}

// The UNICODE_STRING terminator rule shared by copy and append: probe
// "CopyU M=11": a NUL is stored at Buffer[Length / 2] only when
// Length + 2 <= MaximumLength.
bool terminate_unicode(Guest& g, const Counted& d, u16 length) {
    if (static_cast<u32>(length) + 2u > d.maximum) return true;
    return g.w16(d.buffer + (length / 2u) * 2u, 0);
}

// VOID RtlCopyUnicodeString(PUNICODE_STRING, PCUNICODE_STRING).
void copy_unicode_string(Marshaler& m) {
    Guest g(m);
    const GuestAddr dest = m.arg_ptr(0), src = m.arg_ptr(1);
    Counted d;
    if (!read_counted(g, dest, d)) return;
    if (src == 0) { (void)write_length(g, dest, 0); return; }
    Counted s;
    std::vector<u8> bytes;
    if (!read_counted(g, src, s)) return;
    const u16 n = std::min(s.length, d.maximum);
    if (!g.rbytes(s.buffer, bytes, n) || !g.wbytes(d.buffer, bytes.data(), n)) return;
    if (!write_length(g, dest, n)) return;
    (void)terminate_unicode(g, d, n);
}

// NTSTATUS RtlAppendStringToString / RtlAppendAsciizToString: bytes go at
// Buffer + Length, no terminator; STATUS_BUFFER_TOO_SMALL leaves the
// destination untouched; an empty or NULL source is a success.
void append_narrow(Marshaler& m, const std::vector<u8>& src) {
    Guest g(m);
    const GuestAddr dest = m.arg_ptr(0);
    Counted d;
    if (!read_counted(g, dest, d)) return;
    if (src.empty()) { m.set_return(kSuccess); return; }
    if (d.length + src.size() > d.maximum) { m.set_return(kBufferTooSmall); return; }
    if (!g.wbytes(d.buffer + d.length, src.data(), src.size())) return;
    if (!write_length(g, dest, static_cast<u16>(d.length + src.size()))) return;
    m.set_return(kSuccess);
}

// NTSTATUS RtlAppendUnicodeStringToString / RtlAppendUnicodeToString. probe
// "AppendUStr odddst": the source goes at &Buffer[Length / 2] (whole
// characters), Length grows by the source's byte count, and the terminator
// rule of terminate_unicode applies.
void append_unicode(Marshaler& m, const std::vector<u8>& src) {
    Guest g(m);
    const GuestAddr dest = m.arg_ptr(0);
    Counted d;
    if (!read_counted(g, dest, d)) return;
    if (src.empty()) { m.set_return(kSuccess); return; }
    if (d.length + src.size() > d.maximum) { m.set_return(kBufferTooSmall); return; }
    const u16 length = static_cast<u16>(d.length + src.size());
    if (!g.wbytes(d.buffer + (d.length / 2u) * 2u, src.data(), src.size())) return;
    if (!write_length(g, dest, length)) return;
    if (!terminate_unicode(g, d, length)) return;
    m.set_return(kSuccess);
}

// VOID RtlUpperString(PSTRING, const STRING*): min(Source.Length,
// Destination.MaximumLength) bytes through RtlUpperChar, no terminator.
void upper_string(Marshaler& m) {
    Guest g(m);
    const GuestAddr dest = m.arg_ptr(0);
    Counted d, s;
    std::vector<u8> bytes;
    if (!read_counted(g, dest, d) || !read_counted(g, m.arg_ptr(1), s)) return;
    const u16 n = std::min(s.length, d.maximum);
    if (!g.rbytes(s.buffer, bytes, n)) return;
    for (auto& b : bytes) b = upper_char(b);
    if (!g.wbytes(d.buffer, bytes.data(), n)) return;
    (void)write_length(g, dest, n);
}

// =============================================================================
// Create / duplicate / erase
// =============================================================================

// BOOLEAN RtlCreateUnicodeString(PUNICODE_STRING, PCWSTR). probe
// "CreateU 32767": more than 32766 characters is FALSE with the destination
// untouched; MaximumLength = Length + 2 and the copy is NUL-terminated.
void create_unicode_string(NtdllExtManager& mgr, Marshaler& m) {
    Guest g(m);
    const GuestAddr dest = m.arg_ptr(0), src = m.arg_ptr(1);
    u64 n = 0;
    if (!g.strlen16(src, n)) return;
    if (n > 32766) { m.set_return(0); return; }
    std::vector<u8> bytes;
    if (!g.rbytes(src, bytes, (n + 1) * 2)) return;
    const GuestAddr block = heap_alloc(mgr, (n + 1) * 2);
    if (block == 0) { m.set_return(0); return; }
    if (!g.wbytes(block, bytes.data(), bytes.size())) return;
    if (!write_counted(g, dest, Counted{static_cast<u16>(n * 2), static_cast<u16>(n * 2 + 2), block})) return;
    m.set_return(1);
}

bool valid_unicode(const Counted& c) {
    // probe "Validate": odd Length or MaximumLength, Length > MaximumLength,
    // or a NULL Buffer with either length nonzero is invalid.
    if ((c.length & 1) || (c.maximum & 1) || c.length > c.maximum) return false;
    if (c.buffer == 0 && (c.length != 0 || c.maximum != 0)) return false;
    return true;
}

// NTSTATUS RtlValidateUnicodeString(ULONG Flags, PCUNICODE_STRING). Flags
// must be 0; a NULL string is valid (probe "Validate null").
void validate_unicode_string(Marshaler& m) {
    Guest g(m);
    if (m.arg32(0) != 0) { m.set_return(kInvalidParameter); return; }
    const GuestAddr s = m.arg_ptr(1);
    if (s == 0) { m.set_return(kSuccess); return; }
    Counted c;
    if (!read_counted(g, s, c)) return;
    m.set_return(valid_unicode(c) ? kSuccess : kInvalidParameter);
}

// NTSTATUS RtlDuplicateUnicodeString(ULONG Flags, PCUNICODE_STRING Source,
// PUNICODE_STRING Destination). Flags: RTL_DUPLICATE_UNICODE_STRING_NULL_
// TERMINATE (1), _ALLOCATE_NULL_STRING (2, only with 1). probe "Dup": other
// bits, flag 2 alone, a NULL destination or an invalid source (as
// RtlValidateUnicodeString) are STATUS_INVALID_PARAMETER; a NULL source is
// empty; an empty source without flag 2 is {0, 0, NULL}; Length + 2 over
// 0xFFFF is STATUS_NAME_TOO_LONG.
void duplicate_unicode_string(NtdllExtManager& mgr, Marshaler& m) {
    Guest g(m);
    const u32 flags = m.arg32(0);
    const GuestAddr src = m.arg_ptr(1), dest = m.arg_ptr(2);
    if ((flags & ~3u) != 0 || flags == 2 || dest == 0) { m.set_return(kInvalidParameter); return; }
    Counted s;
    if (src != 0 && !read_counted(g, src, s)) return;
    if (!valid_unicode(s)) { m.set_return(kInvalidParameter); return; }
    if (s.length == 0 && (flags & 2) == 0) {
        if (write_counted(g, dest, Counted{})) m.set_return(kSuccess);
        return;
    }
    const u32 size = s.length + ((flags & 1) ? 2u : 0u);
    if (size > 0xFFFF) { m.set_return(kNameTooLong); return; }
    std::vector<u8> bytes;
    if (!g.rbytes(s.buffer, bytes, s.length)) return;
    if (flags & 1) { bytes.push_back(0); bytes.push_back(0); }
    const GuestAddr block = heap_alloc(mgr, size);
    if (block == 0) { m.set_return(kNoMemory); return; }
    if (!g.wbytes(block, bytes.data(), bytes.size())) return;
    if (!write_counted(g, dest, Counted{s.length, static_cast<u16>(size), block})) return;
    m.set_return(kSuccess);
}

// VOID RtlEraseUnicodeString(PUNICODE_STRING). probe "Erase": zeroes
// MaximumLength bytes of Buffer and sets Length 0; a NULL Buffer leaves the
// structure untouched.
void erase_unicode_string(Marshaler& m) {
    Guest g(m);
    const GuestAddr s = m.arg_ptr(0);
    Counted c;
    if (!read_counted(g, s, c)) return;
    if (c.buffer == 0) return;
    std::vector<u8> zeros(c.maximum, 0);
    if (!g.wbytes(c.buffer, zeros.data(), zeros.size())) return;
    (void)write_length(g, s, 0);
}

// =============================================================================
// Search
// =============================================================================

// NTSTATUS RtlFindCharInUnicodeString(ULONG Flags, PCUNICODE_STRING
// StringToSearch, PCUNICODE_STRING CharSet, PUSHORT NonInclusivePrefixLength).
// Flags: START_AT_END 1, COMPLEMENT_CHAR_SET 2, CASE_INSENSITIVE 4. probe
// "FindChar": a NULL output, other flag bits or an odd StringToSearch length
// are STATUS_INVALID_PARAMETER; the output is zeroed first; a forward match
// at index i reports (i + 1) * 2, a match from the end reports i * 2;
// nothing found is STATUS_NOT_FOUND.
void find_char_in_unicode_string(Marshaler& m) {
    Guest g(m);
    const u32 flags = m.arg32(0);
    const GuestAddr out = m.arg_ptr(3);
    if (out == 0) { m.set_return(kInvalidParameter); return; }
    if (!g.w16(out, 0)) return;
    if (flags & ~7u) { m.set_return(kInvalidParameter); return; }
    Counted s;
    std::vector<u16> text, set;
    if (!read_counted(g, m.arg_ptr(1), s)) return;
    if (s.length & 1) { m.set_return(kInvalidParameter); return; }
    if (!g.runits(s.buffer, text, s.length / 2) || !read_units_of(g, m.arg_ptr(2), set)) return;
    const bool ci = flags & 4, complement = flags & 2;
    auto in_set = [&](u16 c) {
        for (u16 x : set) {
            if (ci ? rtl_upcase(x) == rtl_upcase(c) : x == c) return true;
        }
        return false;
    };
    auto matches = [&](u16 c) { return in_set(c) != complement; };
    if (flags & 1) {
        for (usize i = text.size(); i-- > 0;) {
            if (matches(text[i])) {
                if (g.w16(out, static_cast<u16>(i * 2))) m.set_return(kSuccess);
                return;
            }
        }
    } else {
        for (usize i = 0; i < text.size(); ++i) {
            if (matches(text[i])) {
                if (g.w16(out, static_cast<u16>((i + 1) * 2))) m.set_return(kSuccess);
                return;
            }
        }
    }
    m.set_return(kNotFound);
}

// PWCHAR RtlFindUnicodeSubstring(PCUNICODE_STRING FullString,
// PCUNICODE_STRING SearchString, BOOLEAN CaseInSensitive). probe "FindSub":
// the first occurrence (whole characters of both strings); an empty search
// string matches at FullString->Buffer; none is NULL.
void find_unicode_substring(Marshaler& m) {
    Guest g(m);
    Counted f;
    std::vector<u16> full, sub;
    if (!read_counted(g, m.arg_ptr(0), f) || !g.runits(f.buffer, full, f.length / 2) ||
        !read_units_of(g, m.arg_ptr(1), sub)) return;
    const bool ci = arg_u8(m, 2) != 0;
    if (sub.empty()) { m.set_return(f.buffer); return; }
    if (sub.size() > full.size()) { m.set_return(0); return; }
    for (usize i = 0; i + sub.size() <= full.size(); ++i) {
        bool same = true;
        for (usize k = 0; k < sub.size() && same; ++k) {
            same = ci ? rtl_upcase(full[i + k]) == rtl_upcase(sub[k]) : full[i + k] == sub[k];
        }
        if (same) { m.set_return(f.buffer + i * 2); return; }
    }
    m.set_return(0);
}

// =============================================================================
// GUID text
// =============================================================================

// NTSTATUS RtlStringFromGUIDEx(REFGUID, PUNICODE_STRING, BOOLEAN Allocate);
// RtlStringFromGUID is the allocating form. probe "StrFromGUID": lowercase
// "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}", Length 76, MaximumLength 78,
// NUL-terminated; a caller buffer under 78 bytes is STATUS_BUFFER_TOO_SMALL
// with the string untouched.
void string_from_guid(NtdllExtManager& mgr, Marshaler& m, bool allocate) {
    Guest g(m);
    const GuestAddr guid = m.arg_ptr(0), dest = m.arg_ptr(1);
    std::vector<u8> raw;
    if (!g.rbytes(guid, raw, 16)) return;
    const auto text = format_guid_text(std::span<const u8, 16>(raw.data(), 16),
                                       GuidTextForm::BracedLower);
    std::vector<u16> units(text.begin(), text.end());
    units.push_back(0);
    Counted d;
    if (allocate) {
        d.buffer = heap_alloc(mgr, 78);
        if (d.buffer == 0) { m.set_return(kNoMemory); return; }
        d.maximum = 78;
    } else {
        if (!read_counted(g, dest, d)) return;
        if (d.maximum < 78) { m.set_return(kBufferTooSmall); return; }
    }
    d.length = 76;
    if (!g.wunits(d.buffer, units.data(), units.size())) return;
    if (!(allocate ? write_counted(g, dest, d) : write_length(g, dest, 76))) return;
    m.set_return(kSuccess);
}

int hex_value(u16 c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// NTSTATUS RtlGUIDFromString(PCUNICODE_STRING, GUID*). probe "GUIDFromStr":
// exactly "{8-4-4-4-12}" hex digits (either case); Data1, Data2 and Data3
// are stored as each field parses, Data4 only once the closing brace and the
// character after it (which must be NUL when Length covers it) check out;
// any mismatch is STATUS_INVALID_PARAMETER.
void guid_from_string(Marshaler& m) {
    Guest g(m);
    const GuestAddr out = m.arg_ptr(1);
    std::vector<u16> s;
    if (!read_units_of(g, m.arg_ptr(0), s)) return;
    usize pos = 0;
    auto expect = [&](u16 c) { return pos < s.size() && s[pos++] == c; };
    auto hex = [&](unsigned digits, u32& v) {
        v = 0;
        for (unsigned i = 0; i < digits; ++i) {
            if (pos >= s.size()) return false;
            const int d = hex_value(s[pos++]);
            if (d < 0) return false;
            v = (v << 4) | static_cast<u32>(d);
        }
        return true;
    };
    u32 v = 0;
    auto fail = [&] { m.set_return(kInvalidParameter); };
    if (!expect('{') || !hex(8, v)) return fail();
    if (!g.w32(out, v)) return;
    if (!expect('-') || !hex(4, v)) return fail();
    if (!g.w16(out + 4, static_cast<u16>(v))) return;
    if (!expect('-') || !hex(4, v)) return fail();
    if (!g.w16(out + 6, static_cast<u16>(v))) return;
    u8 data4[8];
    if (!expect('-')) return fail();
    for (unsigned i = 0; i < 8; ++i) {
        if (i == 2 && !expect('-')) return fail();
        if (!hex(2, v)) return fail();
        data4[i] = static_cast<u8>(v);
    }
    if (!expect('}')) return fail();
    if (pos < s.size() && s[pos] != 0) return fail();
    if (!g.wbytes(out + 8, data4, 8)) return;
    m.set_return(kSuccess);
}

// =============================================================================
// Hash
// =============================================================================

// NTSTATUS RtlHashUnicodeString(PCUNICODE_STRING, BOOLEAN CaseInSensitive,
// ULONG HashAlgorithm, PULONG HashValue). wdm.h: HASH_STRING_ALGORITHM_
// DEFAULT 0, _X65599 1. probe "Hash": both are x65599 (h = h * 65599 + c over
// whole characters, RtlUpcaseUnicodeChar when case-insensitive); a NULL
// string or output is STATUS_INVALID_PARAMETER; any other algorithm stores
// 0 and is STATUS_INVALID_PARAMETER.
void hash_unicode_string(Marshaler& m) {
    Guest g(m);
    const GuestAddr s = m.arg_ptr(0), out = m.arg_ptr(3);
    const u32 algorithm = m.arg32(2);
    if (s == 0 || out == 0) { m.set_return(kInvalidParameter); return; }
    if (!g.w32(out, 0)) return;
    if (algorithm != 0 && algorithm != 1) { m.set_return(kInvalidParameter); return; }
    std::vector<u16> units;
    if (!read_units_of(g, s, units)) return;
    const bool ci = arg_u8(m, 1) != 0;
    u32 h = 0;
    for (u16 c : units) h = h * 65599u + (ci ? rtl_upcase(c) : c);
    if (!g.w32(out, h)) return;
    m.set_return(kSuccess);
}

// =============================================================================
// Integer text
// =============================================================================

bool valid_base(u32 base) { return base == 0 || base == 2 || base == 8 || base == 10 || base == 16; }

// The RtlCharToInteger grammar (probe "CharToInt"): skip characters <= ' ',
// one optional sign, then for Base 0 a lowercase "0x" / "0o" / "0b" prefix
// (anything else is decimal), then digits of the base until the first
// non-digit, accumulating modulo 2^32; a '-' negates. No overflow error.
template <typename Ch>
u32 parse_integer(const std::vector<Ch>& s, u32 base) {
    usize i = 0;
    while (i < s.size() && s[i] != 0 && s[i] <= ' ') ++i;
    bool negative = false;
    if (i < s.size() && (s[i] == '-' || s[i] == '+')) negative = s[i++] == '-';
    if (base == 0) {
        base = 10;
        if (i + 1 < s.size() && s[i] == '0') {
            if (s[i + 1] == 'x') { base = 16; i += 2; }
            else if (s[i + 1] == 'o') { base = 8; i += 2; }
            else if (s[i + 1] == 'b') { base = 2; i += 2; }
        }
    }
    u32 value = 0;
    for (; i < s.size(); ++i) {
        const int d = hex_value(static_cast<u16>(s[i]));
        if (d < 0 || static_cast<u32>(d) >= base) break;
        value = value * base + static_cast<u32>(d);
    }
    return negative ? 0u - value : value;
}

// NTSTATUS RtlCharToInteger(PCSZ, ULONG Base, PULONG Value): a base other
// than 0/2/8/10/16 is STATUS_INVALID_PARAMETER with Value untouched.
void char_to_integer(Marshaler& m) {
    Guest g(m);
    const GuestAddr s = m.arg_ptr(0), out = m.arg_ptr(2);
    const u32 base = m.arg32(1);
    if (!valid_base(base)) { m.set_return(kInvalidParameter); return; }
    u64 n = 0;
    std::vector<u8> text;
    if (!g.strlen8(s, n) || !g.rbytes(s, text, n)) return;
    if (!g.w32(out, parse_integer(text, base))) return;
    m.set_return(kSuccess);
}

// NTSTATUS RtlUnicodeStringToInteger(PCUNICODE_STRING, ULONG Base, PULONG
// Value). probe "UStrToInt": Value is zeroed first; an empty or odd-length
// string or a bad base is STATUS_INVALID_PARAMETER; parsing stops at the
// end of the string.
void unicode_string_to_integer(Marshaler& m) {
    Guest g(m);
    const GuestAddr out = m.arg_ptr(2);
    const u32 base = m.arg32(1);
    if (!g.w32(out, 0)) return;
    Counted c;
    if (!read_counted(g, m.arg_ptr(0), c)) return;
    if (c.length == 0 || (c.length & 1) || !valid_base(base)) { m.set_return(kInvalidParameter); return; }
    std::vector<u16> text;
    if (!g.runits(c.buffer, text, c.length / 2)) return;
    if (!g.w32(out, parse_integer(text, base))) return;
    m.set_return(kSuccess);
}

std::string format_integer(u64 value, u32 base) {
    if (base == 0) base = 10;
    std::string digits;
    do {
        digits.push_back("0123456789ABCDEF"[value % base]);
        value /= base;
    } while (value != 0);
    std::reverse(digits.begin(), digits.end());
    return digits;
}

// RtlIntegerToChar / RtlLargeIntegerToChar (probe "IntToChar"): uppercase
// digits; fewer than the digit count in the (signed) OutputLength is
// STATUS_BUFFER_OVERFLOW; a NUL follows only when there is room. The
// routine catches a bad String pointer itself and returns
// STATUS_ACCESS_VIOLATION (probe "IntToChar nullbuf").
void integer_to_char(Marshaler& m, u64 value, u32 base, i32 output_length, GuestAddr out) {
    if (!(base == 0 || base == 2 || base == 8 || base == 10 || base == 16)) { m.set_return(kInvalidParameter); return; }
    const std::string digits = format_integer(value, base);
    if (output_length < static_cast<i32>(digits.size())) { m.set_return(kBufferOverflow); return; }
    std::vector<u8> bytes(digits.begin(), digits.end());
    if (output_length > static_cast<i32>(digits.size())) bytes.push_back(0);
    if (m.memory().write_bytes(out, bytes.data(), bytes.size()).is_err()) {
        m.set_return(kAccessViolation);
        return;
    }
    m.set_return(kSuccess);
}

// RtlIntegerToUnicodeString / RtlInt64ToUnicodeString (probe "IntToU"): a
// bad base is STATUS_INVALID_PARAMETER; MaximumLength must hold the digits
// and a NUL, else STATUS_BUFFER_OVERFLOW with the string untouched.
void integer_to_unicode(Marshaler& m, u64 value, u32 base, GuestAddr dest) {
    Guest g(m);
    if (!valid_base(base)) { m.set_return(kInvalidParameter); return; }
    Counted d;
    if (!read_counted(g, dest, d)) return;
    const std::string digits = format_integer(value, base);
    const u32 bytes = static_cast<u32>(digits.size()) * 2;
    if (bytes + 2 > d.maximum) { m.set_return(kBufferOverflow); return; }
    std::vector<u16> units(digits.begin(), digits.end());
    units.push_back(0);
    if (!g.wunits(d.buffer, units.data(), units.size()) || !write_length(g, dest, static_cast<u16>(bytes))) return;
    m.set_return(kSuccess);
}

// =============================================================================
// Export handlers with inline bodies
// =============================================================================

void ntdll_RtlUpcaseUnicodeChar(Marshaler& m) { m.set_return(rtl_upcase(static_cast<u16>(m.arg32(0)))); }
void ntdll_RtlDowncaseUnicodeChar(Marshaler& m) { m.set_return(downcase(static_cast<u16>(m.arg32(0)))); }
void ntdll_RtlUpperChar(Marshaler& m) { m.set_return(upper_char(static_cast<u8>(m.arg32(0)))); }
void ntdll_RtlFreeAnsiString(Marshaler& m, NtdllExtManager& mgr) { free_narrow(mgr, m, true); }
void ntdll_RtlFreeUTF8String(Marshaler& m, NtdllExtManager& mgr) { free_narrow(mgr, m, true); }
void ntdll_RtlFreeOemString(Marshaler& m, NtdllExtManager& mgr) { free_narrow(mgr, m, false); }
void ntdll_RtlEqualString(Marshaler& m) { equal_or_prefix_string(m, false); }
void ntdll_RtlPrefixString(Marshaler& m) { equal_or_prefix_string(m, true); }
void ntdll_RtlEqualUnicodeString(Marshaler& m) { equal_or_prefix_unicode(m, false); }
void ntdll_RtlPrefixUnicodeString(Marshaler& m) { equal_or_prefix_unicode(m, true); }

void ntdll_RtlAppendStringToString(Marshaler& m) {
        Guest g(m);
        std::vector<u8> src;
        if (!read_bytes_of(g, m.arg_ptr(1), src)) return;
        append_narrow(m, src);
}

void ntdll_RtlAppendAsciizToString(Marshaler& m) {
        Guest g(m);
        std::vector<u8> src;
        const GuestAddr s = m.arg_ptr(1);
        u64 n = 0;
        if (s != 0 && (!g.strlen8(s, n) || !g.rbytes(s, src, n))) return;
        append_narrow(m, src);
}

void ntdll_RtlAppendUnicodeStringToString(Marshaler& m) {
        Guest g(m);
        std::vector<u8> src;
        if (!read_bytes_of(g, m.arg_ptr(1), src)) return;
        append_unicode(m, src);
}

void ntdll_RtlAppendUnicodeToString(Marshaler& m) {
        Guest g(m);
        std::vector<u8> src;
        const GuestAddr s = m.arg_ptr(1);
        u64 n = 0;
        if (s != 0 && (!g.strlen16(s, n) || !g.rbytes(s, src, n * 2))) return;
        append_unicode(m, src);
}

void ntdll_RtlStringFromGUID(Marshaler& m, NtdllExtManager& mgr) { string_from_guid(mgr, m, true); }
void ntdll_RtlStringFromGUIDEx(Marshaler& m, NtdllExtManager& mgr) { string_from_guid(mgr, m, (m.arg32(2) & 0xFF) != 0); }

void ntdll_RtlIntegerToChar(Marshaler& m) {
        integer_to_char(m, m.arg32(0), m.arg32(1), static_cast<i32>(m.arg32(2)), m.arg_ptr(3));
}

void ntdll_RtlLargeIntegerToChar(Marshaler& m) {
        Guest g(m);
        u64 value = 0;
        if (!g.r64(m.arg_ptr(0), value)) return;
        integer_to_char(m, value, m.arg32(1), static_cast<i32>(m.arg32(2)), m.arg_ptr(3));
}

void ntdll_RtlIntegerToUnicodeString(Marshaler& m) {
        integer_to_unicode(m, m.arg32(0), m.arg32(1), m.arg_ptr(2));
}

// ULONGLONG Value takes two stack slots on x86 (low dword first).
void ntdll_RtlInt64ToUnicodeString(Marshaler& m) {
        if (m.cpu_is_64bit()) {
            integer_to_unicode(m, m.arg(0), m.arg32(1), m.arg_ptr(2));
        } else {
            const u64 value = (m.arg(0) & 0xFFFFFFFFull) | ((m.arg(1) & 0xFFFFFFFFull) << 32);
            integer_to_unicode(m, value, m.arg32(2), static_cast<GuestAddr>(m.arg32(3)));
        }
}

// Every export is NTAPI (__stdcall on x86); the last field is the x86
// argument byte count. Order is registration order (thunk addresses).
constexpr ExportRow<NtdllExtManager> kRtlStringExports[] = {
    row<NtdllExtManager, init_narrow>("RtlInitString", 0, 8),
    row<NtdllExtManager, init_narrow>("RtlInitAnsiString", 0, 8),
    row<NtdllExtManager, init_narrow>("RtlInitUTF8String", 0, 8),
    row<NtdllExtManager, init_narrow_ex>("RtlInitStringEx", 0, 8),
    row<NtdllExtManager, init_narrow_ex>("RtlInitAnsiStringEx", 0, 8),
    row<NtdllExtManager, init_narrow_ex>("RtlInitUTF8StringEx", 0, 8),
    row<NtdllExtManager, init_unicode_ex>("RtlInitUnicodeStringEx", 0, 8),
    row<NtdllExtManager, ntdll_RtlUpcaseUnicodeChar>("RtlUpcaseUnicodeChar", 0, 4),
    row<NtdllExtManager, ntdll_RtlDowncaseUnicodeChar>("RtlDowncaseUnicodeChar", 0, 4),
    row<NtdllExtManager, ntdll_RtlUpperChar>("RtlUpperChar", 0, 4),
    row<NtdllExtManager, ntdll_RtlFreeAnsiString>("RtlFreeAnsiString", 0, 4),
    row<NtdllExtManager, ntdll_RtlFreeUTF8String>("RtlFreeUTF8String", 0, 4),
    row<NtdllExtManager, ntdll_RtlFreeOemString>("RtlFreeOemString", 0, 4),
    row<NtdllExtManager, compare_string>("RtlCompareString", 0, 12),
    row<NtdllExtManager, compare_unicode_string>("RtlCompareUnicodeString", 0, 12),
    row<NtdllExtManager, compare_unicode_strings>("RtlCompareUnicodeStrings", 0, 20),
    row<NtdllExtManager, ntdll_RtlEqualString>("RtlEqualString", 0, 12),
    row<NtdllExtManager, ntdll_RtlPrefixString>("RtlPrefixString", 0, 12),
    row<NtdllExtManager, ntdll_RtlEqualUnicodeString>("RtlEqualUnicodeString", 0, 12),
    row<NtdllExtManager, ntdll_RtlPrefixUnicodeString>("RtlPrefixUnicodeString", 0, 12),
    row<NtdllExtManager, copy_string>("RtlCopyString", 0, 8),
    row<NtdllExtManager, copy_unicode_string>("RtlCopyUnicodeString", 0, 8),
    row<NtdllExtManager, ntdll_RtlAppendStringToString>("RtlAppendStringToString", 0, 8),
    row<NtdllExtManager, ntdll_RtlAppendAsciizToString>("RtlAppendAsciizToString", 0, 8),
    row<NtdllExtManager, ntdll_RtlAppendUnicodeStringToString>("RtlAppendUnicodeStringToString", 0, 8),
    row<NtdllExtManager, ntdll_RtlAppendUnicodeToString>("RtlAppendUnicodeToString", 0, 8),
    row<NtdllExtManager, upper_string>("RtlUpperString", 0, 8),
    row<NtdllExtManager, create_unicode_string>("RtlCreateUnicodeString", 0, 8),
    row<NtdllExtManager, validate_unicode_string>("RtlValidateUnicodeString", 0, 8),
    row<NtdllExtManager, duplicate_unicode_string>("RtlDuplicateUnicodeString", 0, 12),
    row<NtdllExtManager, erase_unicode_string>("RtlEraseUnicodeString", 0, 4),
    row<NtdllExtManager, find_char_in_unicode_string>("RtlFindCharInUnicodeString", 0, 16),
    row<NtdllExtManager, find_unicode_substring>("RtlFindUnicodeSubstring", 0, 12),
    row<NtdllExtManager, ntdll_RtlStringFromGUID>("RtlStringFromGUID", 0, 8),
    row<NtdllExtManager, ntdll_RtlStringFromGUIDEx>("RtlStringFromGUIDEx", 0, 12),
    row<NtdllExtManager, guid_from_string>("RtlGUIDFromString", 0, 8),
    row<NtdllExtManager, hash_unicode_string>("RtlHashUnicodeString", 0, 16),
    row<NtdllExtManager, char_to_integer>("RtlCharToInteger", 0, 12),
    row<NtdllExtManager, unicode_string_to_integer>("RtlUnicodeStringToInteger", 0, 12),
    row<NtdllExtManager, ntdll_RtlIntegerToChar>("RtlIntegerToChar", 0, 16),
    row<NtdllExtManager, ntdll_RtlLargeIntegerToChar>("RtlLargeIntegerToChar", 0, 16),
    row<NtdllExtManager, ntdll_RtlIntegerToUnicodeString>("RtlIntegerToUnicodeString", 0, 12),
    row<NtdllExtManager, ntdll_RtlInt64ToUnicodeString>("RtlInt64ToUnicodeString", 0, 16),
};

}  // namespace

}  // namespace vitreo::winapi::rtl_str

namespace vitreo::winapi::inline ntdll {

using namespace rtl_str;

// Appended name-only at the end of the extended table (see
// ntdll_registration_debug_slist_thread_start.cpp): ordinals of earlier
// entries are unchanged. Every export is NTAPI (__stdcall on x86); the last
// field is the x86 argument byte count.
void append_rtl_string_exports(NtdllExtManager& mgr, DllExports& exports) {
    append_rows(exports, kRtlStringExports, mgr);
    append_rtl_conversion_exports(mgr, exports);
}

}  // namespace vitreo::winapi::ntdll
