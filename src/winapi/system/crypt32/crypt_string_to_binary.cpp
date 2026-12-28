// SPDX-License-Identifier: LGPL-2.1-only

/// @file crypt_string_to_binary.cpp
/// @brief CRYPT32.dll CryptStringToBinaryA/W: Base64, PEM-armoured and
///        hexadecimal text to bytes.
///
/// Contract: Learn wincrypt!CryptStringToBinaryA. Which text each format takes
/// was measured on Windows 11 by tools/oracle_probe/
/// crypt_string_to_binary_probe.c (tests/oracle_data/
/// crypt_string_to_binary_probe.expected; x86 = x64).

#include "crypt32.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline crypt32 {

namespace {

// dwFlags (wincrypt.h CRYPT_STRING_*).
enum Format : u32 {
    kBase64Header = 0x0,
    kBase64 = 0x1,
    kBinary = 0x2,
    kBase64RequestHeader = 0x3,
    kHex = 0x4,
    kHexAscii = 0x5,
    kBase64Any = 0x6,
    kAny = 0x7,
    kHexAny = 0x8,
    kBase64X509CrlHeader = 0x9,
    kHexAddr = 0xa,
    kHexAsciiAddr = 0xb,
    kHexRaw = 0xc,
    kBase64Uri = 0xd,
};
constexpr u32 kPercentEscape = 0x08000000;
constexpr u32 kStrict = 0x20000000;

constexpr u32 kErrorInvalidUserBuffer = 1784;
constexpr usize kLineBytes = 16;  // what one line of a hex dump holds

[[nodiscard]] bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
[[nodiscard]] bool is_separator(char c) { return is_space(c) || c == ',' || c == '-'; }

[[nodiscard]] int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

[[nodiscard]] int base64_value(char c, bool uri) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == (uri ? '-' : '+')) return 62;
    if (c == (uri ? '_' : '/')) return 63;
    return -1;
}

using Bytes = std::optional<std::vector<u8>>;

/// Groups of four characters, white space anywhere. A group the text ends in
/// may be short; one closed by '=' must come to four. Text after the last
/// group is ignored unless `strict`, which allows white space and up to three
/// more '='. A character outside the alphabet inside a group is an error.
[[nodiscard]] Bytes decode_base64(std::string_view text, bool uri, bool strict) {
    std::vector<u8> out;
    out.reserve(text.size() / 4 * 3 + 3);
    usize at = 0;
    bool decoded = false;
    for (bool last = false; !last;) {
        while (at < text.size() && is_space(text[at])) ++at;
        if (at == text.size()) return out;
        if (base64_value(text[at], uri) < 0) break;
        u32 value[4] = {64, 64, 64, 64};  // what a missing character counts as
        usize count = 0, padding = 0;
        for (; count + padding < 4; ++at) {
            while (at < text.size() && is_space(text[at])) ++at;
            if (at == text.size()) {
                if (padding != 0) return std::nullopt;
                break;
            }
            if (text[at] == '=' && !uri) {
                ++padding;
                continue;
            }
            const int v = base64_value(text[at], uri);
            if (v < 0 || padding != 0) return std::nullopt;
            value[count++] = static_cast<u32>(v);
        }
        if (strict && padding != 0 && count == 1) return std::nullopt;
        out.push_back(static_cast<u8>((value[0] << 2) | (value[1] >> 4)));
        if (count > 2) out.push_back(static_cast<u8>((value[1] << 4) | (value[2] >> 2)));
        if (count > 3) out.push_back(static_cast<u8>((value[2] << 6) | value[3]));
        decoded = true;
        last = count < 4;
    }
    if (!decoded) return std::nullopt;
    if (strict) {
        usize padding = 0;
        for (const char c : text.substr(at)) {
            if (c == '=' && !uri && padding < 3) ++padding;
            else if (!is_space(c)) return std::nullopt;
        }
    }
    return out;
}

/// "-----<word> <name>-----": five dashes or more on both sides, no dash in
/// the name. `begin` counts at most seven of the dashes in front.
struct Marker {
    usize begin;
    usize end;
};
[[nodiscard]] std::optional<Marker> find_marker(std::string_view text, std::string_view word, usize from) {
    for (usize at = from; (at = text.find(word, at)) != std::string_view::npos; at += word.size()) {
        usize dashes = 0;
        while (at - dashes > from && text[at - dashes - 1] == '-') ++dashes;
        if (dashes < 5) continue;
        const usize close = text.find('-', at + word.size());
        if (close == std::string_view::npos || text.substr(close, 5) != "-----") continue;
        return Marker{at - std::min<usize>(dashes, 7), close + 5};
    }
    return std::nullopt;
}

