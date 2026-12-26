// SPDX-License-Identifier: LGPL-2.1-only
/// @file shell_link_format.cpp
/// @brief [MS-SHLLINK] reader and writer (see shell_link_format.hpp).

#include "shell_link_format.hpp"

#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace vitreo::winapi::inline ole32::shell_link {

namespace {

constexpr u32 kS_OK = 0x00000000u;
constexpr u32 kE_FAIL = 0x80004005u;
constexpr u32 kHRESULT_NOT_FOUND = 0x80070490u;  // HRESULT_FROM_WIN32(ERROR_NOT_FOUND)

// [MS-SHLLINK] 2.1 LinkCLSID 00021401-0000-0000-C000-000000000046.
constexpr u8 kLinkClsid[16] = {0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
                               0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
// The IDList root Windows writes: a 0x1F (root folder) item, sort index
// 0x50, CLSID_MyComputer {20D04FE0-3AEA-1069-A2D8-08002B30309D} (measured).
constexpr u8 kMyComputerItem[20] = {0x14, 0x00, 0x1F, 0x50, 0xE0, 0x4F, 0xD0, 0x20, 0xEA, 0x3A,
                                    0x69, 0x10, 0xA2, 0xD8, 0x08, 0x00, 0x2B, 0x30, 0x30, 0x9D};
constexpr u8 kVolumeItemType = 0x2F;          // measured "C:\" item, 25 bytes
constexpr u16 kVolumeItemSize = 25;
constexpr u8 kDirectoryItemType = 0x31;       // measured file-entry types
constexpr u8 kFileItemType = 0x32;
constexpr u32 kBeef0004 = 0xBEEF0004u;        // file-entry extension signature
constexpr u16 kExtensionVersion = 9;          // what Windows 10/11 write
constexpr u16 kExtensionNameOffset = 46;      // long name within a v9 extension
constexpr u16 kExtensionIdentifier = 0x2E;    // measured, every v9 extension

u16 rd16(const u8* p) { return static_cast<u16>(p[0] | (p[1] << 8)); }
u32 rd32(const u8* p) {
    return static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) |
           (static_cast<u32>(p[2]) << 16) | (static_cast<u32>(p[3]) << 24);
}
void put16(std::vector<u8>& b, u16 v) { b.push_back(static_cast<u8>(v)); b.push_back(static_cast<u8>(v >> 8)); }
void put32(std::vector<u8>& b, u32 v) { for (u32 s = 0; s < 32; s += 8) b.push_back(static_cast<u8>(v >> s)); }
void put64(std::vector<u8>& b, u64 v) { put32(b, static_cast<u32>(v)); put32(b, static_cast<u32>(v >> 32)); }

std::string from_utf16(const std::vector<u16>& w) {
    return w.empty() ? std::string() : utf16_to_utf8(w.data(), static_cast<int>(w.size()));
}

std::string from_ansi(const u8* p, usize n) {
    if (n == 0) return {};
    std::vector<u16> w(n * 2 + 2);
    const auto r = codepage::multi_byte_to_wide(codepage::kCpAcp, 0, p, n, w.data(), w.size());
    w.resize(r.count);
    return from_utf16(w);
}

std::vector<u8> to_ansi(const std::string& utf8) {
    const std::vector<u16> w = utf8_to_utf16(utf8);
    if (w.empty()) return {};
    std::vector<u8> out(w.size() * 4 + 4);
    const auto r = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, w.data(), w.size(),
                                                out.data(), out.size(), nullptr, false);
    out.resize(r.count);
    return out;
}

/// Split "C:\a\b" into the drive root "C:\" and its components.
bool split_path(const std::string& path, std::string& root, std::vector<std::string>& parts) {
    if (path.size() < 2 || path[1] != ':' || !std::isalpha(static_cast<unsigned char>(path[0]))) {
        return false;
    }
    if (path.size() > 2 && path[2] != '\\' && path[2] != '/') return false;
    root = path.substr(0, 2) + "\\";
    std::string cur;
    for (usize i = 3; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '\\' || path[i] == '/') {
            if (!cur.empty()) parts.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(path[i]);
        }
    }
    return true;
}

