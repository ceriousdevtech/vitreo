// SPDX-License-Identifier: LGPL-2.1-only
/// URLMON's MIME detection and COM-owned output.

#include "urlmon.hpp"

#include "capsule/registry/registry.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::winapi::inline urlmon {
namespace {

using namespace std::string_view_literals;

// Microsoft Learn FindMimeFromData and Urlmon.h.
constexpr u32 kUrlAsFilename = 0x01;
constexpr u32 kEnableMimeSniffing = 0x02;
constexpr u32 kIgnoreTextPlain = 0x04;
constexpr u32 kServerMime = 0x08;
constexpr u32 kRespectTextPlain = 0x10;
constexpr u32 kUpdatedImageMimes = 0x20;
constexpr usize kSniffLimit = 256;
constexpr u32 kFileNotFound = 0x80070000u | error_codes::ERROR_FILE_NOT_FOUND;

enum class ContentKind { Ambiguous, Unknown, Text, Binary };

ContentKind mime_kind(std::string_view mime) {
    if (mime == "text/plain" || mime == "application/octet-stream") {
        return ContentKind::Ambiguous;
    }
    constexpr std::string_view text_types[] = {
        "text/html", "text/xml", "text/richtext", "text/scriptlet",
        "application/postscript", "application/base64", "application/macbinhex40",
        "application/xml", "application/atom+xml", "application/rss+xml",
    };
    constexpr std::string_view binary_types[] = {
        "audio/x-aiff", "audio/basic", "audio/mid", "audio/wav",
        "image/gif", "image/jpeg", "image/pjpeg", "image/png", "image/x-png",
        "image/tiff", "image/bmp", "image/x-jg", "image/x-emf", "image/x-wmf",
        "video/avi", "video/mpeg", "application/pdf", "application/x-compressed",
        "application/x-zip-compressed", "application/x-gzip-compressed",
        "application/java", "application/x-msdownload",
    };
    if (std::ranges::find(text_types, mime) != std::end(text_types)) return ContentKind::Text;
    if (std::ranges::find(binary_types, mime) != std::end(binary_types)) return ContentKind::Binary;
    return ContentKind::Unknown;
}

char ascii_lower(char ch) {
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

std::string lower_ascii(std::string_view input) {
    std::string output(input);
    std::ranges::transform(output, output.begin(), ascii_lower);
    return output;
}

bool is_plain_text(std::string_view bytes) {
    if (bytes.ends_with('\0')) bytes.remove_suffix(1);
    return std::ranges::all_of(bytes, [](unsigned char ch) {
        return ch >= 0x20 || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f';
    });
}

std::string_view sniff(std::string_view bytes, std::string_view proposed,
                       bool updated, bool sniff_html) {
    struct Signature {
        std::string_view bytes;
        std::string_view mime;
        usize minimum = 0;
    };
    constexpr Signature signatures[] = {
        {"\x89PNG\r\n\x1a\n"sv, "image/x-png", 9},
        {"\xff\xd8\xff"sv, "image/pjpeg"},
        {"GIF87a", "image/gif"},
        {"GIF89a", "image/gif"},
        {"II\x2a\0"sv, "image/tiff"},
        {"MM\0\x2a"sv, "image/tiff"},
        {"BM", "image/bmp"},
        {"\xd7\xcd\xc6\x9a"sv, "image/x-wmf"},
        {"\x01\0\x09\0"sv, "image/x-wmf"},
        {"\x02\0\x09\0"sv, "image/x-wmf"},
        {"MThd", "audio/mid"},
        {".snd", "audio/basic"},
        {"\0\0\x01\xba"sv, "video/mpeg"},
        {"\0\0\x01\xb3"sv, "video/mpeg"},
        {"%PDF-", "application/pdf"},
        {"%!", "application/postscript"},
        {"PK\x03\x04"sv, "application/x-zip-compressed"},
        {"PK\x05\x06"sv, "application/x-zip-compressed"},
        {"PK\x07\x08"sv, "application/x-zip-compressed"},
        {"\x1f\x8b"sv, "application/x-gzip-compressed"},
        {"\x1f\x9d"sv, "application/x-compressed"},
        {"\xca\xfe\xba\xbe"sv, "application/java"},
        {"MZ", "application/x-msdownload"},
        {"{\\rtf", "text/richtext"},
        {"(This file must be converted with BinHex 4.0)", "application/macbinhex40"},
    };
    for (const auto& entry : signatures) {
        if (bytes.size() < entry.minimum || !bytes.starts_with(entry.bytes)) continue;
        if (updated && entry.mime == "image/x-png") return "image/png";
        if (updated && entry.mime == "image/pjpeg") return "image/jpeg";
        return entry.mime;
    }

    if (bytes.size() >= 13) {
        const auto kind = bytes.substr(8, 4);
        if (bytes.starts_with("RIFF") && kind == "WAVE") return "audio/wav";
        if (bytes.starts_with("RIFF") && kind == "AVI ") return "video/avi";
        if (bytes.starts_with("FORM") && (kind == "AIFF" || kind == "AIFC")) return "audio/x-aiff";
    }
    if (bytes.size() >= 44 && bytes.starts_with("\x01\0\0\0"sv) &&
        bytes.substr(40, 4) == " EMF") {
        return "image/x-emf";
    }

    const std::string text = lower_ascii(bytes);
    if (text.find("<?xml") != std::string::npos) {
        return proposed == "application/xml" ? proposed : "text/xml";
    }
    if (text.find("<scriptlet") != std::string::npos) return "text/scriptlet";
    if (sniff_html && !proposed.starts_with("image/")) {
        constexpr std::string_view tags[] = {"<html", "<head", "<body", "<script", "<!doctype html"};
        for (const auto tag : tags) {
            if (text.find(tag) != std::string::npos) return "text/html";
        }
    }
    return {};
}

int hex_digit(char ch) {
    ch = ascii_lower(ch);
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    return -1;
}

std::string url_extension(std::string_view url, bool as_filename) {
    if (const auto end = url.find_first_of("?#"); end != std::string_view::npos) {
        url = url.substr(0, end);
    }
    if (!as_filename) {
        if (const auto authority = url.find("://"); authority != std::string_view::npos) {
            const auto slash = url.find('/', authority + 3);
            if (slash == std::string_view::npos) return {};
            url.remove_prefix(slash);
        }
    }
    if (const auto slash = url.find_last_of("/\\"); slash != std::string_view::npos) {
        url.remove_prefix(slash + 1);
    }
    std::string filename;
    for (usize pos = 0; pos < url.size(); ++pos) {
        if (!as_filename && url[pos] == '%' && pos + 2 < url.size()) {
            const int high = hex_digit(url[pos + 1]);
            const int low = hex_digit(url[pos + 2]);
            if (high >= 0 && low >= 0) {
                filename.push_back(static_cast<char>((high << 4) | low));
                pos += 2;
                continue;
            }
        }
        filename.push_back(url[pos]);
    }
    const auto dot = filename.rfind('.');
    return dot == std::string::npos ? std::string{} : filename.substr(dot);
}

std::optional<capsule::RegValue> registry_value(capsule::Registry& registry, capsule::RegHandle root,
                                               std::wstring_view key_path,
                                               std::wstring_view value_name) {
    const auto key = registry.open_key(root, key_path, false);
    if (key.is_err()) return std::nullopt;
    auto value = registry.query_value(key.value(), value_name);
    registry.close_key(key.value());
    if (value.is_err()) return std::nullopt;
    return std::move(value.value());
}

std::optional<std::wstring> class_string(capsule::Registry& registry, std::wstring_view key_path,
                                         std::wstring_view value_name) {
    const auto value = registry_value(registry, capsule::HKEY_CLASSES_ROOT, key_path, value_name);
    if (!value) return std::nullopt;
    const auto* text = std::get_if<std::wstring>(&value->data);
    if (text == nullptr) return std::nullopt;
    return *text;
}

struct FileAssociation {
    std::string mime;
    bool registered_application = false;
};

FileAssociation file_association(capsule::Registry* registry, std::string_view extension,
                                 bool look_for_application) {
    if (registry == nullptr || extension.empty()) return {};
    const auto wide = utf8_to_utf16(extension);
    const std::wstring key(wide.begin(), wide.end());
    FileAssociation result;
    if (const auto mime = class_string(*registry, key, L"Content Type")) {
        const std::vector<u16> units(mime->begin(), mime->end());
        result.mime = utf16_to_utf8(units.data(), static_cast<int>(units.size()));
    } else if (look_for_application) {
        // Windows consults the opener only for an extension without a MIME
        // registration. An unmatched known Content Type falls back to the
        // generic classification of the bytes.
        if (const auto cls = class_string(*registry, key, L""); cls && !cls->empty()) {
            const auto command = class_string(*registry, *cls + L"\\shell\\open\\command", L"");
            result.registered_application = command && !command->empty();
        }
    }
    return result;
}

bool mime_sniffing_safety(const UrlmonManager::Services& services) {
    if (services.registry == nullptr || !services.process_image_path) return false;
    const auto image = services.process_image_path();
    if (!image || image->empty()) return false;
    const std::string_view name = std::string_view(*image).substr(image->find_last_of("/\\") + 1);
    const auto wide = utf8_to_utf16(name);
    const std::wstring process(wide.begin(), wide.end());
    constexpr auto policy = L"SOFTWARE\\Policies\\Microsoft\\Internet Explorer\\Main\\FeatureControl\\FEATURE_MIME_SNIFFING";
    constexpr auto preference = L"SOFTWARE\\Microsoft\\Internet Explorer\\Main\\FeatureControl\\FEATURE_MIME_SNIFFING";
    // Microsoft Learn, Introduction to Feature Controls: administrative
    // policies, then per-user preferences, then machine preferences.
    constexpr std::pair<capsule::RegHandle, std::wstring_view> locations[] = {
        {capsule::HKEY_LOCAL_MACHINE, policy},
        {capsule::HKEY_CURRENT_USER, policy},
        {capsule::HKEY_CURRENT_USER, preference},
        {capsule::HKEY_LOCAL_MACHINE, preference},
    };
    for (const auto& [root, key] : locations) {
        if (const auto value = registry_value(*services.registry, root, key, process)) {
            if (const auto* enabled = std::get_if<u32>(&value->data)) return *enabled != 0;
        }
    }
    return false;
}

} // namespace

void UrlmonManager::impl_FindMimeFromData(Marshaler& m) {
    const GuestAddr url_address = m.arg_ptr(1);
    const GuestAddr buffer = m.arg_ptr(2);
    const u32 size = m.arg32(3);
    const GuestAddr proposed_address = m.arg_ptr(4);
    const u32 flags = m.arg32(5);
    const GuestAddr output = m.arg_ptr(6);
    // Windows accepts pBC without consulting it for ordinary calls, and
    // accepts nonzero dwReserved and unknown flag bits.
    if (output == 0 || (url_address == 0 && buffer == 0)) {
        m.set_return(hresult::E_INVALIDARG);
        return;
    }
    set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
    if (buffer != 0 && size == 0) {
        m.set_return(hresult::E_FAIL);
        return;
    }

    const auto url = url_address != 0 ? m.read_wide_string(url_address)
                                      : VResult<std::string>::ok(std::string{});
    const auto supplied = proposed_address != 0 ? m.read_wide_string(proposed_address)
                                                : VResult<std::string>::ok(std::string{});
    if (url.is_err() || supplied.is_err()) {
        m.set_return(hresult::E_INVALIDARG);
        return;
    }
    const std::string_view proposed = std::string_view(supplied.value()).substr(0, supplied.value().find(';'));
    const std::string normalized = lower_ascii(proposed);
    const auto extension = url_extension(url.value(), (flags & kUrlAsFilename) != 0);
    const ContentKind proposed_kind = mime_kind(normalized);
    const bool proposed_plain = normalized == "text/plain";
    std::string answer;
    if (buffer == 0 || (flags & kServerMime) != 0) {
        if (proposed_address != 0) {
            answer = proposed;
        } else {
            if (url.value().empty()) {
                m.set_return(hresult::E_FAIL);
                return;
            }
            answer = file_association(m_services.registry, extension, false).mime;
            if (answer.empty()) {
                m.set_return(buffer != 0 ? hresult::E_FAIL : kFileNotFound);
                return;
            }
        }
    } else if (proposed_address != 0 &&
               proposed_kind == ContentKind::Unknown) {
        answer = proposed;
    } else {
        const bool force_sniffing = (flags & kEnableMimeSniffing) != 0 ||
            (proposed_plain && (flags & kIgnoreTextPlain) != 0);
        const bool safe_sniffing = !force_sniffing && mime_sniffing_safety(m_services);
        if (safe_sniffing && proposed_plain) {
            set_last_error(error_codes::ERROR_SUCCESS);
            answer = proposed;
        } else {
            std::array<Byte, kSniffLimit> prefix{};
            const usize length = std::min<usize>(size, prefix.size());
            if (m_memory.read_bytes(buffer, prefix.data(), length).is_err()) {
                m.set_return(hresult::E_INVALIDARG);
                return;
            }
            const std::string_view bytes(reinterpret_cast<const char*>(prefix.data()), length);
            if (!proposed_plain || (flags & kRespectTextPlain) == 0) {
                answer = sniff(bytes, normalized, (flags & kUpdatedImageMimes) != 0,
                               !safe_sniffing);
            }
            if (answer.empty()) {
                const bool text = is_plain_text(bytes);
                if (proposed_kind == (text ? ContentKind::Text : ContentKind::Binary)) {
                    answer = proposed;
                } else {
                    const auto assoc = file_association(m_services.registry, extension, true);
                    if (!assoc.mime.empty() && mime_kind(lower_ascii(assoc.mime)) == ContentKind::Unknown) {
                        answer = assoc.mime;
                    } else {
                        if (assoc.registered_application) {
                            set_last_error(error_codes::ERROR_TOO_MANY_POSTS);
                        }
                        answer = text && !assoc.registered_application
                            ? "text/plain" : "application/octet-stream";
                    }
                }
            }
        }
    }

    if (m_services.task_memory == nullptr) {
        m.set_return(hresult::E_OUTOFMEMORY);
        return;
    }
    auto wide = utf8_to_utf16(answer);
    wide.push_back(0);
    const auto size_bytes = wide.size() * sizeof(u16);
    const GuestAddr allocation = m_services.task_memory->allocate(size_bytes);
    if (allocation == 0) {
        m.set_return(hresult::E_OUTOFMEMORY);
        return;
    }
    if (m_memory.write_bytes(allocation, reinterpret_cast<const Byte*>(wide.data()), size_bytes).is_err() ||
        m.write_ptr(output, allocation).is_err()) {
        m_services.task_memory->free(allocation);
        m.set_return(hresult::E_INVALIDARG);
        return;
    }
    m.set_return(hresult::S_OK);
}

} // namespace vitreo::winapi::urlmon
