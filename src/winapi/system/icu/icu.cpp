// SPDX-License-Identifier: LGPL-2.1-only
/// @file icu.cpp
/// @brief icu.dll, icuuc.dll and icuin.dll (see icu.hpp).
///
/// The six Windows-only icu.dll exports. No header of the Windows SDK
/// (10.0.26100: icu.h, icucommon.h, icui18n.h) declares them; only icu.lib
/// lists them, and Learn does not document them. What is measured
/// (tools/oracle_probe/icu_inbox_probe.c, winonly mode, x86 and x64, and the
/// x86 export bodies' `ret N`):
///
///   SortGetHandle(locale, version_info, reserved)        __stdcall, 12 bytes
///       reserved != NULL -> NULL, ERROR_INVALID_FLAGS (both bitnesses);
///       "en-US" -> a handle. The handle wraps an ICU collator.
///   SortCloseHandle(handle)                              __stdcall, 4 bytes
///       NULL is accepted.
///   SortGetSearchKey(handle, 5 more arguments)           __stdcall, 24 bytes
///   GetDefaultICUGroupingLetters(locale, &array, &count) __stdcall, 12 bytes
///       stores 0 to both outputs first; "en-US" -> S_OK, 28 entries
///       (ICU AlphabeticIndex buckets).
///   CloseDefaultICUGroupingLetters(array, count)         __stdcall, 8 bytes
///       NULL / 0 is accepted.
///   GetICUGroupingLetter(locale, text, &letter, &length) __stdcall, 16 bytes
///       stores 0 to each non-NULL output first; ("en-US", "apple") -> S_OK.
///
/// The successful results are Windows' private AlphabeticIndex and collator
/// logic (entry layout, the label strings and their allocator, the search key
/// format), which nothing public specifies. Vitreo implements the measured
/// entry contract and fails the rest where it is called: NULL with
/// ERROR_CALL_NOT_IMPLEMENTED, or E_NOTIMPL, and a one-time UNIMPLEMENTED
/// line.

#include "winapi/system/icu/icu.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <atomic>
#include <cstdio>
#include <string>