std::vector<u8> file_entry_item(const std::string& name, bool directory, u32 attributes, u64 size) {
    std::vector<u8> item;
    put16(item, 0);  // size, patched below
    item.push_back(directory ? kDirectoryItemType : kFileItemType);
    item.push_back(0);
    put32(item, directory ? 0u : static_cast<u32>(size));
    // DOS modification date/time: Windows writes the target's; Vitreo writes
    // 0, the value Windows itself writes for a target that does not exist
    // (measured). Nothing reads it back through IShellLink.
    put32(item, 0);
    put16(item, static_cast<u16>(attributes));
    // Short (8.3) name: Vitreo's volumes have none, so the long name goes
    // here too, as Windows writes for a name without one (measured).
    std::vector<u8> short_name = to_ansi(name);
    item.insert(item.end(), short_name.begin(), short_name.end());
    item.push_back(0);
    if (item.size() % 2 != 0) item.push_back(0);
    const usize ext_at = item.size();
    const std::vector<u16> wide = utf8_to_utf16(name);
    const u16 ext_size = static_cast<u16>(kExtensionNameOffset + (wide.size() + 1) * 2 + 2);
    put16(item, ext_size);
    put16(item, kExtensionVersion);
    put32(item, kBeef0004);
    put32(item, 0);                     // creation DOS date/time (see above)
    put32(item, 0);                     // last access DOS date/time
    put16(item, kExtensionIdentifier);
    put16(item, 0);
    put64(item, 0);                     // NTFS file reference: none on Vitreo volumes
    put64(item, 0);
    put16(item, 0);                     // no localized name
    put32(item, 0);
    put32(item, 0);
    for (u16 c : wide) put16(item, c);
    put16(item, 0);
    put16(item, static_cast<u16>(ext_at));  // first extension's offset (last 2 bytes)
    item[0] = static_cast<u8>(item.size());
    item[1] = static_cast<u8>(item.size() >> 8);
    return item;
}

/// Name of one file-entry item: the extension's long name when it is a
/// version-9 0xBEEF0004 block, else the item's own (short) name.
std::optional<std::string> file_entry_name(const u8* item, usize size, bool& used_short) {
    used_short = false;
    if (size >= 4) {
        const u16 ext = rd16(item + size - 2);
        if (ext >= 14 && ext + 8u <= size && rd32(item + ext + 4) == kBeef0004) {
            const u16 ext_size = rd16(item + ext);
            const u16 version = rd16(item + ext + 2);
            if (version == kExtensionVersion && ext + ext_size <= size &&
                ext_size > kExtensionNameOffset + 2u) {
                std::vector<u16> w;
                for (usize at = ext + kExtensionNameOffset; at + 1 < ext + ext_size; at += 2) {
                    const u16 c = rd16(item + at);
                    if (c == 0) break;
                    w.push_back(c);
                }
                return from_utf16(w);
            }
        }
    }
    if (size < 15) return std::nullopt;
    used_short = true;
    const u8 type = item[2];
    if ((type & 0x04) != 0) {  // Unicode short name
        std::vector<u16> w;
        for (usize at = 14; at + 1 < size; at += 2) {
            const u16 c = rd16(item + at);
            if (c == 0) break;
            w.push_back(c);
        }
        return from_utf16(w);
    }
    usize n = 0;
    while (14 + n < size && item[14 + n] != 0) ++n;
    return from_ansi(item + 14, n);
}

}  // namespace

