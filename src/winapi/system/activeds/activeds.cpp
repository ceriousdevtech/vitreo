// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/system/activeds/activeds.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/guest_text.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <optional>
#include <string>

namespace vitreo::winapi::inline activeds {
namespace {
struct AdsiExport { const char* name; u16 ordinal; u32 stack_bytes; };
#include "activeds_contract.inc"

// Guest threads execute on dedicated host threads, as does Win32 last-error.
// This provider-error storage is separate from Win32 last-error.
struct ProviderError { u32 code = 0; std::u16string text, provider; };
thread_local ProviderError provider_error;

constexpr guest_text::U16zLimits kAdsText{guest_text::kNoCap, guest_text::OnFault::Fail,
                                         guest_text::OnCap::Truncate};


bool write_units(Marshaler& m, GuestAddr pointer, u32 capacity,
                 const std::u16string& text) {
    if (capacity == 0) return true;
    const usize count = std::min(text.size(), static_cast<usize>(capacity - 1));
    for (usize i = 0; i < count; ++i)
        if (m.write_u16(pointer + i * sizeof(u16), static_cast<u16>(text[i])).is_err())
            return false;
    return m.write_u16(pointer + count * sizeof(u16), 0).is_ok();
}

void activeds_ADsGetObject(Marshaler& m) {
    const GuestAddr path_ptr = m.arg_ptr(0);
    const auto path = path_ptr == 0 ? std::optional<std::u16string>(u"")
                                    : guest_text::read_u16z(m.memory(), path_ptr, kAdsText);
    // Windows preserves ppObject on these failures (both-bit oracle).
    // Do not write through it, even when the requested binding fails.
    if (!path) { m.set_return(kE_POINTER); return; }
    if (path->empty()) { m.set_return(kE_FAIL); return; }
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED activeds!ADsGetObject: "
                     "directory-service provider binding\n");
    m.set_return(kE_NOTIMPL);
}

void activeds_ADsGetLastError(Marshaler& m) {
    const GuestAddr error = m.arg_ptr(0), text = m.arg_ptr(1), name = m.arg_ptr(3);
    // Windows validates all three pointers even at zero capacities.
    if (error == 0 || text == 0 || name == 0) {
        m.set_return(kE_POINTER); return;
    }
    if (m.write_u32(error, provider_error.code).is_err() ||
        !write_units(m, text, m.arg32(2), provider_error.text) ||
        !write_units(m, name, m.arg32(4), provider_error.provider)) {
        m.set_return(kE_POINTER); return;
    }
    m.set_return(kS_OK);
}

void activeds_ADsSetLastError(Marshaler& m) {
    const GuestAddr text_ptr = m.arg_ptr(1);
    const GuestAddr provider_ptr = m.arg_ptr(2);
    auto text = text_ptr == 0 ? std::optional<std::u16string>(u"")
                              : guest_text::read_u16z(m.memory(), text_ptr, kAdsText);
    auto provider = provider_ptr == 0 ? std::optional<std::u16string>(u"")
                                      : guest_text::read_u16z(m.memory(), provider_ptr, kAdsText);
    if (!text || !provider) {
        std::fprintf(stderr, "[vitreo] activeds!ADsSetLastError: unreadable guest string\n");
        return;
    }
    provider_error = {m.arg32(0), std::move(*text), std::move(*provider)};
}

constexpr ExportRow<void> kActivedsExports[] = {
    row<void, activeds_ADsGetObject>(kADsGetObject.name, kADsGetObject.ordinal,
                                     static_cast<u16>(kADsGetObject.stack_bytes)),
    row<void, activeds_ADsGetLastError>(kADsGetLastError.name, kADsGetLastError.ordinal,
                                        static_cast<u16>(kADsGetLastError.stack_bytes)),
    row<void, activeds_ADsSetLastError>(kADsSetLastError.name, kADsSetLastError.ordinal,
                                        static_cast<u16>(kADsSetLastError.stack_bytes)),
};
}

DllExports create_activeds_thunks() {
    DllExports exports;
    append_rows(exports, kActivedsExports);
    return exports;
}
}