namespace vitreo::winapi::inline icu {

namespace {

constexpr u32 kErrorInvalidFlags = 1004;          // ERROR_INVALID_FLAGS
constexpr u32 kErrorCallNotImplemented = 120;     // ERROR_CALL_NOT_IMPLEMENTED
constexpr u32 kENotImpl = 0x80004001u;            // E_NOTIMPL

void report_unimplemented(std::atomic<bool>& once, const char* what) {
    if (!once.exchange(true)) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED icu!%s\n", what);
    }
}

// HANDLE SortGetHandle(LPCWSTR locale, NLSVERSIONINFO* version, void* reserved)
void icu_SortGetHandle(Marshaler& m) {
    if (m.arg_ptr(2) != 0) {
        set_last_error(kErrorInvalidFlags);
        m.set_return(0);
        return;
    }
    static std::atomic<bool> once{false};
    report_unimplemented(once, "SortGetHandle: Windows' private ICU sort handle");
    set_last_error(kErrorCallNotImplemented);
    m.set_return(0);
}

// void SortCloseHandle(HANDLE): SortGetHandle never returns a handle, so
// there is nothing a caller can hold; NULL is the measured no-op.
void icu_SortCloseHandle(Marshaler& m) {
    (void)m.arg_ptr(0);
    m.set_return(0);
}

// SortGetSearchKey(HANDLE, 5 arguments): no handle can exist.
void icu_SortGetSearchKey(Marshaler& m) {
    static std::atomic<bool> once{false};
    report_unimplemented(once, "SortGetSearchKey: Windows' private ICU search key");
    set_last_error(kErrorCallNotImplemented);
    m.set_return(0);
}

// HRESULT GetDefaultICUGroupingLetters(LPCWSTR locale, ENTRY** array, int* count)
void icu_GetDefaultICUGroupingLetters(Marshaler& m) {
    // Windows stores both outputs before anything else, without a NULL check.
    (void)m.write_ptr(m.arg_ptr(1), 0);
    (void)m.write_u32(m.arg_ptr(2), 0);
    static std::atomic<bool> once{false};
    report_unimplemented(once, "GetDefaultICUGroupingLetters: Windows' private "
                               "AlphabeticIndex label table");
    m.set_return(kENotImpl);
}

// void CloseDefaultICUGroupingLetters(ENTRY* array, int count): the getter
// never hands out an array.
void icu_CloseDefaultICUGroupingLetters(Marshaler& m) {
    (void)m.arg_ptr(0);
    (void)m.arg32(1);
    m.set_return(0);
}

// HRESULT GetICUGroupingLetter(LPCWSTR locale, LPCWSTR text, PWSTR* letter, int* length)
void icu_GetICUGroupingLetter(Marshaler& m) {
    if (const GuestAddr letter = m.arg_ptr(2); letter != 0) (void)m.write_ptr(letter, 0);
    if (const GuestAddr length = m.arg_ptr(3); length != 0) (void)m.write_u32(length, 0);
    static std::atomic<bool> once{false};
    report_unimplemented(once, "GetICUGroupingLetter: Windows' private AlphabeticIndex label");
    m.set_return(kENotImpl);
}

constexpr ExportRow<void> kWindowsOnlyExports[] = {
    row<void, icu_CloseDefaultICUGroupingLetters>("CloseDefaultICUGroupingLetters", 1, 8),
    row<void, icu_GetDefaultICUGroupingLetters>("GetDefaultICUGroupingLetters", 2, 12),
    row<void, icu_GetICUGroupingLetter>("GetICUGroupingLetter", 3, 16),
    row<void, icu_SortCloseHandle>("SortCloseHandle", 4, 4),
    row<void, icu_SortGetHandle>("SortGetHandle", 5, 12),
    row<void, icu_SortGetSearchKey>("SortGetSearchKey", 6, 24),
};

struct IcuRow {
    u16 ordinal;
    const char* name;
    const char* target;   ///< NuGet DLL, or nullptr for a Windows-only export
};

constexpr IcuRow kIcuRows[] = {
#define VITREO_ICU_EXPORT(ordinal, name, target) {ordinal, name, target},
#include "winapi/system/icu/icu_exports.inc"
#undef VITREO_ICU_EXPORT
};

struct ForwardRow {
    u16 ordinal;
    const char* name;
};

constexpr ForwardRow kIcuucRows[] = {
#define VITREO_ICUUC_EXPORT(ordinal, name) {ordinal, name},
#include "winapi/system/icu/icu_exports.inc"
#undef VITREO_ICUUC_EXPORT
};

constexpr ForwardRow kIcuinRows[] = {
#define VITREO_ICUIN_EXPORT(ordinal, name) {ordinal, name},
#include "winapi/system/icu/icu_exports.inc"
#undef VITREO_ICUIN_EXPORT
};

template <usize N>
DllExports forwarders_to_icu(const ForwardRow (&rows)[N]) {
    DllExports e;
    e.forwarders.reserve(N);
    for (const ForwardRow& r : rows) {
        e.forwarders.push_back({r.name, r.ordinal, std::string("icu.") + r.name});
    }
    return e;
}

}  // namespace

DllExports create_icu_exports() {
    DllExports e;
    append_rows(e, kWindowsOnlyExports);
    e.forwarders.reserve(std::size(kIcuRows));
    for (const IcuRow& r : kIcuRows) {
        if (r.target == nullptr) continue;   // one of kWindowsOnlyExports
        // "icuuc72.u_getVersion_72": the NuGet build's versioned name.
        e.forwarders.push_back(
            {r.name, r.ordinal, std::string(r.target) + "." + r.name + "_72"});
    }
    return e;
}

DllExports create_icuuc_exports() { return forwarders_to_icu(kIcuucRows); }

DllExports create_icuin_exports() { return forwarders_to_icu(kIcuinRows); }

}  // namespace vitreo::winapi::icu