std::optional<std::vector<u8>> build_idlist(const std::string& path, const TargetFacts& facts) {
    std::string root;
    std::vector<std::string> parts;
    if (!split_path(path, root, parts)) return std::nullopt;
    std::vector<u8> out(kMyComputerItem, kMyComputerItem + sizeof(kMyComputerItem));
    std::vector<u8> volume(kVolumeItemSize, 0);
    volume[0] = static_cast<u8>(kVolumeItemSize);
    volume[2] = kVolumeItemType;
    volume[3] = static_cast<u8>(std::toupper(static_cast<unsigned char>(root[0])));
    volume[4] = ':';
    volume[5] = '\\';
    out.insert(out.end(), volume.begin(), volume.end());
    for (usize i = 0; i < parts.size(); ++i) {
        const bool last = i + 1 == parts.size();
        const bool directory = !last || facts.directory;
        // Measured: intermediate folders carry FILE_ATTRIBUTE_DIRECTORY; the
        // target its own attributes (0 when it does not exist).
        const u32 attrs = last ? facts.attributes : 0x10u;
        const std::vector<u8> item = file_entry_item(parts[i], directory, attrs, last ? facts.size : 0);
        out.insert(out.end(), item.begin(), item.end());
    }
    out.push_back(0);  // TerminalID
    out.push_back(0);
    return out;
}

std::optional<std::string> idlist_path(const std::vector<u8>& idlist) {
    usize at = 0;
    std::string path;
    bool have_root = false, have_volume = false;
    while (at + 2 <= idlist.size()) {
        const u16 size = rd16(idlist.data() + at);
        if (size == 0) break;
        if (size < 3 || at + size > idlist.size()) return std::nullopt;
        const u8* item = idlist.data() + at;
        const u8 type = item[2];
        if (!have_root) {
            if (size != sizeof(kMyComputerItem) || type != 0x1F ||
                std::memcmp(item + 4, kMyComputerItem + 4, 16) != 0) {
                return std::nullopt;
            }
            have_root = true;
        } else if (!have_volume) {
            if ((type & 0x70) != 0x20 || size < 6) return std::nullopt;
            usize n = 0;
            while (3 + n < size && item[3 + n] != 0) ++n;
            path.assign(reinterpret_cast<const char*>(item + 3), n);
            if (path.size() < 2 || path[1] != ':') return std::nullopt;
            if (path.back() != '\\') path.push_back('\\');
            have_volume = true;
        } else {
            if ((type & 0x70) != 0x30) return std::nullopt;
            bool used_short = false;
            auto name = file_entry_name(item, size, used_short);
            if (!name || name->empty()) return std::nullopt;
            if (path.back() != '\\') path.push_back('\\');
            path += *name;
        }
        at += size;
    }
    if (!have_volume) return std::nullopt;
    return path;
}

std::string relative_path(const std::string& link_path, const std::string& target) {
    std::string link_root, target_root;
    std::vector<std::string> link_parts, target_parts;
    if (!split_path(link_path, link_root, link_parts) || !split_path(target, target_root, target_parts) ||
        std::toupper(static_cast<unsigned char>(link_root[0])) !=
            std::toupper(static_cast<unsigned char>(target_root[0]))) {
        return {};
    }
    if (!link_parts.empty()) link_parts.pop_back();  // the link's folder
    const auto same = [](const std::string& a, const std::string& b) {
        return a.size() == b.size() &&
               std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
                   return std::tolower(static_cast<unsigned char>(x)) ==
                          std::tolower(static_cast<unsigned char>(y));
               });
    };
    usize common = 0;
    while (common < link_parts.size() && common < target_parts.size() &&
           same(link_parts[common], target_parts[common])) {
        ++common;
    }
    // Measured: "..\..\..\..\..\Windows\System32\notepad.exe" from
    // %TEMP% (five folders deep), i.e. ".." per remaining link folder, or
    // ".\" when the target is beside the link.
    std::string out;
    for (usize i = common; i < link_parts.size(); ++i) out += "..\\";
    if (out.empty()) out = ".\\";
    for (usize i = common; i < target_parts.size(); ++i) {
        out += target_parts[i];
        if (i + 1 < target_parts.size()) out += "\\";
    }
    return out;
}

