// SPDX-License-Identifier: LGPL-2.1-only

/// @file shell_association.cpp
/// @brief HKCR verb commands for ShellExecute and their command-line
/// substitution.
///
/// Contract: Learn "Launching Applications" and ShellExecuteW (lpOperation
/// NULL: the default verb, else "open", else the first verb), "Registering
/// an Application to a URI Scheme" (HKCR\<scheme> with "URL Protocol",
/// shell\open\command, %1). Measured: tools/oracle_probe/
/// shell_assoc_probe.expected.

#include "winapi/system/shell32/shell_association.hpp"
#include "winapi/system/shell32/shell_paths.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "capsule/registry/registry.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <optional>
#include <variant>

namespace vitreo::winapi::inline shell32 {

namespace {

// The capsule registry stores one wchar_t per UTF-16 code unit, as
// advapi32 writes guest strings.
std::wstring to_registry_text(std::string_view utf8) {
    const std::vector<u16> units = utf8_to_utf16(utf8);
    return std::wstring(units.begin(), units.end());
}

std::string from_registry_text(const std::wstring& text) {
    std::vector<u16> units(text.begin(), text.end());
    return utf16_to_utf8(units.data(), static_cast<int>(units.size()));
}

struct RegString {
    std::wstring text;
    bool expand = false;
};

std::optional<RegString> query_string(capsule::Registry& registry,
                                      capsule::RegHandle key,
                                      std::wstring_view name) {
    auto value = registry.query_value(key, name);
    if (value.is_err()) return std::nullopt;
    const auto* text = std::get_if<std::wstring>(&value.value().data);
    if (text == nullptr) return std::nullopt;
    if (value.value().type == capsule::RegType::Sz) return RegString{*text, false};
    if (value.value().type == capsule::RegType::ExpandSz) return RegString{*text, true};
    return std::nullopt;
}

bool is_scheme_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '+' || c == '-' ||
           c == '.';
}

// RFC 3986 section 5.2.4.
std::string remove_dot_segments(std::string_view path) {
    std::string in(path);
    std::string out;
    while (!in.empty()) {
        if (in.rfind("../", 0) == 0) {
            in.erase(0, 3);
        } else if (in.rfind("./", 0) == 0) {
            in.erase(0, 2);
        } else if (in.rfind("/./", 0) == 0) {
            in.erase(0, 2);
        } else if (in == "/.") {
            in = "/";
        } else if (in.rfind("/../", 0) == 0 || in == "/..") {
            in = in.size() == 3 ? std::string("/") : in.substr(3);
            const usize last = out.rfind('/');
            out.erase(last == std::string::npos ? 0 : last);
        } else if (in == "." || in == "..") {
            in.clear();
        } else {
            const usize next = in.find('/', in[0] == '/' ? 1 : 0);
            out += in.substr(0, next);
            in.erase(0, next == std::string::npos ? in.size() : next);
        }
    }
    return out;
}

} // namespace

std::string shell_url_scheme(std::string_view target) {
    const usize colon = target.find(':');
    if (colon == std::string_view::npos || colon < 2) return {};
    if (!std::isalpha(static_cast<unsigned char>(target[0]))) return {};
    if (!std::all_of(target.begin(), target.begin() + static_cast<std::ptrdiff_t>(colon),
                     is_scheme_char)) {
        return {};
    }
    std::string scheme(target.substr(0, colon));
    std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return scheme;
}

std::string_view trim_shell_url_suffix(std::string_view url) {
    while (!url.empty() &&
           (url.back() == ' ' || url.back() == '\t' || url.back() == '\r' ||
            url.back() == '\n')) {
        url.remove_suffix(1);
    }
    return url;
}

