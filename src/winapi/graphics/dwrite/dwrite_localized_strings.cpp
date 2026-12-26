// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/dwrite/dwrite_internal.hpp"

#include "capsule/vfs/vfs.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/graphics/dwrite/font_backend.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <sys/stat.h>
#include <iomanip>
#include <iterator>
#include <limits>
#include <sstream>
#include <string_view>
#include <unistd.h>
#include <utility>

namespace vitreo::winapi::inline dwrite {
namespace {

using Entries = std::vector<std::pair<std::u16string, std::u16string>>;

/// The (locale, value) pairs an IDWriteLocalizedStrings holds: its entries
/// when it was built with several, else the single en-us value.
Entries entries_of(const std::u16string& value, const Entries& entries) {
    if (!entries.empty()) return entries;
    return Entries{{u"en-us", value}};
}

bool locale_equal(std::u16string_view a, std::u16string_view b) {
    const auto fold = [](char16_t ch) {
        return ch >= u'A' && ch <= u'Z' ? static_cast<char16_t>(ch + (u'a' - u'A')) : ch;
    };
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [&](char16_t l, char16_t r) { return fold(l) == fold(r); });
}

}  // namespace

void DWriteManager::impl_StringsGetCount(Marshaler& m) {
    const auto strings = m_objects.find(m.arg_ptr(0));
    if (strings == m_objects.end() || strings->second.type != ObjectType::LocalizedStrings) {
        m.set_return(0);
        return;
    }
    const auto& entries = strings->second.localized_entries;
    m.set_return(entries.empty() ? 1u : static_cast<u32>(entries.size()));
}

void DWriteManager::impl_StringsFindLocaleName(Marshaler& m) {
    const auto strings = m_objects.find(m.arg_ptr(0));
    const GuestAddr locale_address = m.arg_ptr(1);
    const GuestAddr index_out = m.arg_ptr(2);
    const GuestAddr exists_out = m.arg_ptr(3);
    if (index_out == 0 || exists_out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    if (m.write_u32(index_out, std::numeric_limits<u32>::max()).is_err() ||
        m.write_u32(exists_out, 0).is_err()) {
        m.set_return(E_POINTER);
        return;
    }
    if (strings == m_objects.end() ||
        strings->second.type != ObjectType::LocalizedStrings ||
        locale_address == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    auto locale = read_utf16_z(locale_address, 85);
    if (locale.is_err()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const Entries entries = entries_of(strings->second.localized_value, strings->second.localized_entries);
    for (usize i = 0; i < entries.size(); ++i) {
        if (!locale_equal(locale.value(), entries[i].first)) continue;
        if (m.write_u32(index_out, static_cast<u32>(i)).is_err() || m.write_u32(exists_out, 1).is_err()) {
            m.set_return(E_POINTER);
            return;
        }
        break;
    }
    m.set_return(S_OK);
}

void DWriteManager::impl_StringsGetLocaleNameLength(Marshaler& m) {
    const auto strings = m_objects.find(m.arg_ptr(0));
    const u32 index = static_cast<u32>(m.arg(1));
    const GuestAddr length_out = m.arg_ptr(2);
    if (length_out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    if (strings == m_objects.end() || strings->second.type != ObjectType::LocalizedStrings) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const Entries entries = entries_of(strings->second.localized_value, strings->second.localized_entries);
    if (index >= entries.size()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    m.set_return(m.write_u32(length_out, static_cast<u32>(entries[index].first.size())).is_ok() ? S_OK
                                                                                               : E_POINTER);
}

void DWriteManager::impl_StringsGetLocaleName(Marshaler& m) {
    const auto strings = m_objects.find(m.arg_ptr(0));
    const u32 index = static_cast<u32>(m.arg(1));
    const GuestAddr buffer = m.arg_ptr(2);
    const u32 size = static_cast<u32>(m.arg(3));
    if (strings == m_objects.end() || strings->second.type != ObjectType::LocalizedStrings) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const Entries entries = entries_of(strings->second.localized_value, strings->second.localized_entries);
    if (index >= entries.size()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (buffer == 0) {
        m.set_return(E_POINTER);
        return;
    }
    const auto& locale = entries[index].first;
    if (size < locale.size() + 1) {
        m.set_return(E_NOT_SUFFICIENT_BUFFER);
        return;
    }
    for (usize i = 0; i < locale.size(); ++i) {
        if (m.write_u16(buffer + i * sizeof(u16), locale[i]).is_err()) {
            m.set_return(E_POINTER);
            return;
        }
    }
    m.set_return(m.write_u16(buffer + locale.size() * sizeof(u16), 0).is_ok() ? S_OK : E_POINTER);
}

void DWriteManager::impl_StringsGetStringLength(Marshaler& m) {
    const auto strings = m_objects.find(m.arg_ptr(0));
    const u32 index = static_cast<u32>(m.arg(1));
    const GuestAddr length_out = m.arg_ptr(2);
    if (length_out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    if (strings == m_objects.end() || strings->second.type != ObjectType::LocalizedStrings ||
        (strings->second.localized_entries.empty() && strings->second.localized_value.empty())) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const Entries entries = entries_of(strings->second.localized_value, strings->second.localized_entries);
    if (index >= entries.size()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const usize length = entries[index].second.size();
    if (length > std::numeric_limits<u32>::max()) {
        m.set_return(E_OUTOFMEMORY);
        return;
    }
    m.set_return(m.write_u32(length_out, static_cast<u32>(length)).is_ok() ? S_OK : E_POINTER);
}

void DWriteManager::impl_StringsGetString(Marshaler& m) {
    const auto strings = m_objects.find(m.arg_ptr(0));
    const u32 index = static_cast<u32>(m.arg(1));
    const GuestAddr buffer = m.arg_ptr(2);
    const u32 size = static_cast<u32>(m.arg(3));
    if (strings == m_objects.end() || strings->second.type != ObjectType::LocalizedStrings ||
        (strings->second.localized_entries.empty() && strings->second.localized_value.empty())) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const Entries entries = entries_of(strings->second.localized_value, strings->second.localized_entries);
    if (index >= entries.size()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (buffer == 0) {
        m.set_return(E_POINTER);
        return;
    }
    const auto& value = entries[index].second;
    if (size < value.size() + 1) {
        m.set_return(E_NOT_SUFFICIENT_BUFFER);
        return;
    }
    for (usize i = 0; i < value.size(); ++i) {
        if (m.write_u16(buffer + i * sizeof(u16), value[i]).is_err()) {
            m.set_return(E_POINTER);
            return;
        }
    }
    if (m.write_u16(buffer + value.size() * sizeof(u16), 0).is_err()) {
        m.set_return(E_POINTER);
        return;
    }
    if (dwrite_diag_enabled()) {
        std::string ascii_value;
        ascii_value.reserve(value.size());
        for (const char16_t ch : value) {
            ascii_value.push_back(ch <= 0x7fu ? static_cast<char>(ch) : '?');
        }
        dwrite_diag_printf(
                     "[dwrite-diag] LocalizedStrings::GetString "
                     "strings=0x%llx index=%u value='%s' length=%zu -> S_OK\n",
                     static_cast<unsigned long long>(m.arg_ptr(0)), index,
                     ascii_value.c_str(), value.size());
    }
    m.set_return(S_OK);
}

} // namespace vitreo::winapi::dwrite
