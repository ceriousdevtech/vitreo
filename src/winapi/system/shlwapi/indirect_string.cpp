// SPDX-License-Identifier: LGPL-2.1-only
/// @file indirect_string.cpp
/// @brief "@file,-id" indirect strings (see indirect_string.hpp).

#include "winapi/system/shlwapi/indirect_string.hpp"

#include "core/pe/parser/manifest_info.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/pe/parser/pe_parser.hpp"

#include <mutex>

namespace vitreo::winapi::shlwapi_indirect {

namespace {

constexpr u32 kErrorFileNotFound = 2;
constexpr u32 kErrorInvalidData = 13;
constexpr u16 kRtString = 6;

struct HostSlot {
    std::mutex mutex;
    IndirectStringHost host;
};

HostSlot& slot() {
    static auto* s = new HostSlot();
    return *s;
}

std::string to_utf8(std::u16string_view s) {
    std::string out;
    for (usize i = 0; i < s.size(); ++i) {
        u32 c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00u);
            ++i;
        }
        if (c < 0x80) out.push_back(static_cast<char>(c));
        else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (c >> 18)));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

std::u16string from_utf8(std::string_view s) {
    std::u16string out;
    for (usize i = 0; i < s.size();) {
        const u8 b = static_cast<u8>(s[i]);
        u32 c = b;
        usize n = 1;
        if (b >= 0xF0) { c = b & 0x07; n = 4; }
        else if (b >= 0xE0) { c = b & 0x0F; n = 3; }
        else if (b >= 0xC0) { c = b & 0x1F; n = 2; }
        if (i + n > s.size()) n = 1;
        for (usize k = 1; k < n; ++k) c = (c << 6) | (static_cast<u8>(s[i + k]) & 0x3F);
        i += n;
        if (c >= 0x10000) {
            c -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (c >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (c & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(c));
        }
    }
    return out;
}

bool is_absolute(std::u16string_view path) {
    if (path.size() >= 2 && path[1] == u':') return true;
    return path.size() >= 2 && (path[0] == u'\\' || path[0] == u'/') && (path[1] == u'\\' || path[1] == u'/');
}

/// LoadString's view of string-table resource @p id: block id/16 + 1,
/// entry id % 16, each entry a WORD length then that many UTF-16 units.
std::optional<std::u16string> string_resource(std::span<const u8> image, u32 id) {
    auto parsed = pe::parse_pe(image);
    if (parsed.is_err()) return std::nullopt;
    const auto block = pe::pe_resource_by_id(image, parsed.value(), kRtString, static_cast<u16>(id / 16 + 1));
    if (block.empty()) return std::nullopt;
    usize at = 0;
    for (u32 entry = 0; entry < 16; ++entry) {
        if (at + 2 > block.size()) return std::nullopt;
        const u16 length = static_cast<u16>(block[at] | (block[at + 1] << 8));
        at += 2;
        if (entry == id % 16) {
            if (length == 0 || at + 2ull * length > block.size()) return std::nullopt;
            std::u16string text(length, u'\0');
            for (u16 k = 0; k < length; ++k)
                text[k] = static_cast<char16_t>(block[at + 2 * k] | (block[at + 2 * k + 1] << 8));
            return text;
        }
        at += 2ull * length;
    }
    return std::nullopt;
}

} // namespace

void set_indirect_string_host(IndirectStringHost host) {
    std::lock_guard lock(slot().mutex);
    slot().host = std::move(host);
}