/// Pairs of digits with any separators between them, or none.
[[nodiscard]] Bytes decode_hex(std::string_view text) {
    std::vector<u8> out;
    for (usize at = 0; at < text.size();) {
        if (is_separator(text[at])) {
            ++at;
            continue;
        }
        const int high = hex_value(text[at]);
        const int low = at + 1 < text.size() ? hex_value(text[at + 1]) : -1;
        if (high < 0 || low < 0) return std::nullopt;
        out.push_back(static_cast<u8>(high * 16 + low));
        at += 2;
    }
    return out;
}

/// A hex dump: separated pairs, sixteen to a line, each line led by an address
/// of four to eight digits (`address`) or followed by the characters the bytes
/// stand for (`ascii`), at most as many as the line has bytes. The values of
/// the addresses and the characters are not looked at.
[[nodiscard]] Bytes decode_hex_dump(std::string_view text, bool address, bool ascii) {
    std::vector<u8> out;
    usize at = 0;
    const auto at_newline = [&] {
        return at < text.size() && (text[at] == '\n' || (text[at] == '\r' && at + 1 < text.size() && text[at + 1] == '\n'));
    };
    const auto skip_separators = [&] {
        while (at < text.size() && is_separator(text[at])) ++at;
    };
    const auto ends_token = [&](usize i) { return i >= text.size() || is_separator(text[i]); };
    const auto skip_characters = [&](usize limit) {
        for (usize n = 0; n < limit && at < text.size() && !at_newline(); ++n, ++at) {
            if (text[at] < 0x20 || text[at] > 0x7e) return;
        }
    };
    while (true) {
        skip_separators();
        if (address && at < text.size()) {
            usize digits = 0;
            while (at + digits < text.size() && hex_value(text[at + digits]) >= 0) ++digits;
            if (digits < 4 || digits > 8 || !ends_token(at + digits)) return std::nullopt;
            at += digits;
        }
        usize count = 0;
        usize behind_pairs = at;
        for (; count < kLineBytes; ++count) {
            skip_separators();
            if (at + 1 >= text.size() || hex_value(text[at]) < 0 || hex_value(text[at + 1]) < 0 || !ends_token(at + 2)) break;
            out.push_back(static_cast<u8>(hex_value(text[at]) * 16 + hex_value(text[at + 1])));
            at += 2;
            behind_pairs = at;
        }
        if (count < kLineBytes) {  // the last line
            if (at == text.size()) break;
            if (!ascii || count == 0) return std::nullopt;
            skip_characters(count);
            while (at < text.size() && is_space(text[at])) ++at;
            if (at != text.size()) return std::nullopt;
            break;
        }
        at = behind_pairs;
        while (at < text.size() && is_separator(text[at]) && !at_newline()) ++at;
        if (at == text.size()) break;
        if (!at_newline() && ascii) skip_characters(kLineBytes);
        if (at == text.size()) break;
        if (!at_newline()) return std::nullopt;
    }
    if (out.empty()) return std::nullopt;
    return out;
}

/// "%xx" to its character. A '%' without two digits ends the text.
[[nodiscard]] std::string percent_decoded(std::string_view text) {
    std::string out;
    for (usize at = 0; at < text.size(); ++at) {
        if (text[at] != '%') {
            out.push_back(text[at]);
            continue;
        }
        if (at + 2 >= text.size() || hex_value(text[at + 1]) < 0 || hex_value(text[at + 2]) < 0) break;
        out.push_back(static_cast<char>(hex_value(text[at + 1]) * 16 + hex_value(text[at + 2])));
        at += 2;
    }
    return out;
}

/// What the call answers when it succeeds, or its last error.
struct Answer {
    u32 error{0};
    u32 skip{0};
    u32 format{0};
    std::vector<u8> bytes;
};