std::string canonical_shell_url(std::string_view url) {
    std::string out(trim_shell_url_suffix(url));
    const usize colon = out.find(':');
    if (colon == std::string::npos) return out;
    std::transform(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(colon),
                   out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (out.compare(colon + 1, 2, "//") != 0) return out;
    const usize authority_end = std::min(out.find_first_of("/?#", colon + 3), out.size());
    if (authority_end == out.size() || out[authority_end] != '/') {
        out.insert(authority_end, "/");
    }
    const usize path_end = std::min(out.find_first_of("?#", authority_end), out.size());
    const std::string path =
        remove_dot_segments(std::string_view(out).substr(authority_end, path_end - authority_end));
    return out.substr(0, authority_end) + path + out.substr(path_end);
}

bool substitute_association_command(std::string_view command, std::string_view target,
                                    std::string_view parameters,
                                    const std::vector<std::string>& arguments,
                                    std::string& out, char& unsupported) {
    static constexpr std::string_view kUnsupported = "0DdHhIiSsUuVvWw";
    out.clear();
    for (usize i = 0; i < command.size(); ++i) {
        const char c = command[i];
        if (c != '%' || i + 1 == command.size()) {
            out += c;
            continue;
        }
        const char p = command[i + 1];
        if (p == '1' || p == 'L' || p == 'l') {
            out += target;
        } else if (p == '*') {
            out += parameters;
        } else if (p >= '2' && p <= '9') {
            const usize index = static_cast<usize>(p - '2');
            if (index < arguments.size()) out += arguments[index];
        } else if (p == '%') {
            out += '%';
        } else if (kUnsupported.find(p) != std::string_view::npos) {
            unsupported = p;
            return false;
        } else {
            out += c;
            continue;
        }
        ++i;
    }
    return true;
}

void split_association_command(std::string_view command, std::string& program,
                               std::string& rest) {
    usize start = command.find_first_not_of(" \t");
    if (start == std::string_view::npos) {
        program.clear();
        rest.clear();
        return;
    }
    usize end;
    if (command[start] == '"') {
        ++start;
        end = command.find('"', start);
        program = std::string(command.substr(start, end == std::string_view::npos
                                                        ? std::string_view::npos
                                                        : end - start));
        end = end == std::string_view::npos ? command.size() : end + 1;
    } else {
        end = std::min(command.find_first_of(" \t", start), command.size());
        program = std::string(command.substr(start, end - start));
    }
    const usize args = command.find_first_not_of(" \t", end);
    rest = args == std::string_view::npos ? std::string() : std::string(command.substr(args));
}

ShellAssociation ShellPathManager::class_verb_command(const std::wstring& class_key,
                                                      const std::string& verb) {
    ShellAssociation result;
    auto shell = m_registry->open_key(capsule::HKEY_CLASSES_ROOT, class_key + L"\\shell",
                                      false);
    if (shell.is_err()) return result;
    const capsule::RegHandle shell_key = shell.value();
    const auto verbs = m_registry->enum_keys(shell_key);
    const auto default_verb = query_string(*m_registry, shell_key, L"");
    m_registry->close_key(shell_key);
    if (verbs.is_err() || verbs.value().empty()) return result;

    const auto open_command = [&](const std::wstring& name) {
        return m_registry->open_key(capsule::HKEY_CLASSES_ROOT,
                                    class_key + L"\\shell\\" + name + L"\\command", false);
    };
    std::wstring chosen = to_registry_text(verb);
    if (chosen.empty() && default_verb && !default_verb->text.empty()) {
        chosen = default_verb->text;
    }
    if (chosen.empty()) {
        if (auto key = open_command(L"open"); key.is_ok()) {
            m_registry->close_key(key.value());
            chosen = L"open";
        }
        for (usize i = 0; chosen.empty() && i < verbs.value().size(); ++i) {
            if (auto key = open_command(verbs.value()[i]); key.is_ok()) {
                m_registry->close_key(key.value());
                chosen = verbs.value()[i];
            }
        }
        if (chosen.empty()) return result;
    }

    result.status = ShellAssociation::Status::NoVerb;
    auto command_key = open_command(chosen);
    if (command_key.is_err()) return result;
    const auto command = query_string(*m_registry, command_key.value(), L"");
    const bool delegate =
        m_registry->query_value(command_key.value(), L"DelegateExecute").is_ok();
    m_registry->close_key(command_key.value());
    if (!command || command->text.empty()) {
        if (delegate) result.status = ShellAssociation::Status::Unsupported;
        return result;
    }
    result.status = ShellAssociation::Status::Found;
    result.command = from_registry_text(command->text);
    if (command->expand) result.command = expand_environment(result.command);
    return result;
}

ShellAssociation ShellPathManager::find_association(const std::string& class_name,
                                                    const std::string& verb,
                                                    bool url_protocol) {
    if (m_registry == nullptr || class_name.empty()) return {};
    const std::wstring key = to_registry_text(class_name);
    if (!url_protocol && key[0] != L'.') return class_verb_command(key, verb);

    auto class_key = m_registry->open_key(capsule::HKEY_CLASSES_ROOT, key, false);
    if (class_key.is_err()) {
        // SystemFileAssociations\.ext applies without an extension key.
        return url_protocol ? ShellAssociation{} : class_verb_command(L"SystemFileAssociations\\" + key, verb);
    }
    const bool is_protocol =
        m_registry->query_value(class_key.value(), L"URL Protocol").is_ok();
    const auto prog_id = query_string(*m_registry, class_key.value(), L"");
    const auto perceived = query_string(*m_registry, class_key.value(), L"PerceivedType");
    m_registry->close_key(class_key.value());
    if (url_protocol) {
        return is_protocol ? class_verb_command(key, verb) : ShellAssociation{};
    }
    if (prog_id && !prog_id->text.empty()) {
        ShellAssociation by_prog_id = class_verb_command(prog_id->text, verb);
        if (by_prog_id.status != ShellAssociation::Status::NoAssociation) return by_prog_id;
    }
    ShellAssociation by_extension = class_verb_command(key, verb);
    if (by_extension.status != ShellAssociation::Status::NoAssociation) return by_extension;
    // Learn "Perceived Types and Application Registration": verbs under
    // HKCR\SystemFileAssociations\<.ext> and \<PerceivedType> apply to
    // every file of that extension / perceived type, after its ProgID.
    ShellAssociation by_system = class_verb_command(L"SystemFileAssociations\\" + key, verb);
    if (by_system.status != ShellAssociation::Status::NoAssociation) return by_system;
    if (perceived && !perceived->text.empty()) {
        return class_verb_command(L"SystemFileAssociations\\" + perceived->text, verb);
    }
    return by_extension;
}

ShellAssociation ShellPathManager::document_association(const std::string& class_name, const std::string& verb) {
    return find_association(class_name, verb, false);
}

bool ShellPathManager::association_is_shortcut(const std::string& path) {
    // The extension's ProgID (or the extension key itself) with an
    // IsShortcut value (HKCR lnkfile / InternetShortcut / piffile,
    // tests/oracle_data/shell_shortcut_classes.expected).
    if (m_registry == nullptr) return false;
    const usize slash = path.find_last_of("\\/");
    const usize dot = path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return false;
    const std::wstring ext = to_registry_text(path.substr(dot));
    std::vector<std::wstring> classes;
    if (auto key = m_registry->open_key(capsule::HKEY_CLASSES_ROOT, ext, false); key.is_ok()) {
        if (const auto prog_id = query_string(*m_registry, key.value(), L"");
            prog_id && !prog_id->text.empty()) {
            classes.push_back(prog_id->text);
        }
        m_registry->close_key(key.value());
    }
    classes.push_back(ext);
    for (const auto& cls : classes) {
        auto key = m_registry->open_key(capsule::HKEY_CLASSES_ROOT, cls, false);
        if (key.is_err()) continue;
        const bool shortcut = m_registry->query_value(key.value(), L"IsShortcut").is_ok();
        m_registry->close_key(key.value());
        if (shortcut) return true;
    }
    return false;
}

std::optional<std::pair<std::string, i32>>
ShellPathManager::class_default_icon(const std::wstring& cls, const std::string& path) {
    // HKCR\<class>\DefaultIcon: "file,index" (Learn "How to Assign a Custom
    // Icon to a File Type"; "%1" is the file itself).
    if (m_registry == nullptr) return std::nullopt;
    auto key = m_registry->open_key(capsule::HKEY_CLASSES_ROOT, cls + L"\\DefaultIcon", false);
    if (key.is_err()) return std::nullopt;
    const auto value = query_string(*m_registry, key.value(), L"");
    m_registry->close_key(key.value());
    if (!value || value->text.empty()) return std::nullopt;
    std::string text = from_registry_text(value->text);
    if (value->expand) text = expand_environment(text);
    i32 index = 0;
    if (const usize comma = text.find_last_of(','); comma != std::string::npos) {
        const std::string number = text.substr(comma + 1);
        char* end = nullptr;
        const long parsed = std::strtol(number.c_str(), &end, 10);
        if (end != number.c_str()) {
            index = static_cast<i32>(parsed);
            text.resize(comma);
        }
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '"')) text.pop_back();
    while (!text.empty() && (text.front() == ' ' || text.front() == '"')) text.erase(0, 1);
    if (text == "%1") text = path;
    if (text.empty()) return std::nullopt;
    return std::make_pair(text, index);
}

