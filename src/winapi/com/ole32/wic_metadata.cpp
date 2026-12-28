// SPDX-License-Identifier: LGPL-2.1-only
#include "wic_metadata.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <mutex>

namespace vitreo::winapi::inline ole32 {

namespace {

constexpr u32 kEInvalidArg = 0x80070057u;
constexpr u32 kWrongState = 0x88982F04u;
constexpr u32 kPropertyNotFound = 0x88982F40u;
constexpr u32 kPropertyNotSupported = 0x88982F41u;
constexpr u32 kInvalidQueryRequest = 0x88982F90u;
constexpr u32 kUnexpectedMetadataType = 0x88982F91u;
constexpr u32 kRequestOnlyValidAtMetadataRoot = 0x88982F92u;
constexpr u32 kInvalidQueryCharacter = 0x88982F93u;

char16_t lower(char16_t c) { return c >= u'A' && c <= u'Z' ? c + 32 : c; }

bool same_name(std::u16string_view a, std::u16string_view b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](char16_t x, char16_t y) { return lower(x) == lower(y); });
}

/// Names of the metadata formats Windows has readers for: one that is absent
/// from the image is "not found", any other name is an invalid request.
bool format_name(std::u16string_view name) {
    static constexpr std::u16string_view known[] = {
        u"app0", u"app1", u"app13", u"com", u"ifd", u"exif", u"gps", u"interop",
        u"thumb", u"xmp", u"xmpstruct", u"xmpbag", u"xmpseq", u"xmpalt", u"iptc",
        u"irb", u"8bimiptc", u"8bimresinfo", u"8bimiptcdigest", u"text", u"gama",
        u"bkgd", u"itxt", u"chrm", u"hist", u"iccp", u"srgb", u"time",
        u"chrominance", u"luminance", u"logscrdesc", u"imgdesc", u"grctlext",
        u"appext", u"commentext", u"unknown", u"dds", u"heif", u"heifprops",
        u"anim", u"anmf"};
    return std::any_of(std::begin(known), std::end(known),
                       [&](std::u16string_view one) { return same_name(one, name); });
}

std::optional<u32> number(std::u16string_view text) {
    std::string narrow;
    for (char16_t c : text) {
        if (c < u'0' || c > u'9') return std::nullopt;
        narrow.push_back(static_cast<char>(c));
    }
    u32 value = 0;
    const auto end = narrow.data() + narrow.size();
    const auto parsed = std::from_chars(narrow.data(), end, value);
    if (narrow.empty() || parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;
    return value;
}

void gap(const char* what) {
    static std::mutex mutex;
    static std::vector<std::string> reported;
    const std::lock_guard lock(mutex);
    if (std::find(reported.begin(), reported.end(), what) != reported.end()) return;
    reported.emplace_back(what);
    std::fprintf(stderr,
                 "[vitreo] UNIMPLEMENTED windowscodecs.dll!"
                 "IWICMetadataQueryReader::GetMetadataByName: %s\n",
                 what);
}

/// The property a path component names inside one block.
MetadataMatch find_item(const MetadataBlock& block, std::u16string_view name, bool more) {
    const MetadataItem* found = nullptr;
    if (name.starts_with(u'{')) {
        const usize equals = name.find(u'=');
        const auto type = name.substr(1, equals == name.npos ? equals : equals - 1);
        const bool text = same_name(type, u"str") || same_name(type, u"wstr");
        static constexpr std::u16string_view integers[] = {
            u"char", u"uchar", u"short", u"ushort", u"long",
            u"ulong", u"int", u"uint", u"longlong", u"ulonglong"};
        const bool integer = std::any_of(std::begin(integers), std::end(integers),
                                         [&](auto one) { return same_name(one, type); });
        if (!text && !integer) return {kWrongState};
        if (!name.ends_with(u'}')) return {kInvalidQueryRequest};
        const auto value = name.substr(equals + 1, name.size() - equals - 2);
        const auto id = integer ? number(value) : std::nullopt;
        for (const auto& item : block.items)
            if (text ? same_name(item.name, value) : id && item.id == *id) found = &item;
    } else {
        for (const auto& item : block.items)
            if (same_name(item.name, name)) found = &item;
        if (!found && !name.empty() && format_name(name)) return {kPropertyNotFound};
    }
    if (!found) return {kEInvalidArg};
    if (more) return {kUnexpectedMetadataType};
    return {0, found};
}

}  // namespace

MetadataMatch find_metadata(const MetadataBlocks& blocks, std::optional<usize> inside,
                            std::u16string_view path) {
    if (!path.starts_with(u'/'))
        return {inside ? kRequestOnlyValidAtMetadataRoot : kPropertyNotSupported};
    path.remove_prefix(1);
    const usize slash = path.find(u'/');
    const bool more = slash != path.npos;
    auto name = path.substr(0, slash);
    const auto rest = more ? path.substr(slash) : std::u16string_view{};
    if (inside) return find_item(blocks[*inside], name, more);

    u32 index = 0;
    if (name.starts_with(u'[')) {
        const usize close = name.find(u']');
        if (close == name.npos) return {kInvalidQueryCharacter};
        const auto digits = name.substr(1, close - 1);
        if (digits == u"*") return {kEInvalidArg};
        const auto value = number(digits);
        if (!value) return {kInvalidQueryCharacter};
        index = *value;
        name.remove_prefix(close + 1);
    }
    if (name.starts_with(u'{')) {
        if (name.find(u'=') == name.npos) return {kWrongState};
        if (same_name(name.substr(0, 6), u"{guid=")) {
            if (name.size() == 43) gap("a block selected by its format GUID");
            return {kEInvalidArg};
        }
        return {kInvalidQueryRequest};
    }
    // "appext[1]" is read, but names nothing in the measured image.
    if (const usize open = name.find(u'['); open != name.npos && name.ends_with(u']') &&
                                            format_name(name.substr(0, open))) {
        gap("an index after a block name");
        return {kPropertyNotFound};
    }
    if (!format_name(name)) return {kInvalidQueryRequest};
    for (usize at = 0; at < blocks.size(); ++at) {
        if (!same_name(blocks[at].name, name) || index--) continue;
        if (!more) return {0, nullptr, at};
        if (same_name(blocks[at].name, u"unknown")) {
            gap("a property of a block without a reader");
            return {kPropertyNotFound};
        }
        return find_metadata(blocks, at, rest);
    }
    return {kPropertyNotFound};
}

std::vector<std::u16string> metadata_names(const MetadataBlocks& blocks,
                                           std::optional<usize> inside) {
    std::vector<std::u16string> names;
    if (inside) {
        for (const auto& item : blocks[*inside].items) names.push_back(u"/" + std::u16string(item.name));
        return names;
    }
    for (usize at = 0; at < blocks.size(); ++at) {
        const auto before = std::count_if(blocks.begin(), blocks.begin() + static_cast<i64>(at),
                                          [&](const auto& b) { return b.name == blocks[at].name; });
        std::u16string name = u"/";
        if (before) {
            name += u'[';
            for (char c : std::to_string(before)) name += static_cast<char16_t>(c);
            name += u']';
        }
        names.push_back(name + std::u16string(blocks[at].name));
    }
    return names;
}

}  // namespace vitreo::winapi::ole32