u32 read_link(const Reader& read, LinkData& out, std::string& unresolved) {
    out = LinkData{};
    unresolved.clear();
    u8 header[0x4C];
    const usize got = read(header, sizeof(header));
    // Measured: an empty file or stream loads as an empty link; any other
    // short header, a HeaderSize other than 0x4C or another LinkCLSID fails.
    if (got == 0) return kS_OK;
    if (got < sizeof(header) || rd32(header) != 0x4Cu ||
        std::memcmp(header + 4, kLinkClsid, sizeof(kLinkClsid)) != 0) {
        return kE_FAIL;
    }
    out.flags = rd32(header + 0x14);
    out.facts.attributes = rd32(header + 0x18);
    out.facts.creation_time = rd32(header + 0x1C) | (static_cast<u64>(rd32(header + 0x20)) << 32);
    out.facts.access_time = rd32(header + 0x24) | (static_cast<u64>(rd32(header + 0x28)) << 32);
    out.facts.write_time = rd32(header + 0x2C) | (static_cast<u64>(rd32(header + 0x30)) << 32);
    out.facts.size = rd32(header + 0x34);
    out.facts.directory = (out.facts.attributes & 0x10u) != 0;
    out.icon_index = static_cast<i32>(rd32(header + 0x38));
    out.show_cmd = rd32(header + 0x3C);
    out.hotkey = rd16(header + 0x40);

    std::optional<std::string> linkinfo_path;
    if ((out.flags & kHasLinkTargetIDList) != 0) {
        u8 size_bytes[2];
        if (read(size_bytes, 2) != 2) return kHRESULT_NOT_FOUND;
        std::vector<u8> idlist(rd16(size_bytes));
        if (read(idlist.data(), idlist.size()) != idlist.size()) return kHRESULT_NOT_FOUND;
        if (auto p = idlist_path(idlist)) {
            out.target = *p;
        } else {
            unresolved = "LinkTargetIDList that is not My Computer\\<volume>\\<file entries>";
        }
    }
    if ((out.flags & kHasLinkInfo) != 0) {
        u8 size_bytes[4];
        if (read(size_bytes, 4) != 4) return kE_FAIL;
        const u32 size = rd32(size_bytes);
        if (size < 0x1C) return kE_FAIL;
        std::vector<u8> info(size);
        std::memcpy(info.data(), size_bytes, 4);
        if (read(info.data() + 4, size - 4) != size - 4) return kE_FAIL;
        // [MS-SHLLINK] 2.3: VolumeIDAndLocalBasePath (bit 0) names the
        // target as LocalBasePath + CommonPathSuffix.
        const u32 li_flags = rd32(info.data() + 8);
        const u32 lbp = rd32(info.data() + 16);
        const u32 cps = rd32(info.data() + 24);
        if ((li_flags & 1u) != 0 && lbp < size && cps < size &&
            (out.flags & kForceNoLinkInfo) == 0) {
            usize n = 0;
            while (lbp + n < size && info[lbp + n] != 0) ++n;
            std::string base = from_ansi(info.data() + lbp, n);
            n = 0;
            while (cps + n < size && info[cps + n] != 0) ++n;
            std::string suffix = from_ansi(info.data() + cps, n);
            if (!base.empty() && !suffix.empty() && base.back() != '\\') base.push_back('\\');
            linkinfo_path = base + suffix;
        }
    }
    // [MS-SHLLINK] 2.4 StringData; measured: a CountCharacters running past
    // the end of the data keeps what is there and Load still succeeds.
    std::string* const fields[] = {&out.description, &out.relative_path, &out.working_dir,
                                   &out.arguments, &out.icon_location};
    const u32 bits[] = {kHasName, kHasRelativePath, kHasWorkingDir, kHasArguments, kHasIconLocation};
    const bool unicode = (out.flags & kIsUnicode) != 0;
    bool ended = false;
    for (usize i = 0; i < 5 && !ended; ++i) {
        if ((out.flags & bits[i]) == 0) continue;
        u8 count_bytes[2];
        if (read(count_bytes, 2) != 2) { ended = true; break; }
        const usize count = rd16(count_bytes);
        std::vector<u8> raw(count * (unicode ? 2u : 1u));
        const usize n = read(raw.data(), raw.size());
        if (n != raw.size()) ended = true;
        if (unicode) {
            std::vector<u16> w(n / 2);
            for (usize k = 0; k < w.size(); ++k) w[k] = rd16(raw.data() + 2 * k);
            *fields[i] = from_utf16(w);
        } else {
            *fields[i] = from_ansi(raw.data(), n);
        }
    }
    // [MS-SHLLINK] 2.5 ExtraData, up to the TerminalBlock (BlockSize < 4).
    // Measured: a missing TerminalBlock is not an error.
    while (!ended) {
        u8 size_bytes[4];
        if (read(size_bytes, 4) != 4) break;
        const u32 size = rd32(size_bytes);
        if (size < 4) break;  // TerminalBlock
        std::vector<u8> block(size - 4);
        if (read(block.data(), block.size()) != block.size()) break;
        if (block.size() >= 4 && rd32(block.data()) == kPropertyStoreSignature) {
            out.property_storage.assign(block.begin() + 4, block.end());
        }
    }
    if (out.target.empty() && linkinfo_path && !unresolved.empty()) {
        // An IDList Vitreo cannot read: the LinkInfo names the same target
        // ([MS-SHLLINK] 2.3 "information necessary to resolve the link target").
        out.target = *linkinfo_path;
    }
    return kS_OK;
}