std::optional<std::pair<std::string, i32>>
ShellPathManager::association_icon_location(const std::string& path) {
    // The class of the file's extension (its ProgID when the extension
    // names one): DefaultIcon, else the program of the class's default
    // verb, icon 0.
    if (m_registry == nullptr) return std::nullopt;
    const usize slash = path.find_last_of("\\/");
    const usize dot = path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return std::nullopt;
    const std::wstring ext = to_registry_text(path.substr(dot));
    std::vector<std::wstring> classes;
    if (auto key = m_registry->open_key(capsule::HKEY_CLASSES_ROOT, ext, false); key.is_ok()) {
        if (const auto prog_id = query_string(*m_registry, key.value(), L"");
            prog_id && !prog_id->text.empty()) {
            classes.push_back(prog_id->text);
        }
        m_registry->close_key(key.value());
    }
    classes.push_back(ext);
    for (const auto& cls : classes) {
        if (auto location = class_default_icon(cls, path)) return location;
    }
    const ShellAssociation assoc = find_association(path.substr(dot), "", false);
    if (assoc.status != ShellAssociation::Status::Found) return std::nullopt;
    std::string program, rest;
    split_association_command(assoc.command, program, rest);
    if (program.empty()) return std::nullopt;
    return std::make_pair(program, 0);
}

