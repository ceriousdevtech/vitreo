// SPDX-License-Identifier: LGPL-2.1-only
/// @file sxs_section.cpp
/// @brief Activation-context DLL redirection section (see header).

#include "winapi/common/sxs/sxs_section.hpp"

#include "vitreo/case_fold.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>

namespace vitreo::winapi::sxs {

namespace {

std::u16string utf16(std::string_view utf8) {
    return utf8_to_utf16_lossy(utf8);
}

void put32(std::vector<u8>& b, usize at, u32 v) {
    b[at] = static_cast<u8>(v);
    b[at + 1] = static_cast<u8>(v >> 8);
    b[at + 2] = static_cast<u8>(v >> 16);
    b[at + 3] = static_cast<u8>(v >> 24);
}

constexpr u32 kStringSectionMagic = 0x64487353u;  // 'SsHd'
constexpr u32 kStringHeaderSize = 44;
constexpr u32 kElementSize = 24;
constexpr u32 kDataSize = 0x14;
constexpr u32 kPathOmitsAssemblyRoot = 2;

void pad4(std::vector<u8>& b) {
    while (b.size() % 4 != 0) b.push_back(0);
}

u32 bucket_count_for(usize elements) {
    return elements < 15 ? 3u : elements < 100 ? 11u : 101u;
}

}  // namespace

u32 pseudo_key(std::string_view name) {
    u32 h = 0;
    for (const char16_t unit : utf16(name)) h = h * 65599u + rtl_upcase(unit);
    return h;
}

BuiltStringSection build_string_section(std::vector<StringElement> elements, const std::vector<u8>& user_data) {
    BuiltStringSection out;
    std::vector<u8>& b = out.bytes;
    const u32 count = static_cast<u32>(elements.size());
    const bool hashed = count >= 3;
    b.assign(kStringHeaderSize, 0);
    b.insert(b.end(), user_data.begin(), user_data.end());
    pad4(b);
    const u32 list_offset = static_cast<u32>(b.size());
    b.resize(b.size() + count * kElementSize, 0);

    std::vector<u32> keys(count);
    out.placed.resize(count);
    for (u32 i = 0; i < count; ++i) {
        StringElement& e = elements[i];
        u32 key_offset = 0, key_length = 0;
        if (e.keyed) {
            key_offset = static_cast<u32>(b.size());
            key_length = static_cast<u32>(e.key.size() * 2);
            for (const char16_t unit : e.key) {
                b.push_back(static_cast<u8>(unit));
                b.push_back(static_cast<u8>(unit >> 8));
            }
            b.push_back(0);
            b.push_back(0);
            pad4(b);
            u32 hash = 0;
            for (const char16_t unit : e.key) hash = hash * 65599u + rtl_upcase(unit);
            keys[i] = hash;
        }
        const u32 data_offset = static_cast<u32>(b.size());
        for (const u32 at : e.section_relative) {
            u32 value = 0;
            value = static_cast<u32>(e.data[at]) | (static_cast<u32>(e.data[at + 1]) << 8) |
                    (static_cast<u32>(e.data[at + 2]) << 16) | (static_cast<u32>(e.data[at + 3]) << 24);
            value += data_offset;
            put32(e.data, at, value);
        }
        b.insert(b.end(), e.data.begin(), e.data.end());
        pad4(b);
        out.placed[i] = {key_offset, key_length, data_offset, static_cast<u32>(e.data.size())};
    }

    // The element list: sorted by pseudo-key while there is no hash table,
    // insertion order once there is.
    std::vector<u32> order(count);
    for (u32 i = 0; i < count; ++i) order[i] = i;
    if (!hashed) {
        std::stable_sort(order.begin(), order.end(), [&](u32 a, u32 c) { return keys[a] < keys[c]; });
    }
    std::vector<u32> slot_of(count);
    for (u32 slot = 0; slot < count; ++slot) {
        const u32 i = order[slot];
        slot_of[i] = slot;
        const usize at = list_offset + slot * kElementSize;
        put32(b, at + 0, keys[i]);
        put32(b, at + 4, out.placed[i].key_offset);
        put32(b, at + 8, out.placed[i].key_length);
        put32(b, at + 12, out.placed[i].data_offset);
        put32(b, at + 16, out.placed[i].data_length);
        put32(b, at + 20, elements[i].roster);
    }

    u32 search_offset = 0;
    if (hashed) {
        const u32 buckets = bucket_count_for(count);
        search_offset = static_cast<u32>(b.size());
        const u32 bucket_table = search_offset + 8;
        const u32 chains = bucket_table + buckets * 8;
        b.resize(chains + count * 4, 0);
        put32(b, search_offset, buckets);
        put32(b, search_offset + 4, bucket_table);
        u32 next = chains;
        for (u32 bucket = 0; bucket < buckets; ++bucket) {
            u32 in_chain = 0;
            for (u32 i = 0; i < count; ++i) {
                if (keys[i] % buckets != bucket) continue;
                put32(b, next + in_chain * 4, list_offset + slot_of[i] * kElementSize);
                ++in_chain;
            }
            if (in_chain != 0) {
                put32(b, bucket_table + bucket * 8, in_chain);
                put32(b, bucket_table + bucket * 8 + 4, next);
                next += in_chain * 4;
            }
        }
    }

    put32(b, 0, kStringSectionMagic);
    put32(b, 4, kStringHeaderSize);
    put32(b, 8, 1);                      // FormatVersion
    put32(b, 12, 1);                     // DataFormatVersion
    put32(b, 16, hashed ? 1u : 3u);      // case-insensitive (| sorted by pseudo-key)
    put32(b, 20, count);
    put32(b, 24, list_offset);
    put32(b, 28, 1);                     // HashAlgorithm: X65599
    put32(b, 32, search_offset);
    put32(b, 36, user_data.empty() ? 0u : kStringHeaderSize);
    put32(b, 40, static_cast<u32>(user_data.size()));
    return out;
}


DllRedirectionSection build_dll_redirection_section(const ContextData& context) {
    // Keys and data follow the roster (assembly, then file) order
    // (actctx_os_assemblies.*.expected).
    std::vector<StringElement> elements;
    std::vector<std::string> names;
    for (usize index = 0; index < context.assemblies.size(); ++index) {
        for (const std::string& file : context.assemblies[index].files) {
            StringElement e;
            e.key = utf16(file);
            e.roster = static_cast<u32>(index + 1);
            e.data.assign(kDataSize, 0);
            put32(e.data, 0, kDataSize);
            put32(e.data, 4, kPathOmitsAssemblyRoot);
            elements.push_back(std::move(e));
            names.push_back(file);
        }
    }
    std::vector<u32> rosters;
    for (const StringElement& e : elements) rosters.push_back(e.roster);
    BuiltStringSection built = build_string_section(std::move(elements), {});
    DllRedirectionSection section;
    section.bytes = std::move(built.bytes);
    for (usize i = 0; i < names.size(); ++i) {
        section.entries[ascii_to_lower(names[i])] = {built.placed[i].data_offset, kDataSize, rosters[i]};
    }
    return section;
}

}  // namespace vitreo::winapi::sxs
