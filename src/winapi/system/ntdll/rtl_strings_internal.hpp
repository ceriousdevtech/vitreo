// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file rtl_strings_internal.hpp
/// @brief Shared helpers of ntdll's Rtl counted-string family
///        (rtl_strings.cpp, rtl_string_conversions.cpp).
///
/// Contract sources: Microsoft Learn (wdm.h / ntifs.h / winternl.h Rtl*
/// string routines, ntnls.h CPTABLEINFO) for the documented surface, and
/// the Windows measurements in tests/oracle_data/rtl_strings_probe.c,
/// rtl_strings_detail_probe.c, rtl_is_text_unicode_probe.c and
/// rtl_is_text_unicode_tail_probe.c (x64 .expected and .x86.expected; the
/// two bitnesses agree on every value) for everything Learn leaves open.
///
/// Every counted string (STRING, ANSI_STRING, OEM_STRING, UTF8_STRING,
/// UNICODE_STRING) is {USHORT Length; USHORT MaximumLength; PVOID Buffer;}
/// with Buffer at +8 on x64 and +4 on x86. Windows dereferences every
/// pointer these routines take without probing it (the probe's "fault"
/// cases), so an unreadable or unwritable guest address raises the access
/// violation in the guest, as the real routine would take it.

#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"

#include <vitreo/common.hpp>

#include <vector>

namespace vitreo::winapi::rtl_str {

inline constexpr u32 kSuccess = 0x00000000u;
inline constexpr u32 kSomeNotMapped = 0x00000107u;        // STATUS_SOME_NOT_MAPPED
inline constexpr u32 kBufferOverflow = 0x80000005u;       // STATUS_BUFFER_OVERFLOW
inline constexpr u32 kAccessViolation = 0xC0000005u;
inline constexpr u32 kInvalidParameter = 0xC000000Du;
inline constexpr u32 kNoMemory = 0xC0000017u;
inline constexpr u32 kBufferTooSmall = 0xC0000023u;
inline constexpr u32 kInvalidParameter2 = 0xC00000F0u;
inline constexpr u32 kInvalidParameter4 = 0xC00000F2u;
inline constexpr u32 kInvalidParameter5 = 0xC00000F3u;
inline constexpr u32 kNameTooLong = 0xC0000106u;
inline constexpr u32 kUnmappableCharacter = 0xC0000162u;
inline constexpr u32 kNotFound = 0xC0000225u;

/// Guest access with Windows' fault behaviour: the first failed access raises
/// STATUS_ACCESS_VIOLATION for that address and every later access fails, so
/// a routine stops at its first fault exactly as the real code would.
class Guest {
public:
    explicit Guest(Marshaler& m) : m_(m), x64_(m.cpu_is_64bit()) {}

    [[nodiscard]] Marshaler& m() noexcept { return m_; }
    [[nodiscard]] bool x64() const noexcept { return x64_; }
    [[nodiscard]] bool faulted() const noexcept { return faulted_; }
    [[nodiscard]] u32 ptr_size() const noexcept { return x64_ ? 8u : 4u; }