std::string ShellPathManager::association_icon_handler(const std::string& path) {
    // HKCR\<ProgID or extension>\shellex\IconHandler (default value): the
    // CLSID of the class's per-instance icon handler (lnkfile -> CLSID_ShellLink,
    // InternetShortcut -> CLSID_InternetShortcut, reg query on winoracle).
    if (m_registry == nullptr) return {};
    const usize slash = path.find_last_of("\\/");
    const usize dot = path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return {};
    const std::wstring ext = to_registry_text(path.substr(dot));
    std::vector<std::wstring> classes;
    if (auto key = m_registry->open_key(capsule::HKEY_CLASSES_ROOT, ext, false); key.is_ok()) {
        if (const auto prog_id = query_string(*m_registry, key.value(), L"");
            prog_id && !prog_id->text.empty()) {
            classes.push_back(prog_id->text);
        }
        m_registry->close_key(key.value());
    }
    classes.push_back(ext);
    for (const auto& cls : classes) {
        auto key = m_registry->open_key(capsule::HKEY_CLASSES_ROOT, cls + L"\\shellex\\IconHandler", false);
        if (key.is_err()) continue;
        const auto value = query_string(*m_registry, key.value(), L"");
        m_registry->close_key(key.value());
        if (value && !value->text.empty()) return from_registry_text(value->text);
    }
    return {};
}

std::optional<std::pair<std::string, i32>>
ShellPathManager::url_scheme_icon_location(const std::string& scheme) {
    // The icon an Internet shortcut shows without its own IconFile/IconIndex
    // (shgfi_link_icon_probe u2_plain.url: the default browser's
    // DefaultIcon, chrome.exe,10): the scheme's UserChoice ProgId
    // (HKCU\...\Shell\Associations\UrlAssociations\<scheme>\UserChoice), else
    // the scheme's own class, else InternetShortcut's DefaultIcon.
    if (m_registry == nullptr || scheme.empty()) return std::nullopt;
    const std::wstring wscheme = to_registry_text(scheme);
    if (auto key = m_registry->open_key(
            capsule::HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\Shell\\Associations\\UrlAssociations\\" + wscheme +
                L"\\UserChoice",
            false);
        key.is_ok()) {
        const auto prog_id = query_string(*m_registry, key.value(), L"ProgId");
        m_registry->close_key(key.value());
        if (prog_id && !prog_id->text.empty()) {
            if (auto location = class_default_icon(prog_id->text, {})) return location;
        }
    }
    if (auto location = class_default_icon(wscheme, {})) return location;
    return class_default_icon(L"InternetShortcut", {});
}

} // namespace vitreo::winapi::shell32
