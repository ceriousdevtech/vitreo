/// @file string_conv.cpp
/// @brief MultiByteToWideChar / WideCharToMultiByte implementation (WIN32-034)

#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"

#include <cstring>
#include <vector>

namespace vitreo::winapi::inline ntdll {

// =============================================================================
// Internal helpers
// =============================================================================

namespace {

/// Return true if code_page is one we support (CP_ACP, CP_OEMCP, 1252, CP_UTF8).
static bool is_supported_codepage(u32 code_page) {
    return code_page == CP_ACP || code_page == CP_OEMCP ||
           code_page == CP_1252 || code_page == CP_UTF8;
}

constexpr u32 kMbErrInvalidChars = 0x8;

std::optional<std::u16string> decode_to_utf16(u32 code_page, u32 flags,
                                              std::string_view in) {
    if (in.empty()) return std::u16string{};
    const auto* src = reinterpret_cast<const u8*>(in.data());
    const auto need = codepage::multi_byte_to_wide(code_page, flags, src, in.size(),
                                                   nullptr, 0);
    if (!need.ok() || need.count == 0) return std::nullopt;
    std::u16string out(need.count, u'\0');
    const auto wrote = codepage::multi_byte_to_wide(
        code_page, flags, src, in.size(), reinterpret_cast<u16*>(out.data()), out.size());
    if (!wrote.ok()) return std::nullopt;
    out.resize(wrote.count);
    return out;
}

/// Compute the number of UTF-16LE code units required for the UTF-8 input.
/// Returns -1 on invalid input.
int utf8_to_utf16_count(const char* src, int byte_count) {
    int count = 0;
    int i = 0;
    while (i < byte_count) {
        auto b = static_cast<u8>(src[i]);
        u32 cp = 0;
        int seq_len = 0;

        if (b < 0x80) {
            cp = b;
            seq_len = 1;
        } else if ((b & 0xE0) == 0xC0) {
            if (i + 1 >= byte_count) return -1;
            cp = static_cast<u32>(b & 0x1F) << 6;
            cp |= static_cast<u32>(static_cast<u8>(src[i + 1]) & 0x3F);
            seq_len = 2;
        } else if ((b & 0xF0) == 0xE0) {
            if (i + 2 >= byte_count) return -1;
            cp = static_cast<u32>(b & 0x0F) << 12;
            cp |= static_cast<u32>(static_cast<u8>(src[i + 1]) & 0x3F) << 6;
            cp |= static_cast<u32>(static_cast<u8>(src[i + 2]) & 0x3F);
            seq_len = 3;
        } else if ((b & 0xF8) == 0xF0) {
            if (i + 3 >= byte_count) return -1;
            cp = static_cast<u32>(b & 0x07) << 18;
            cp |= static_cast<u32>(static_cast<u8>(src[i + 1]) & 0x3F) << 12;
            cp |= static_cast<u32>(static_cast<u8>(src[i + 2]) & 0x3F) << 6;
            cp |= static_cast<u32>(static_cast<u8>(src[i + 3]) & 0x3F);
            seq_len = 4;
        } else {
            return -1; // invalid leading byte
        }

        // Codepoints >= 0x10000 require a surrogate pair (2 code units)
        count += (cp >= 0x10000) ? 2 : 1;
        i += seq_len;
    }
    return count;
}

/// Convert UTF-8 to UTF-16LE into the provided buffer.
/// Caller must ensure the buffer is large enough.
/// Returns number of u16 code units written.
int utf8_to_utf16_convert(const char* src, int byte_count, u16* dst) {
    int out = 0;
    int i = 0;
    while (i < byte_count) {
        auto b = static_cast<u8>(src[i]);
        u32 cp = 0;
        int seq_len = 0;

        if (b < 0x80) {
            cp = b;
            seq_len = 1;
        } else if ((b & 0xE0) == 0xC0) {
            cp = static_cast<u32>(b & 0x1F) << 6;
            cp |= static_cast<u32>(static_cast<u8>(src[i + 1]) & 0x3F);
            seq_len = 2;
        } else if ((b & 0xF0) == 0xE0) {
            cp = static_cast<u32>(b & 0x0F) << 12;
            cp |= static_cast<u32>(static_cast<u8>(src[i + 1]) & 0x3F) << 6;
            cp |= static_cast<u32>(static_cast<u8>(src[i + 2]) & 0x3F);
            seq_len = 3;
        } else if ((b & 0xF8) == 0xF0) {
            cp = static_cast<u32>(b & 0x07) << 18;
            cp |= static_cast<u32>(static_cast<u8>(src[i + 1]) & 0x3F) << 12;
            cp |= static_cast<u32>(static_cast<u8>(src[i + 2]) & 0x3F) << 6;
            cp |= static_cast<u32>(static_cast<u8>(src[i + 3]) & 0x3F);
            seq_len = 4;
        } else {
            break; // should never happen if count succeeded
        }

        if (cp >= 0x10000) {
            // Surrogate pair
            cp -= 0x10000;
            dst[out++] = static_cast<u16>(0xD800 | ((cp >> 10) & 0x3FF));
            dst[out++] = static_cast<u16>(0xDC00 | (cp & 0x3FF));
        } else {
            dst[out++] = static_cast<u16>(cp);
        }
        i += seq_len;
    }
    return out;
}

/// Compute the number of UTF-8 bytes required for the UTF-16LE input.
/// Returns -1 on invalid input.
int utf16_to_utf8_count(const u16* src, int unit_count) {
    int count = 0;
    int i = 0;
    while (i < unit_count) {
        u32 cp = src[i];

        if (cp >= 0xD800 && cp <= 0xDBFF) {
            // High surrogate – must be followed by a low surrogate
            if (i + 1 >= unit_count) return -1;
            u32 lo = src[i + 1];
            if (lo < 0xDC00 || lo > 0xDFFF) return -1;
            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
            i += 2;
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            return -1; // lone low surrogate
        } else {
            i += 1;
        }

        if (cp < 0x80) {
            count += 1;
        } else if (cp < 0x800) {
            count += 2;
        } else if (cp < 0x10000) {
            count += 3;
        } else {
            count += 4;
        }
    }
    return count;
}

/// Convert UTF-16LE to UTF-8 into the provided buffer.
/// Caller must ensure the buffer is large enough.
/// Returns number of bytes written.
int utf16_to_utf8_convert(const u16* src, int unit_count, char* dst) {
    int out = 0;
    int i = 0;
    while (i < unit_count) {
        u32 cp = src[i];

        if (cp >= 0xD800 && cp <= 0xDBFF) {
            u32 lo = src[i + 1];
            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
            i += 2;
        } else {
            i += 1;
        }

        if (cp < 0x80) {
            dst[out++] = static_cast<char>(cp);
        } else if (cp < 0x800) {
            dst[out++] = static_cast<char>(0xC0 | (cp >> 6));
            dst[out++] = static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            dst[out++] = static_cast<char>(0xE0 | (cp >> 12));
            dst[out++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            dst[out++] = static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            dst[out++] = static_cast<char>(0xF0 | (cp >> 18));
            dst[out++] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            dst[out++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            dst[out++] = static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    return out;
}

} // anonymous namespace

// =============================================================================
// StringConverter
// =============================================================================

int StringConverter::multi_byte_to_wide_char(
    u32 code_page, u32 /*flags*/,
    const char* mb_str, int cb_multibyte,
    u16* wide_str, int cch_wide_char)
{
    if (!is_supported_codepage(code_page)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }

    // Windows mbwc_arg_probe: null source, length 0, null dest with nonzero
    // cch, or overlapping buffers → ERROR_INVALID_PARAMETER.
    if (mb_str == nullptr || cb_multibyte == 0 || cch_wide_char < 0 ||
        (cch_wide_char > 0 && wide_str == nullptr) ||
        (cch_wide_char > 0 &&
         reinterpret_cast<const void*>(wide_str) ==
             static_cast<const void*>(mb_str))) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }

    // Any negative length is null-terminated (not only -1).
    int byte_count = cb_multibyte;
    if (byte_count < 0) {
        byte_count = static_cast<int>(std::strlen(mb_str)) + 1; // include null
    }

    // Compute required output size
    int required = utf8_to_utf16_count(mb_str, byte_count);
    if (required < 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }

    // Query mode: cchWideChar == 0 only (NULL dest + nonzero is invalid above).
    if (cch_wide_char == 0) {
        return required;
    }

    // Buffer too small
    if (cch_wide_char < required) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }

    return utf8_to_utf16_convert(mb_str, byte_count, wide_str);
}

int StringConverter::wide_char_to_multi_byte(
    u32 code_page, u32 /*flags*/,
    const u16* wide_str, int cch_wide_char,
    char* mb_str, int cb_multibyte,
    const char* /*default_char*/,
    bool* used_default_char)
{
    if (!is_supported_codepage(code_page)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }

    if (wide_str == nullptr || cch_wide_char == 0 || cb_multibyte < 0 ||
        (cb_multibyte > 0 && mb_str == nullptr) ||
        (cb_multibyte > 0 &&
         static_cast<const void*>(mb_str) ==
             static_cast<const void*>(wide_str))) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }

    // UTF-8 never uses a default character
    if (used_default_char != nullptr) {
        *used_default_char = false;
    }

    // Any negative length is null-terminated (Windows mbwc_arg_probe).
    int unit_count = cch_wide_char;
    if (unit_count < 0) {
        unit_count = 0;
        while (wide_str[unit_count] != 0) {
            ++unit_count;
        }
        ++unit_count; // include null terminator
    }

    // Compute required output size
    int required = utf16_to_utf8_count(wide_str, unit_count);
    if (required < 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }

    // Query mode: cbMultiByte == 0 only.
    if (cb_multibyte == 0) {
        return required;
    }

    // Buffer too small
    if (cb_multibyte < required) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }

