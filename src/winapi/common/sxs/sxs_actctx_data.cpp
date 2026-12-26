// SPDX-License-Identifier: LGPL-2.1-only
/// @file sxs_actctx_data.cpp
/// @brief ACTIVATION_CONTEXT_DATA writer (see header for the layout).

#include "winapi/common/sxs/sxs_actctx_data.hpp"

#include "core/pe/os_version.hpp"
#include "vitreo/case_fold.hpp"
#include "winapi/common/sxs/sxs_section.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>
#include <cstring>

namespace vitreo::winapi::sxs {

namespace {

constexpr u32 kActCtxMagic = 0x78746341u;         // 'Actx'
constexpr u32 kGuidSectionMagic = 0x64487347u;    // 'SGHd'
constexpr u32 kHeaderSize = 32;
constexpr u32 kRosterHeaderSize = 20;
constexpr u32 kRosterEntrySize = 24;
constexpr u32 kTocHeaderSize = 16;
constexpr u32 kTocEntrySize = 16;
constexpr u32 kGuidHeaderSize = 40;
constexpr u32 kAssemblyInfoSize = 108;
constexpr u32 kGlobalInfoSize = 56;

// Assembly information flags.
constexpr u32 kInfoRootAssembly = 0x01;
constexpr u32 kInfoPrivateAssembly = 0x10;
// Roster entry flags.
constexpr u32 kRosterInvalid = 0x1, kRosterRoot = 0x2;
// Path types.
constexpr u32 kPathNone = 1, kPathWin32File = 2;

std::u16string utf16(std::string_view utf8) { return utf8_to_utf16_lossy(utf8); }

void put32(std::vector<u8>& b, usize at, u32 v) { std::memcpy(b.data() + at, &v, sizeof(v)); }
void append32(std::vector<u8>& b, u32 v) {
    const usize at = b.size();
    b.resize(at + 4);
    put32(b, at, v);
}
/// Append UTF-16 text; with @p terminate, a NUL after it.
void append_text(std::vector<u8>& b, std::u16string_view text, bool terminate) {
    for (const char16_t unit : text) {
        b.push_back(static_cast<u8>(unit));
        b.push_back(static_cast<u8>(unit >> 8));
    }
    if (terminate) {
        b.push_back(0);
        b.push_back(0);
    }
}
void pad4(std::vector<u8>& b) {
    while (b.size() % 4 != 0) b.push_back(0);
}

std::vector<u8> empty_guid_section() {
    std::vector<u8> b(kGuidHeaderSize, 0);
    put32(b, 0, kGuidSectionMagic);
    put32(b, 4, kGuidHeaderSize);
    put32(b, 8, 1);
    put32(b, 12, 1);
    return b;
}

/// An attribute value as the encoded identity spells it: XML character
/// references for the characters the form cannot hold ("*" measured as
/// "&#x2a;").
std::string encode_value(std::string_view value) {
    std::string out;
    for (const char c : value) {
        switch (c) {
        case '*': out += "&#x2a;"; break;
        case '"': out += "&#x22;"; break;
        case '&': out += "&#x26;"; break;
        case ',': out += "&#x2c;"; break;
        case '=': out += "&#x3d;"; break;
        default: out.push_back(c);
        }
    }
    return out;
}

/// "en-us" as the Language field spells it: "en-US".
std::string culture_name(std::string_view language) {
    std::string out(language);
    const usize dash = out.find('-');
    for (usize i = 0; i < out.size(); ++i) {
        const bool region = dash != std::string::npos && i > dash;
        out[i] = static_cast<char>(region ? std::toupper(static_cast<unsigned char>(out[i]))
                                          : std::tolower(static_cast<unsigned char>(out[i])));
    }
    return out;
}

bool neutral(std::string_view language) {
    return language.empty() || language == "*" || ascii_iequals(language, "neutral") ||
           ascii_iequals(language, "none");
}

std::string directory_of_windows(const std::string& windows_dir) {
    return windows_dir + "\\WinSxS\\manifests\\";
}

}  // namespace

std::string encode_identity(const Identity& id) {
    std::string out = id.name;
    const auto attribute = [&](const char* name, std::string_view value) {
        if (value.empty()) return;
        out += ",";
        out += name;
        out += "=\"";
        out += encode_value(value);
        out += "\"";
    };
    if (!neutral(id.language)) attribute("language", ascii_to_lower(id.language));
    attribute("processorArchitecture", id.architecture);
    attribute("publicKeyToken", id.public_key_token);
    attribute("type", id.type);
    if (id.version) attribute("version", id.version->str());
    return out;
}

ContextData system_default_context(const std::string& architecture) {
    ContextData data;
    ResolvedAssembly root;
    Version version;
    version.parts = {6, 0, static_cast<u16>(pe::kOsBuildNumber), 1};
    root.identity = Identity{"win32", "Microsoft.Windows.SystemCompatible", version, architecture,
                             std::string(kWindowsPublicKeyToken), {}};
    root.manifest_path = "System Default Context";
    root.shared = true;
    root.builtin = true;
    data.assemblies.push_back(std::move(root));
    for (ResolvedAssembly& a : os_assembly("Microsoft.Windows.GdiPlus", 1, 1, architecture)) {
        data.assemblies.push_back(std::move(a));
    }
    for (ResolvedAssembly& a : os_assembly("Microsoft.Windows.Common-Controls", 5, 82, architecture)) {
        data.assemblies.push_back(std::move(a));
    }
    return data;
}

std::vector<u8> build_activation_context_data(const ActCtxDataRequest& request) {
    const ContextData& context = *request.context;
    const u32 assemblies = static_cast<u32>(context.assemblies.size());

    // --- Section 1: assembly information ------------------------------------
    std::vector<u8> global(kGlobalInfoSize, 0);
    {
        const std::u16string directory = utf16(request.application_dir);
        put32(global, 40, kPathWin32File);
        put32(global, 44, static_cast<u32>(directory.size() * 2));
        put32(global, 48, kGlobalInfoSize);
        put32(global, 52, request.manifest_resource_id);
        append_text(global, directory, true);
        put32(global, 0, static_cast<u32>(global.size()));
    }
    std::vector<StringElement> info_elements;
    for (u32 index = 0; index < assemblies; ++index) {
        const ResolvedAssembly& a = context.assemblies[index];
        const bool root = index == 0;
        StringElement e;
        e.roster = index + 1;
        // An application's root manifest is not named; every other assembly
        // (and the system default context's root) is keyed by its name.
        e.keyed = a.identity.has_value() && !(root && !request.system_default);
        if (e.keyed) e.key = utf16(a.identity->name);

        const std::u16string identity = a.identity ? utf16(encode_identity(*a.identity)) : std::u16string{};
        const bool in_store = a.identity && a.identity->version && !a.identity->architecture.empty() &&
                              !a.identity->type.empty();
        std::string manifest_path = a.manifest_path;
        if (manifest_path.empty() && a.builtin && in_store) {
            // An operating-system assembly's manifest lives in the store's
            // manifests directory; Vitreo provides its files as built-in
            // modules and keeps no manifest file there.
            manifest_path = directory_of_windows(request.windows_dir) + store_key(*a.identity) + ".manifest";
        }
        const std::u16string path = utf16(manifest_path);
        // Every assembly but an application's own root names its store
        // directory (the system default context's root does too).
        const std::u16string directory = in_store && (!root || request.system_default)
                                             ? utf16(store_key(*a.identity))
                                             : std::u16string{};
        const std::u16string language =
            a.identity && !neutral(a.identity->language) ? utf16(culture_name(a.identity->language))
                                                         : std::u16string{};

        std::vector<u8>& d = e.data;
        d.assign(kAssemblyInfoSize, 0);
        u32 flags = root ? kInfoRootAssembly : 0u;
        if (!a.shared && !request.system_default) flags |= kInfoPrivateAssembly;
        put32(d, 0, kAssemblyInfoSize);
        put32(d, 4, flags);
        put32(d, 8, static_cast<u32>(identity.size() * 2));
        put32(d, 12, static_cast<u32>(d.size()));   // EncodedAssemblyIdentityOffset
        e.section_relative.push_back(12);
        append_text(d, identity, false);
        put32(d, 16, kPathWin32File);
        put32(d, 20, static_cast<u32>(path.size() * 2));
        put32(d, 24, static_cast<u32>(d.size()));   // ManifestPathOffset
        e.section_relative.push_back(24);
        append_text(d, path, true);
        put32(d, 28, static_cast<u32>(a.manifest_last_write));
        put32(d, 32, static_cast<u32>(a.manifest_last_write >> 32));
        put32(d, 36, kPathNone);                    // PolicyPathType
        put32(d, 64, 1);                            // ManifestVersionMajor
        if (!directory.empty()) {
            put32(d, 80, static_cast<u32>(directory.size() * 2));
            put32(d, 84, static_cast<u32>(d.size()));
            e.section_relative.push_back(84);
            append_text(d, directory, true);
        }
        if (!language.empty()) {
            put32(d, 92, static_cast<u32>(language.size() * 2));
            put32(d, 96, static_cast<u32>(d.size()));
            e.section_relative.push_back(96);
            append_text(d, language, true);
        }
        info_elements.push_back(std::move(e));
    }
    const BuiltStringSection info = build_string_section(std::move(info_elements), global);

    // --- Section 2: DLL redirection -----------------------------------------
    std::vector<StringElement> dll_elements;
    for (u32 index = 0; index < assemblies; ++index) {
        for (const std::string& file : context.assemblies[index].files) {
            StringElement e;
            e.key = utf16(file);
            e.roster = index + 1;
            e.data.assign(20, 0);
            put32(e.data, 0, 20);
            put32(e.data, 4, 2);   // the path omits the assembly root
            dll_elements.push_back(std::move(e));
        }
    }

    // --- Section 3: window class redirection --------------------------------
    std::vector<StringElement> class_elements;
    for (u32 index = 0; index < assemblies; ++index) {
        const ResolvedAssembly& a = context.assemblies[index];
        if (a.window_classes.empty() || !a.identity || !a.identity->version) continue;
        const std::u16string file = utf16(a.window_class_file);
        for (const std::string& name : a.window_classes) {
            StringElement e;
            e.key = utf16(name);
            e.roster = index + 1;
            const std::u16string versioned = utf16(a.identity->version->str() + "!" + name);
            std::vector<u8>& d = e.data;
            d.assign(24, 0);
            put32(d, 0, 24);
            put32(d, 8, static_cast<u32>(versioned.size() * 2));
            put32(d, 12, 24);                               // from the data's start
            append_text(d, versioned, true);
            put32(d, 16, static_cast<u32>(file.size() * 2));
            put32(d, 20, static_cast<u32>(d.size()));       // from the section's start
            e.section_relative.push_back(20);
            append_text(d, file, true);
            class_elements.push_back(std::move(e));
        }
    }

    struct Section { u32 id; u32 format; std::vector<u8> bytes; };
    std::vector<Section> sections;
    sections.push_back({1, 1, info.bytes});
    if (!dll_elements.empty()) sections.push_back({2, 1, build_string_section(std::move(dll_elements), {}).bytes});
    if (!class_elements.empty()) {
        sections.push_back({3, 1, build_string_section(std::move(class_elements), {}).bytes});
    }
    for (const u32 id : {4u, 5u, 6u, 9u}) sections.push_back({id, 2, empty_guid_section()});
    sections.push_back({11, 1, std::vector<u8>(8, 0)});

    // --- Header, roster, table of contents ----------------------------------
    const u32 roster_entries = assemblies + 1;
    const u32 roster_first = kHeaderSize + kRosterHeaderSize;
    const u32 toc_offset = roster_first + roster_entries * kRosterEntrySize;
    const u32 toc_first = toc_offset + kTocHeaderSize;
    u32 next = toc_first + static_cast<u32>(sections.size()) * kTocEntrySize;
    std::vector<u32> offsets;
    for (const Section& section : sections) {
        offsets.push_back(next);
        next += static_cast<u32>(section.bytes.size());
    }
    std::vector<u8> out(next, 0);
    put32(out, 0, kActCtxMagic);
    put32(out, 4, kHeaderSize);
    put32(out, 8, 1);
    put32(out, 12, next);
    put32(out, 16, toc_offset);
    put32(out, 24, kHeaderSize);

    const u32 info_base = offsets[0];
    put32(out, kHeaderSize + 0, kRosterHeaderSize);
    put32(out, kHeaderSize + 4, 1);
    put32(out, kHeaderSize + 8, roster_entries);
    put32(out, kHeaderSize + 12, roster_first);
    put32(out, kHeaderSize + 16, info_base);
    put32(out, roster_first, kRosterInvalid);
    for (u32 index = 0; index < assemblies; ++index) {
        const usize at = roster_first + (index + 1) * kRosterEntrySize;
        const BuiltStringSection::Placed& placed = info.placed[index];
        u32 key = 0;
        if (placed.key_length != 0) {
            for (const char16_t unit : utf16(context.assemblies[index].identity->name)) {
                key = key * 65599u + rtl_upcase(unit);
            }
        }
        put32(out, at + 0, index == 0 ? kRosterRoot : 0u);
        put32(out, at + 4, key);
        put32(out, at + 8, placed.key_length != 0 ? info_base + placed.key_offset : 0u);
        put32(out, at + 12, placed.key_length);
        put32(out, at + 16, info_base + placed.data_offset);
        put32(out, at + 20, placed.data_length);
    }

    put32(out, toc_offset + 0, kTocHeaderSize);
    put32(out, toc_offset + 4, static_cast<u32>(sections.size()));
    put32(out, toc_offset + 8, toc_first);
    put32(out, toc_offset + 12, 2);
    for (usize i = 0; i < sections.size(); ++i) {
        const usize at = toc_first + i * kTocEntrySize;
        put32(out, at + 0, sections[i].id);
        put32(out, at + 4, offsets[i]);
        put32(out, at + 8, static_cast<u32>(sections[i].bytes.size()));
        put32(out, at + 12, sections[i].format);
        std::memcpy(out.data() + offsets[i], sections[i].bytes.data(), sections[i].bytes.size());
    }
    return out;
}

}  // namespace vitreo::winapi::sxs