    bool fault(bool write, GuestAddr address) {
        if (!faulted_) {
            faulted_ = true;
            (void)m_.raise_access_violation(write, address);
        }
        return false;
    }
    bool r8(GuestAddr a, u8& v) {
        if (faulted_) return false;
        auto r = m_.read_u8(a);
        if (r.is_err()) return fault(false, a);
        v = r.value();
        return true;
    }
    bool r16(GuestAddr a, u16& v) {
        if (faulted_) return false;
        auto r = m_.read_u16(a);
        if (r.is_err()) return fault(false, a);
        v = r.value();
        return true;
    }
    bool r32(GuestAddr a, u32& v) {
        if (faulted_) return false;
        auto r = m_.read_u32(a);
        if (r.is_err()) return fault(false, a);
        v = r.value();
        return true;
    }
    bool r64(GuestAddr a, u64& v) {
        if (faulted_) return false;
        auto r = m_.read_u64(a);
        if (r.is_err()) return fault(false, a);
        v = r.value();
        return true;
    }
    bool rptr(GuestAddr a, GuestAddr& v) {
        if (faulted_) return false;
        auto r = m_.read_ptr(a);
        if (r.is_err()) return fault(false, a);
        v = r.value();
        return true;
    }
    bool w8(GuestAddr a, u8 v) {
        if (faulted_) return false;
        if (m_.write_u8(a, v).is_err()) return fault(true, a);
        return true;
    }
    bool w16(GuestAddr a, u16 v) {
        if (faulted_) return false;
        if (m_.write_u16(a, v).is_err()) return fault(true, a);
        return true;
    }
    bool w32(GuestAddr a, u32 v) {
        if (faulted_) return false;
        if (m_.write_u32(a, v).is_err()) return fault(true, a);
        return true;
    }
    bool wptr(GuestAddr a, GuestAddr v) {
        if (faulted_) return false;
        if (m_.write_ptr(a, v).is_err()) return fault(true, a);
        return true;
    }
    /// Read n bytes (faulting at the first unreadable byte).
    bool rbytes(GuestAddr a, std::vector<u8>& out, usize n);
    /// Read n UTF-16 units.
    bool runits(GuestAddr a, std::vector<u16>& out, usize n);
    bool wbytes(GuestAddr a, const u8* data, usize n);
    bool wunits(GuestAddr a, const u16* data, usize n);
    /// Length of the NUL-terminated byte / UTF-16 string at a (no limit;
    /// faults like Windows' scan when the string runs into unreadable memory).
    bool strlen8(GuestAddr a, u64& n);
    bool strlen16(GuestAddr a, u64& n);

private:
    Marshaler& m_;
    bool x64_;
    bool faulted_ = false;
};

/// A counted string's three fields.
struct Counted {
    u16 length = 0;
    u16 maximum = 0;
    GuestAddr buffer = 0;
};
[[nodiscard]] inline GuestAddr buffer_field(const Guest& g, GuestAddr s) {
    return s + (g.x64() ? 8u : 4u);
}
bool read_counted(Guest& g, GuestAddr s, Counted& out);
/// Writes Buffer, then Length, then MaximumLength.
bool write_counted(Guest& g, GuestAddr s, const Counted& c);
bool write_length(Guest& g, GuestAddr s, u16 length);

/// The process heap the Rtl string routines allocate from (RtlAllocateHeap
/// semantics, HEAP flags 0). 0 when unavailable or out of memory.
GuestAddr heap_alloc(NtdllExtManager& mgr, u64 size);
/// Free a block those routines returned; a block that is not one raises
/// the heap's own failure exception (as RtlFreeHeap does).
bool heap_free(NtdllExtManager& mgr, Marshaler& m, GuestAddr block);

/// RtlDowncaseUnicodeChar / RtlUpperChar.
[[nodiscard]] u16 downcase(u16 c) noexcept;
[[nodiscard]] u8 upper_char(u8 c) noexcept;

/// Print "[vitreo] UNIMPLEMENTED ntdll!<api>: <what>" once per call site.
void unimplemented_once(const char* api, const char* what);

/// rtl_string_conversions.cpp: the code-page, UTF-8, custom code page and
/// RtlIsTextUnicode exports.
void append_rtl_conversion_exports(NtdllExtManager& mgr, DllExports& exports);

/// BOOLEAN RtlIsTextUnicode(PVOID, INT, PINT): also advapi32's IsTextUnicode,
/// whose BOOL result, lpiResult in/out masking and untouched last error are
/// the same (wine_staples_misc_probe "-- IsTextUnicode" compares the two).
void rtl_is_text_unicode(Marshaler& m);

}  // namespace vitreo::winapi::rtl_str