std::u16string expand_environment(std::u16string_view text) {
    IndirectStringHost host;
    {
        std::lock_guard lock(slot().mutex);
        host = slot().host;
    }
    std::u16string out;
    for (usize i = 0; i < text.size();) {
        if (text[i] == u'%') {
            const usize end = text.find(u'%', i + 1);
            if (end != std::u16string_view::npos && end > i + 1) {
                const auto name = text.substr(i + 1, end - i - 1);
                std::optional<std::string> value;
                if (host.env) value = host.env(to_utf8(name));
                if (value) {
                    out += from_utf8(*value);
                    i = end + 1;
                    continue;
                }
            }
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

IndirectString load_indirect_string(std::u16string_view spec, std::span<const std::u16string> directories) {
    IndirectString result;
    // "path,-id[;comment]": the last comma separates the module.
    const usize comma = spec.rfind(u',');
    if (comma == std::u16string_view::npos) {
        result.error = kErrorInvalidData;
        return result;
    }
    std::u16string_view id_text = spec.substr(comma + 1);
    if (const usize semi = id_text.find(u';'); semi != std::u16string_view::npos) id_text = id_text.substr(0, semi);
    if (id_text.size() < 2 || id_text[0] != u'-') {
        result.error = kErrorInvalidData;
        return result;
    }
    u64 id = 0;
    for (usize i = 1; i < id_text.size(); ++i) {
        if (id_text[i] < u'0' || id_text[i] > u'9') {
            result.error = kErrorInvalidData;
            return result;
        }
        id = id * 10 + static_cast<u64>(id_text[i] - u'0');
        if (id > 0xFFFF) id = 0x10000;
    }
    const std::u16string path = expand_environment(spec.substr(0, comma));
    IndirectStringHost host;
    {
        std::lock_guard lock(slot().mutex);
        host = slot().host;
    }
    std::vector<std::u16string> candidates;
    if (is_absolute(path)) {
        candidates.push_back(path);
    } else {
        for (const auto& dir : directories) {
            std::u16string full = dir;
            if (!full.empty() && full.back() != u'\\' && full.back() != u'/') full.push_back(u'\\');
            full += path;
            candidates.push_back(std::move(full));
        }
    }
    for (const auto& candidate : candidates) {
        if (!host.read_file) break;
        const auto image = host.read_file(to_utf8(candidate));
        if (!image) continue;
        if (id <= 0xFFFF) {
            if (auto text = string_resource(*image, static_cast<u32>(id))) {
                result.text = std::move(*text);
                return result;
            }
        }
        break;  // the module was found; the id is not in it
    }
    result.error = kErrorFileNotFound;
    return result;
}

namespace {

constexpr u32 kSOk = 0, kEFail = 0x80004005u, kEInvalidArg = 0x80070057u;

// HRESULT SHLoadIndirectString(PCWSTR pszSource, PWSTR pszOutBuf,
//                              UINT cchOutBuf, void** ppvReserved)
//
// Learn SHLoadIndirectString; measured on Windows 11 (gimp_misc_probe
// "shlis", x86 = x64): NULL source E_INVALIDARG; NULL output buffer faults;
// cchOutBuf 0 S_OK with nothing written; a string not starting with '@' is
// copied, truncated to cchOutBuf - 1 characters plus NUL, S_OK; "@module,-id"
// loads the module's string (the module found as LoadLibrary would, here the
// system directories), E_FAIL with an empty output when it cannot be loaded
// or does not fit; a package reference "@{...}" for a package that is not
// installed is E_INVALIDARG with the buffer untouched (Vitreo installs no
// packages). ppvReserved is ignored.
void shlwapi_SHLoadIndirectString(Marshaler& m) {
    const GuestAddr src = m.arg_ptr(0), out = m.arg_ptr(1);
    const u32 cch = m.arg32(2);
    if (src == 0) {
        m.set_return(kEInvalidArg);
        return;
    }
    std::u16string source;
    for (GuestAddr p = src;; p += 2) {
        const auto unit = m.read_u16(p);
        if (unit.is_err() || unit.value() == 0) break;
        source.push_back(static_cast<char16_t>(unit.value()));
    }
    if (cch == 0) {
        m.set_return(kSOk);
        return;
    }
    if (out == 0) {
        (void)m.raise_access_violation(true, 0);
        return;
    }
    const auto put = [&](std::u16string_view text) {
        for (usize i = 0; i < text.size(); ++i) (void)m.write_u16(out + 2 * i, text[i]);
        (void)m.write_u16(out + 2 * text.size(), 0);
    };
    if (source.empty() || source[0] != u'@') {
        put(std::u16string_view(source).substr(0, std::min<usize>(source.size(), cch - 1)));
        m.set_return(kSOk);
        return;
    }
    if (source.size() > 1 && source[1] == u'{') {
        m.set_return(kEInvalidArg);
        return;
    }
    static const std::u16string kDirs[] = {u"C:\\Windows\\System32", u"C:\\Windows"};
    const auto loaded = load_indirect_string(std::u16string_view(source).substr(1), kDirs);
    if (loaded.error != 0 || loaded.text.size() + 1 > cch) {
        (void)m.write_u16(out, 0);
        m.set_return(kEFail);
        return;
    }
    put(loaded.text);
    m.set_return(kSOk);
}

constexpr ExportRow<void> kIndirectStringExports[] = {
    row<void, shlwapi_SHLoadIndirectString>("SHLoadIndirectString", 487, 16),
};

} // namespace

void add_shlwapi_indirect_string_exports(DllExports& exports) { append_rows(exports, kIndirectStringExports); }

} // namespace vitreo::winapi::shlwapi_indirect