/// Every format but the binary one: the decodings `format` stands for, in
/// Windows' order, up to the first that takes the text and fits `room`.
[[nodiscard]] Answer decode_text(std::string_view text, u32 format, bool strict, usize room) {
    Answer answer;
    answer.error = error_codes::ERROR_INVALID_DATA;
    const auto attempt = [&](Bytes bytes, u32 result_format) {
        if (!bytes) answer.error = error_codes::ERROR_INVALID_DATA;
        else if (bytes->size() > room) answer.error = error_codes::ERROR_MORE_DATA;
        else {
            answer.error = 0;
            answer.format = result_format;
            answer.bytes = std::move(*bytes);
        }
        return answer.error == 0;
    };
    const auto header = [&](u32 result_format) {
        const auto begin = find_marker(text, "BEGIN ", 0);
        if (!begin) return attempt(std::nullopt, result_format);
        const auto end = find_marker(text, "END ", begin->end);
        const bool done = attempt(end ? decode_base64(text.substr(begin->end, end->begin - begin->end), false, strict) : std::nullopt, result_format);
        answer.skip = static_cast<u32>(begin->begin);
        return done;
    };
    const auto base64 = [&](bool uri, bool exact) {
        answer.skip = 0;
        return attempt(decode_base64(text, uri, exact), uri ? kBase64Uri : kBase64);
    };
    const auto dump = [&](bool address, bool ascii, u32 result_format) {
        return attempt(decode_hex_dump(text, address, ascii), result_format);
    };
    switch (format) {
    case kBase64Header:
    case kBase64RequestHeader:
    case kBase64X509CrlHeader:
        (void)header(format);
        break;
    case kBase64:
        (void)(base64(false, true) || (!strict && (base64(true, true) || base64(false, false))));
        break;
    case kBase64Uri:
        (void)(base64(true, true) || (!strict && base64(false, false)));
        break;
    case kBase64Any:
    case kAny:
        (void)(header(kBase64Header) || base64(false, strict) || base64(true, true));
        break;
    case kHex:
    case kHexRaw:
        (void)attempt(decode_hex(text), format);
        break;
    case kHexAscii:
        (void)dump(false, true, kHexAscii);
        break;
    case kHexAddr:
        (void)dump(true, false, kHexAddr);
        break;
    case kHexAsciiAddr:
        (void)dump(true, true, kHexAsciiAddr);
        break;
    case kHexAny:
        (void)(dump(true, false, kHexAddr) || dump(true, true, kHexAsciiAddr) || attempt(decode_hex(text), kHex) ||
               dump(false, true, kHexAscii));
        break;
    default:
        break;
    }
    return answer;
}

/// `count` characters at `at`, or up to a NUL when `count` is 0. Text that
/// cannot be read to its stated end ends there. A stated length past any real
/// text (such as -1) ends behind the first NUL, which no format accepts.
template <typename Char>
[[nodiscard]] std::optional<std::basic_string<Char>> read_text(Marshaler& m, GuestAddr at, u32 count) {
    constexpr u32 kLongest = 64u << 20;
    constexpr usize kPage = 4096;
    std::basic_string<Char> text;
    const bool to_nul = count == 0 || count > kLongest;
    const usize limit = to_nul ? std::numeric_limits<u32>::max() : count;
    std::vector<Char> chunk;
    while (text.size() < limit) {
        const GuestAddr from = at + text.size() * sizeof(Char);
        usize n = std::max<usize>(1, (kPage - from % kPage) / sizeof(Char));
        n = std::min(n, limit - text.size());
        chunk.resize(n);
        if (m.memory().read_bytes(from, reinterpret_cast<u8*>(chunk.data()), n * sizeof(Char)).is_err()) {
            if (text.empty()) return std::nullopt;
            break;
        }
        const auto nul = to_nul ? std::find(chunk.begin(), chunk.end(), Char{0}) : chunk.end();
        text.append(chunk.begin(), nul);
        if (nul != chunk.end()) {
            if (count != 0) text.push_back(Char{0});
            break;
        }
    }
    return text;
}

/// memcpy() inside the guest; false once it has raised the guest's fault.
[[nodiscard]] bool copy_guest_bytes(Marshaler& m, GuestAddr from, GuestAddr to, u32 count) {
    std::vector<u8> chunk(std::min<u32>(count, 4096));
    for (u32 done = 0; done < count;) {
        const u32 n = std::min<u32>(count - done, 4096);
        if (m.memory().read_bytes(from + done, chunk.data(), n).is_err()) {
            raise_access_violation(m, from + done, false);
            return false;
        }
        if (m.memory().write_bytes(to + done, chunk.data(), n).is_err()) {
            raise_access_violation(m, to + done, true);
            return false;
        }
        done += n;
    }
    return true;
}

struct Arguments {
    GuestAddr text;
    u32 length;
    u32 flags;
    GuestAddr out;
    GuestAddr size;
    GuestAddr skip;
    GuestAddr format;
};

