// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_string_locale_registration.cpp
/// @brief _itoa_s / _itow_s and the name-returning setlocale family
///        (_create_locale, setlocale, _wsetlocale).
///
/// Split out of crt_string_registration.cpp. Complementary to crt_locale.cpp
/// (CrtLocaleManager); this file holds only the exports that hand a locale
/// name or token back to the guest.

#include "winapi/msvcrt/text/crt_string_registration_internal.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include <memory>
#include <string>
#include <utility>

namespace vitreo::winapi::inline msvcrt {

namespace {
#include "crt_itoa_constants.inc"
#include "../memory/crt_errno_constants.inc"
/// Opaque _locale_t handed out by _create_locale for the C locale. Only ever
/// passed back to the _l-suffixed CRT functions, every one of which behaves as
/// the C locale in Vitreo.
constexpr u64 kCLocaleToken = 0x0C10CA1Eull;
} // namespace

namespace {

/// The secure integer-to-string conversions (_itoa_s, _itow_s, _i64toa_s,
/// _ui64toa_s, _i64tow_s, _ui64tow_s): one Windows-measured algorithm for
/// every width and signedness (_itoa_s probes; the 64-bit forms by
/// tests/winapi/msvcrt/oracle/crt_m1a_probe "a" rows, identical in msvcrt and
/// ucrtbase, x86 = x64):
///   * NULL buffer or size 0 -> EINVAL, nothing written;
///   * buffer[0] = NUL, then size <= (negative ? 2 : 1) -> ERANGE;
///   * radix outside 2..36 -> EINVAL (after the size check);
///   * only a signed value in radix 10 is negative; otherwise the bits are
///     converted unsigned;
///   * digits are stored least-significant first until the buffer runs out;
///     when it does, buffer[0] is reset to NUL and the stored digits stay
///     behind (ERANGE). errno is set before the handler runs.
/// `size` is in characters; a store that faults raises the access violation.
void crt_xtoa_s(Marshaler& m, CrtMemoryManager& mem_mgr, u64 value,
                bool is_signed, unsigned bits, GuestAddr buffer, u64 capacity,
                i32 radix, bool wide) {
    const u64 unit = wide ? 2u : 1u;
    auto store = [&](u64 index, u16 ch) {
        const GuestAddr target = buffer + index * unit;
        const bool ok = wide ? m.write_u16(target, ch).is_ok()
                             : m.write_u8(target, static_cast<u8>(ch)).is_ok();
        if (!ok && m.cpu()) {
            auto& fault = m.cpu()->pending_raise;
            fault.active = true; fault.code = kErrnoAccessViolation;
            fault.flags = 0; fault.num_args = 2;
            fault.args[0] = kErrnoWriteFault; fault.args[1] = target;
        }
        return ok;
    };
    auto fail = [&](u32 error) {
        mem_mgr.set_errno(error);
        (void)mem_mgr.invalid_parameter();
        m.set_return(error);
    };
    const u64 mask = bits == 64 ? ~u64{0} : ((u64{1} << bits) - 1);
    value &= mask;
    if (buffer == 0 || capacity == 0) { fail(kItoaInvalid); return; }
    if (!store(0, 0)) return;
    const bool negative =
        is_signed && radix == 10 && ((value >> (bits - 1)) & 1u) != 0;
    if (capacity <= (negative ? 2u : 1u)) { fail(kItoaRange); return; }
    if (radix < 2 || radix > 36) { fail(kItoaInvalid); return; }
    u64 magnitude = negative ? (0 - value) & mask : value;
    u16 reversed[64];
    unsigned count = 0;
    const unsigned start = negative ? 1u : 0u;
    if (negative && !store(0, u'-')) return;
    do {
        const u64 digit = magnitude % static_cast<u64>(radix);
        reversed[count] = static_cast<u16>(digit < 10 ? u'0' + digit : u'a' + digit - 10);
        if (!store(start + count, reversed[count])) return;
        ++count;
        magnitude /= static_cast<u64>(radix);
    } while (magnitude != 0 && start + count < capacity);
    if (start + count >= capacity) {
        if (!store(0, 0)) return;
        fail(kItoaRange);
        return;
    }
    for (unsigned i = 0; i < count; ++i)
        if (!store(start + i, reversed[count - i - 1])) return;
    if (!store(start + count, 0)) return;
    m.set_return(0);
}

} // namespace

namespace {

// Windows-derived validation and failure-buffer ordering; size is in
// characters, while int and wchar_t retain their Windows widths.
template <bool Wide>
void msvcrt_itoa_s(Marshaler& m, CrtMemoryManager& mem_mgr) {
    crt_xtoa_s(m, mem_mgr, static_cast<u32>(m.arg(0)), true, 32,
               m.arg_ptr(1), m.arg(2), static_cast<i32>(m.arg(3)), Wide);
}

constexpr ExportRow<CrtMemoryManager> kCrtItoaSExports[] = {
    row<CrtMemoryManager, msvcrt_itoa_s<false>>("_itoa_s", 0, 0),
    row<CrtMemoryManager, msvcrt_itoa_s<true>>("_itow_s", 0, 0),
};

// errno_t _i64toa_s(__int64 value, char* buffer, size_t size, int radix)
// and its unsigned / wide twins. The 64-bit value takes two 4-byte stack
// slots on x86 (low dword first), so the later arguments move up one.
struct I64toaForm { const char* name; bool is_signed; bool wide; };
constexpr I64toaForm kI64toaForms[] = {
    {"_i64toa_s", true, false}, {"_ui64toa_s", false, false},
    {"_i64tow_s", true, true},  {"_ui64tow_s", false, true},
};

/// One kI64toaForms entry; @p I indexes it.
template <usize I>
void msvcrt_i64toa_s(Marshaler& m, CrtMemoryManager& mem_mgr) {
    constexpr const I64toaForm& form = kI64toaForms[I];
    const bool x64 = m.cpu_is_64bit();
    const u64 value = x64 ? m.arg(0)
        : (static_cast<u64>(static_cast<u32>(m.arg(0))) |
           (static_cast<u64>(static_cast<u32>(m.arg(1))) << 32));
    const usize next = x64 ? 1 : 2;
    crt_xtoa_s(m, mem_mgr, value, form.is_signed, 64,
               m.arg_ptr(next), m.arg(next + 1),
               static_cast<i32>(m.arg(next + 2)), form.wide);
}

// errno_t _ltoa_s(long, char*, size_t, int) and its unsigned / wide
// twins: long is 32-bit on both ABIs. Same algorithm, measured identical
// (tests/winapi/msvcrt/oracle/crt_m1c_probe "r" rows, both DLLs, x86 and
// x64; msvcrt.dll simply has no handler to call).
struct LongForm { const char* name; bool is_signed; bool wide; };
constexpr LongForm kLongForms[] = {
    {"_ltoa_s", true, false}, {"_ultoa_s", false, false},
    {"_ltow_s", true, true},  {"_ultow_s", false, true},
};

/// One kLongForms entry; @p I indexes it.
template <usize I>
void msvcrt_ltoa_s(Marshaler& m, CrtMemoryManager& mem_mgr) {
    constexpr const LongForm& form = kLongForms[I];
    crt_xtoa_s(m, mem_mgr, static_cast<u32>(m.arg(0)), form.is_signed, 32,
               m.arg_ptr(1), m.arg(2), static_cast<i32>(m.arg(3)), form.wide);
}

constexpr ExportRow<CrtMemoryManager> kCrtI64toaSExports[] = {
    row<CrtMemoryManager, msvcrt_i64toa_s<0>>("_i64toa_s", 0, 0),
    row<CrtMemoryManager, msvcrt_i64toa_s<1>>("_ui64toa_s", 0, 0),
    row<CrtMemoryManager, msvcrt_i64toa_s<2>>("_i64tow_s", 0, 0),
    row<CrtMemoryManager, msvcrt_i64toa_s<3>>("_ui64tow_s", 0, 0),
    row<CrtMemoryManager, msvcrt_ltoa_s<0>>("_ltoa_s", 0, 0),
    row<CrtMemoryManager, msvcrt_ltoa_s<1>>("_ultoa_s", 0, 0),
    row<CrtMemoryManager, msvcrt_ltoa_s<2>>("_ltow_s", 0, 0),
    row<CrtMemoryManager, msvcrt_ltoa_s<3>>("_ultow_s", 0, 0),
};

/// What the setlocale family's handlers share: the CRT heap, and the guest
/// buffers holding the narrow and wide "C" names (allocated on first use).
struct CrtLocaleNameCtx {
    CrtMemoryManager& mem_mgr;
    std::shared_ptr<GuestAddr> locale_string;
    std::shared_ptr<GuestAddr> wide_locale_string;
};

// Learn (_create_locale): builds a _locale_t for the named category
// and locale, or returns NULL if the locale is not supported. Vitreo
// supports only the C locale, so anything else must be NULL rather
// than a handle that silently behaves as C -- a caller that gets a
// non-NULL handle for "de-DE" would format numbers wrongly and never
// know. NULL is the documented "unsupported" answer callers check.
void msvcrt_create_locale(Marshaler& m) {
    const GuestAddr locale_ptr = m.arg_ptr(1);
    if (locale_ptr == 0) {
        m.set_return(0);
        return;
    }
    auto locale = m.read_ansi_string(locale_ptr);
    if (locale.is_err()) {
        m.set_return(0);
        return;
    }
    const std::string& name = locale.value();
    if (name.empty() || name == "C" || name == "POSIX") {
        // A non-null opaque token. It is only ever passed back to the
        // _l-suffixed functions, which all behave as C here.
        m.set_return(kCLocaleToken);
        return;
    }
    m.set_return(0);
}

// char* setlocale(int category, const char* locale)
void msvcrt_setlocale(Marshaler& m, CrtLocaleNameCtx& c) {
    const GuestAddr locale_ptr = m.arg_ptr(1);
    if (locale_ptr != 0) {
        auto locale = m.read_ansi_string(locale_ptr);
        if (locale.is_err() ||
            (!locale.value().empty() && locale.value() != "C" &&
             locale.value() != "POSIX")) {
            m.set_return(0);
            return;
        }
    }
    if (*c.locale_string == 0) {
        *c.locale_string = c.mem_mgr.crt_malloc(2);
        if (*c.locale_string == 0) {
            m.set_return(0);
            return;
        }
        (void)m.write_u8(*c.locale_string, 'C');
        (void)m.write_u8(*c.locale_string + 1, 0);
    }
    m.set_return(*c.locale_string);
}

// wchar_t* _wsetlocale(int category, const wchar_t* locale)
//
// The wide twin of setlocale, and it answers in wide characters: the
// returned pointer is the locale NAME, which callers print or compare, so
// handing back the narrow "C" buffer would give them a string that ends
// after one character. Vitreo supports only the C locale, so any other
// request is the documented NULL rather than a silent C fallback.
void msvcrt_wsetlocale(Marshaler& m, CrtLocaleNameCtx& c) {
    const GuestAddr locale_ptr = m.arg_ptr(1);
    if (locale_ptr != 0) {
        auto locale = m.read_wide_string(locale_ptr);
        if (locale.is_err() ||
            (!locale.value().empty() && locale.value() != "C" &&
             locale.value() != "POSIX")) {
            m.set_return(0);
            return;
        }
    }
    if (*c.wide_locale_string == 0) {
        *c.wide_locale_string = c.mem_mgr.crt_malloc(4);
        if (*c.wide_locale_string == 0) {
            m.set_return(0);
            return;
        }
        (void)m.write_u16(*c.wide_locale_string, u'C');
        (void)m.write_u16(*c.wide_locale_string + 2, 0);
    }
    m.set_return(*c.wide_locale_string);
}

constexpr ExportRow<CrtLocaleNameCtx> kCrtLocaleNameExports[] = {
    row<CrtLocaleNameCtx, msvcrt_create_locale>("_create_locale", 0, 0),
    row<CrtLocaleNameCtx, msvcrt_setlocale>("setlocale", 0, 0),
    row<CrtLocaleNameCtx, msvcrt_wsetlocale>("_wsetlocale", 0, 0),
};

}  // namespace

void add_crt_itoa_s_exports(DllExports& exports, CrtMemoryManager& mem_mgr) {
    append_rows(exports, kCrtItoaSExports, mem_mgr);
}

void add_crt_i64toa_s_exports(DllExports& exports, CrtMemoryManager& mem_mgr) {
    append_rows(exports, kCrtI64toaSExports, mem_mgr);
}

void add_crt_locale_name_exports(DllExports& exports, CrtMemoryManager& mem_mgr) {
    auto locale_string = std::make_shared<GuestAddr>(0);
    auto wide_locale_string = std::make_shared<GuestAddr>(0);
    append_rows(exports, kCrtLocaleNameExports,
                std::make_shared<CrtLocaleNameCtx>(CrtLocaleNameCtx{
                    mem_mgr, std::move(locale_string), std::move(wide_locale_string)}));
}

} // namespace vitreo::winapi::msvcrt