std::vector<u8> write_link(const LinkData& data, const std::string& link_path,
                           std::string& unresolved) {
    unresolved.clear();
    std::optional<std::vector<u8>> idlist;
    if (!data.target.empty()) {
        idlist = build_idlist(data.target, data.facts);
        if (!idlist) unresolved = "LinkTargetIDList for a target that is not a drive path";
    }
    const std::string rel = data.target.empty() || link_path.empty()
        ? std::string() : relative_path(link_path, data.target);
    u32 flags = kIsUnicode;
    if (idlist) flags |= kHasLinkTargetIDList;
    if (!data.description.empty()) flags |= kHasName;
    if (!rel.empty()) flags |= kHasRelativePath;
    if (!data.working_dir.empty()) flags |= kHasWorkingDir;
    if (!data.arguments.empty()) flags |= kHasArguments;
    if (!data.icon_location.empty()) flags |= kHasIconLocation;

    std::vector<u8> out;
    put32(out, 0x4Cu);
    out.insert(out.end(), kLinkClsid, kLinkClsid + sizeof(kLinkClsid));
    put32(out, flags);
    put32(out, data.facts.exists ? data.facts.attributes : 0u);
    put64(out, data.facts.exists ? data.facts.creation_time : 0u);
    put64(out, data.facts.exists ? data.facts.access_time : 0u);
    put64(out, data.facts.exists ? data.facts.write_time : 0u);
    put32(out, data.facts.exists ? static_cast<u32>(data.facts.size) : 0u);
    put32(out, static_cast<u32>(data.icon_index));
    put32(out, data.show_cmd);
    put16(out, data.hotkey);
    put16(out, 0);  // Reserved1
    put32(out, 0);  // Reserved2
    put32(out, 0);  // Reserved3
    if (idlist) {
        put16(out, static_cast<u16>(idlist->size()));
        out.insert(out.end(), idlist->begin(), idlist->end());
    }
    const auto string_data = [&](const std::string& text) {
        const std::vector<u16> w = utf8_to_utf16(text);
        const usize n = std::min<usize>(w.size(), 0xFFFF);
        put16(out, static_cast<u16>(n));
        for (usize i = 0; i < n; ++i) put16(out, w[i]);
    };
    if ((flags & kHasName) != 0) string_data(data.description);
    if ((flags & kHasRelativePath) != 0) string_data(rel);
    if ((flags & kHasWorkingDir) != 0) string_data(data.working_dir);
    if ((flags & kHasArguments) != 0) string_data(data.arguments);
    if ((flags & kHasIconLocation) != 0) string_data(data.icon_location);
    if (!data.property_storage.empty()) {
        put32(out, static_cast<u32>(8 + data.property_storage.size()));
        put32(out, kPropertyStoreSignature);
        out.insert(out.end(), data.property_storage.begin(), data.property_storage.end());
    }
    put32(out, 0);  // TerminalBlock
    return out;
}

}  // namespace vitreo::winapi::ole32::shell_link