[[nodiscard]] u32 string_to_binary(Marshaler& m, const Arguments& a, bool wide) {
    if (a.text == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }
    const auto capacity = m.read_u32(a.size);
    if (capacity.is_err()) {  // measured: Windows faults on a NULL pcbBinary
        raise_access_violation(m, a.size, false);
        return 0;
    }
    const bool strict = (a.flags & kStrict) != 0;
    const u32 format = a.flags & ~(kStrict | kPercentEscape);
    // The binary format takes the bytes as they are, UTF-16 ones too.
    const bool raw = format == kBinary;
    std::string text;
    if (wide && !raw) {
        const auto characters = read_text<char16_t>(m, a.text, a.length);
        if (!characters) {
            raise_access_violation(m, a.text, false);
            return 0;
        }
        // WideCharToMultiByte's own answer to no characters and to a length
        // past INT_MAX.
        if (characters->empty() || a.length > static_cast<u32>(std::numeric_limits<i32>::max())) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            return 0;
        }
        text = ntdll::utf16_to_acp(*characters);
    } else if (!raw || a.length == 0) {
        const auto characters = read_text<char>(m, a.text, a.length);
        if (!characters) {
            raise_access_violation(m, a.text, false);
            return 0;
        }
        text = *characters;
    }
    if (a.skip != 0) (void)m.write_u32(a.skip, 0);
    if (a.format != 0) (void)m.write_u32(a.format, 0);

    const usize room = a.out == 0 ? std::numeric_limits<usize>::max() : capacity.value();
    Answer answer;
    if (!raw) {
        const bool hexadecimal = format == kHex || format == kHexRaw || format == kHexAscii || format == kHexAny ||
                                 format == kHexAddr || format == kHexAsciiAddr;
        if ((a.flags & kPercentEscape) != 0 && !hexadecimal) text = percent_decoded(text);
        answer = decode_text(text, format, strict, room);
    }
    if (raw || (format == kAny && answer.error != 0)) {
        if (wide && !raw && !strict) {
            set_last_error(kErrorInvalidUserBuffer);  // measured
            return 0;
        }
        // Measured: the size of the buffer decides, not the length of the
        // text. What lies behind the text is copied with it.
        u32 size = capacity.value();
        if (a.out == 0) {
            size = raw && a.length != 0 ? a.length : static_cast<u32>(text.size());
        } else if (wide && !raw) {
            const usize count = std::min<usize>(size, text.size());
            if (m.memory().write_bytes(a.out, reinterpret_cast<const u8*>(text.data()), count).is_err()) {
                raise_access_violation(m, a.out, true);
                return 0;
            }
        } else if (!copy_guest_bytes(m, a.text, a.out, size)) {
            return 0;
        }
        (void)m.write_u32(a.size, size);
        if (a.format != 0) (void)m.write_u32(a.format, kBinary);
        return 1;
    }
    if (a.skip != 0) (void)m.write_u32(a.skip, answer.skip);
    if (answer.error != 0) {  // *pcbBinary stays as it was
        set_last_error(answer.error);
        return 0;
    }
    if (a.out != 0 && !answer.bytes.empty() &&
        m.memory().write_bytes(a.out, answer.bytes.data(), answer.bytes.size()).is_err()) {
        raise_access_violation(m, a.out, true);
        return 0;
    }
    (void)m.write_u32(a.size, static_cast<u32>(answer.bytes.size()));
    if (a.format != 0) (void)m.write_u32(a.format, answer.format);
    VITREO_TRACE("[crypt32] CryptStringToBinary%s flags=0x%x in=%zu out=%zu\n", wide ? "W" : "A", a.flags, text.size(),
                 answer.bytes.size());
    return 1;
}

[[nodiscard]] Arguments arguments(Marshaler& m) {
    return {m.arg_ptr(0), m.arg32(1), m.arg32(2), m.arg_ptr(3), m.arg_ptr(4), m.arg_ptr(5), m.arg_ptr(6)};
}

} // namespace

// BOOL CryptStringToBinaryA(LPCSTR pszString, DWORD cchString, DWORD dwFlags,
//     BYTE* pbBinary, DWORD* pcbBinary, DWORD* pdwSkip, DWORD* pdwFlags)
u32 Crypt32Manager::crypt_string_to_binary_a(Marshaler& m) {
    return string_to_binary(m, arguments(m), false);
}

// The same with LPCWSTR text, converted to the ANSI code page first.
u32 Crypt32Manager::crypt_string_to_binary_w(Marshaler& m) {
    return string_to_binary(m, arguments(m), true);
}

} // namespace vitreo::winapi::crypt32