    return utf16_to_utf8_convert(wide_str, unit_count, mb_str);
}

// =============================================================================
// Host-Level Helpers
// =============================================================================

std::string utf16_to_utf8(const u16* wide, int len) {
    if (wide == nullptr) {
        return {};
    }

    int unit_count = len;
    if (unit_count == -1) {
        unit_count = 0;
        while (wide[unit_count] != 0) {
            ++unit_count;
        }
    }

    int required = utf16_to_utf8_count(wide, unit_count);
    if (required <= 0) {
        return {};
    }

    std::string result(static_cast<usize>(required), '\0');
    utf16_to_utf8_convert(wide, unit_count, result.data());
    return result;
}

std::vector<u16> utf8_to_utf16(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }

    int byte_count = static_cast<int>(utf8.size());
    int required = utf8_to_utf16_count(utf8.data(), byte_count);
    if (required <= 0) {
        return {};
    }

    std::vector<u16> result(static_cast<usize>(required));
    utf8_to_utf16_convert(utf8.data(), byte_count, result.data());
    return result;
}

std::u16string acp_to_utf16(std::string_view ansi) {
    return decode_to_utf16(codepage::kCpAcp, 0, ansi).value_or(std::u16string{});
}

std::string utf16_to_acp(std::u16string_view wide) {
    if (wide.empty()) return {};
    const auto* src = reinterpret_cast<const u16*>(wide.data());
    const auto need = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, src, wide.size(),
                                                   nullptr, 0, nullptr, false);
    if (!need.ok() || need.count == 0) return {};
    std::string out(need.count, '\0');
    const auto wrote = codepage::wide_to_multi_byte(
        codepage::kCpAcp, 0, src, wide.size(), reinterpret_cast<u8*>(out.data()),
        out.size(), nullptr, false);
    if (!wrote.ok()) return {};
    out.resize(wrote.count);
    return out;
}

