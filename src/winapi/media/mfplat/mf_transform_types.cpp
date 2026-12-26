// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_transform_types.hpp"

#include "winapi/common/guid_text.hpp"

#include <cstdio>
#include <cstring>

namespace vitreo::winapi::inline mfplat {

namespace {
constexpr u32 E_POINTER_HR = 0x80004003u;

void put_guid(u8* at, const MfGuid& g) {
    std::memcpy(at, &g.data1, 4);
    std::memcpy(at + 4, &g.data2, 2);
    std::memcpy(at + 6, &g.data3, 2);
    std::memcpy(at + 8, g.data4.data(), 8);
}
MfGuid get_guid(const u8* at) {
    MfGuid g;
    std::memcpy(&g.data1, at, 4);
    std::memcpy(&g.data2, at + 4, 2);
    std::memcpy(&g.data3, at + 6, 2);
    std::memcpy(g.data4.data(), at + 8, 8);
    return g;
}

std::wstring guid_text(const MfGuid& g, bool upper) {
    const auto form = upper ? GuidTextForm::PlainUpper : GuidTextForm::PlainLower;
    const std::string text = format_guid_text(g, form);
    return std::wstring(text.begin(), text.end());
}

template <class Char>
std::optional<MfGuid> parse(std::basic_string_view<Char> s) {
    const auto bytes = parse_guid_braced_or_plain(s);
    if (!bytes) return std::nullopt;
    return get_guid(bytes->data());
}
} // namespace

bool mft_type_matches(const std::vector<MftTypeInfo>& registered, const MftTypeInfo* query) {
    if (query == nullptr || registered.empty()) return true;
    for (const auto& t : registered) {
        if (t == *query) return true;
    }
    return false;
}

std::vector<u8> mft_types_to_blob(const std::vector<MftTypeInfo>& types) {
    std::vector<u8> b(types.size() * kMftTypeInfoBytes);
    for (usize i = 0; i < types.size(); ++i) {
        put_guid(b.data() + i * kMftTypeInfoBytes, types[i].major);
        put_guid(b.data() + i * kMftTypeInfoBytes + 16, types[i].subtype);
    }
    return b;
}

std::optional<std::vector<MftTypeInfo>> mft_types_from_blob(std::span<const u8> bytes) {
    if (bytes.size() % kMftTypeInfoBytes != 0) return std::nullopt;
    std::vector<MftTypeInfo> out(bytes.size() / kMftTypeInfoBytes);
    for (usize i = 0; i < out.size(); ++i) {
        out[i].major = get_guid(bytes.data() + i * kMftTypeInfoBytes);
        out[i].subtype = get_guid(bytes.data() + i * kMftTypeInfoBytes + 16);
    }
    return out;
}

MftTypesRead mft_read_guest_types(Marshaler& m, GuestAddr arr, u32 count) {
    MftTypesRead r;
    if (arr == 0 || count == 0) return r;
    std::vector<u8> b(static_cast<usize>(count) * kMftTypeInfoBytes);
    if (m.memory().read_bytes(arr, b.data(), b.size()).is_err()) {
        (void)m.raise_access_violation(false, arr);
        r.hr = E_POINTER_HR;
        return r;
    }
    r.types = *mft_types_from_blob(b);
    return r;
}

bool mft_write_guest_types(Marshaler& m, GuestAddr at, const std::vector<MftTypeInfo>& types) {
    const auto b = mft_types_to_blob(types);
    return b.empty() || m.memory().write_bytes(at, b.data(), b.size()).is_ok();
}

std::wstring mft_clsid_key_text(const MfGuid& g) { return guid_text(g, false); }

std::wstring mft_guid_braced_text(const MfGuid& g) { return L"{" + guid_text(g, true) + L"}"; }

std::optional<MfGuid> mft_parse_guid_text(std::wstring_view text) { return parse<wchar_t>(text); }
std::optional<MfGuid> mft_parse_guid_text(std::u16string_view text) { return parse<char16_t>(text); }

} // namespace vitreo::winapi::mfplat