std::u16string utf8_to_utf16_lossy(std::string_view utf8) {
    return decode_to_utf16(codepage::kCpUtf8, 0, utf8).value_or(std::u16string{});
}

std::optional<std::u16string> utf8_to_utf16_strict(std::string_view utf8) {
    return decode_to_utf16(codepage::kCpUtf8, kMbErrInvalidChars, utf8);
}

std::string utf8_to_acp(std::string_view utf8) {
    // Learn GetCommandLineA / CP_ACP: WideCharToMultiByte with best-fit (e.g.
    // U+0100 → 'A'). Do not use the identity+0x80..0x9F helper, which returns
    // '?' for every best-fit scalar (Windows cp1252_bestfit_probe).
    const std::vector<u16> wide = utf8_to_utf16(utf8);
    if (wide.empty()) {
        return {};
    }
    auto need = codepage::wide_to_multi_byte(
        codepage::kCpAcp, /*flags=*/0, wide.data(), wide.size(),
        /*dst=*/nullptr, /*dst_capacity=*/0, /*default_char=*/nullptr,
        /*want_used_default=*/false);
    if (!need.ok() || need.count == 0) {
        return {};
    }
    std::string acp(static_cast<usize>(need.count), '\0');
    auto wrote = codepage::wide_to_multi_byte(
        codepage::kCpAcp, 0, wide.data(), wide.size(),
        reinterpret_cast<u8*>(acp.data()), acp.size(), nullptr, false);
    if (!wrote.ok()) {
        return {};
    }
    acp.resize(static_cast<usize>(wrote.count));
    return acp;
}

} // namespace vitreo::winapi::ntdll
