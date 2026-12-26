// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_registry_access.hpp"

#include "capsule/registry/registry.hpp"

#include <cstring>

namespace vitreo::winapi::inline mfplat {

using capsule::RegType;
using capsule::RegValue;
using capsule::RegView;

namespace {

RegView view_of(bool wow32) { return wow32 ? RegView::Wow32 : RegView::Native64; }

capsule::RegHandle root_of(MfHive hive) {
    return hive == MfHive::CurrentUser ? capsule::HKEY_CURRENT_USER : capsule::HKEY_LOCAL_MACHINE;
}
RegView hive_view(MfHive hive, bool wow32) { return hive == MfHive::CurrentUser ? RegView::Native64 : view_of(wow32); }

std::vector<u8> utf16_of(const std::wstring& w) {
    std::vector<u8> b;
    for (wchar_t wc : w) {
        u32 c = static_cast<u32>(wc);
        if (c >= 0x10000) {
            c -= 0x10000;
            const u16 hi = static_cast<u16>(0xD800 + (c >> 10)), lo = static_cast<u16>(0xDC00 + (c & 0x3FF));
            b.push_back(static_cast<u8>(hi)); b.push_back(static_cast<u8>(hi >> 8));
            b.push_back(static_cast<u8>(lo)); b.push_back(static_cast<u8>(lo >> 8));
        } else {
            b.push_back(static_cast<u8>(c)); b.push_back(static_cast<u8>(c >> 8));
        }
    }
    b.push_back(0); b.push_back(0);
    return b;
}

std::wstring wide_of(const std::vector<u8>& data) {
    std::wstring w;
    for (usize i = 0; i + 1 < data.size(); i += 2) {
        u32 c = static_cast<u32>(data[i] | (data[i + 1] << 8));
        if (c == 0) break;
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < data.size()) {
            const u32 lo = static_cast<u32>(data[i + 2] | (data[i + 3] << 8));
            if (lo >= 0xDC00 && lo < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
        w.push_back(static_cast<wchar_t>(c));
    }
    return w;
}

MfRegistry::Value to_value(const RegValue& v) {
    MfRegistry::Value out;
    switch (v.type) {
        case RegType::None: out.reg_type = kRegNone; break;
        case RegType::Sz:
        case RegType::ExpandSz:
            out.reg_type = v.type == RegType::Sz ? kRegSz : kRegExpandSz;
            out.data = utf16_of(std::get<std::wstring>(v.data));
            break;
        case RegType::Binary:
            out.reg_type = kRegBinary;
            out.data = std::get<std::vector<u8>>(v.data);
            break;
        case RegType::Dword: {
            out.reg_type = kRegDword;
            const u32 d = std::get<u32>(v.data);
            out.data.resize(4);
            std::memcpy(out.data.data(), &d, 4);
            break;
        }
        case RegType::Qword: {
            out.reg_type = 11;
            const u64 q = std::get<u64>(v.data);
            out.data.resize(8);
            std::memcpy(out.data.data(), &q, 8);
            break;
        }
        case RegType::MultiSz: {
            out.reg_type = 7;
            for (const auto& s : std::get<std::vector<std::wstring>>(v.data)) {
                auto b = utf16_of(s);
                out.data.insert(out.data.end(), b.begin(), b.end());
            }
            out.data.push_back(0); out.data.push_back(0);
            break;
        }
        case RegType::Raw:
            out.reg_type = v.raw_type;
            out.data = std::get<std::vector<u8>>(v.data);
            break;
    }
    return out;
}

RegValue from_value(const MfRegistry::Value& v) {
    RegValue r;
    if ((v.reg_type == kRegSz || v.reg_type == kRegExpandSz) && v.data.size() >= 2 && v.data.size() % 2 == 0 &&
        v.data[v.data.size() - 1] == 0 && v.data[v.data.size() - 2] == 0) {
        r.type = v.reg_type == kRegSz ? RegType::Sz : RegType::ExpandSz;
        r.data = wide_of(v.data);
    } else if (v.reg_type == kRegBinary) {
        r.type = RegType::Binary;
        r.data = v.data;
    } else if (v.reg_type == kRegDword && v.data.size() == 4) {
        u32 d = 0;
        std::memcpy(&d, v.data.data(), 4);
        r.type = RegType::Dword;
        r.data = d;
    } else if (v.reg_type == kRegNone && v.data.empty()) {
        r.type = RegType::None;
    } else {
        r.type = RegType::Raw;
        r.raw_type = v.reg_type;
        r.data = v.data;
    }
    return r;
}

} // namespace

std::vector<u8> mf_reg_sz(std::u16string_view s) {
    std::vector<u8> b;
    b.reserve((s.size() + 1) * 2);
    for (char16_t c : s) { b.push_back(static_cast<u8>(c)); b.push_back(static_cast<u8>(c >> 8)); }
    b.push_back(0); b.push_back(0);
    return b;
}

std::u16string mf_reg_sz_text(const std::vector<u8>& data) {
    std::u16string s;
    for (usize i = 0; i + 1 < data.size(); i += 2) {
        const char16_t c = static_cast<char16_t>(data[i] | (data[i + 1] << 8));
        if (c == 0) break;
        s.push_back(c);
    }
    return s;
}

std::vector<std::wstring> CapsuleMfRegistry::subkeys(std::wstring_view path, bool wow32) {
    return hive_subkeys(MfHive::LocalMachine, path, wow32);
}

std::vector<std::wstring> CapsuleMfRegistry::value_names(std::wstring_view path, bool wow32) {
    return hive_value_names(MfHive::LocalMachine, path, wow32);
}

std::vector<std::wstring> CapsuleMfRegistry::hive_subkeys(MfHive hive, std::wstring_view path, bool wow32) {
    auto h = m_reg.open_key(root_of(hive), path, false, hive_view(hive, wow32));
    if (h.is_err()) return {};
    auto r = m_reg.enum_keys(h.value());
    m_reg.close_key(h.value());
    return r.is_ok() ? r.value() : std::vector<std::wstring>{};
}

std::vector<std::wstring> CapsuleMfRegistry::hive_value_names(MfHive hive, std::wstring_view path, bool wow32) {
    auto h = m_reg.open_key(root_of(hive), path, false, hive_view(hive, wow32));
    if (h.is_err()) return {};
    auto r = m_reg.enum_values(h.value());
    m_reg.close_key(h.value());
    return r.is_ok() ? r.value() : std::vector<std::wstring>{};
}

bool CapsuleMfRegistry::key_exists(std::wstring_view path, bool wow32) {
    auto h = m_reg.open_key(capsule::HKEY_LOCAL_MACHINE, path, false, view_of(wow32));
    if (h.is_err()) return false;
    m_reg.close_key(h.value());
    return true;
}

std::optional<MfRegistry::Value> CapsuleMfRegistry::query(std::wstring_view path, std::wstring_view name,
                                                          bool wow32) {
    auto h = m_reg.open_key(capsule::HKEY_LOCAL_MACHINE, path, false, view_of(wow32));
    if (h.is_err()) return std::nullopt;
    auto v = m_reg.query_value(h.value(), name);
    m_reg.close_key(h.value());
    if (v.is_err()) return std::nullopt;
    return to_value(v.value());
}

u32 CapsuleMfRegistry::set(std::wstring_view path, std::wstring_view name, const Value& v, bool wow32) {
    auto h = m_reg.open_key(capsule::HKEY_LOCAL_MACHINE, path, true, view_of(wow32));
    if (h.is_err()) return kErrorFileNotFound;
    auto r = m_reg.set_value(h.value(), name, from_value(v));
    m_reg.close_key(h.value());
    return r.is_ok() ? kErrorSuccess : 5u;  // ERROR_ACCESS_DENIED
}

u32 CapsuleMfRegistry::delete_value(std::wstring_view path, std::wstring_view name, bool wow32) {
    auto h = m_reg.open_key(capsule::HKEY_LOCAL_MACHINE, path, false, view_of(wow32));
    if (h.is_err()) return kErrorFileNotFound;
    auto r = m_reg.delete_value(h.value(), name);
    m_reg.close_key(h.value());
    return r.is_ok() ? kErrorSuccess : kErrorFileNotFound;
}

u32 CapsuleMfRegistry::create_key(std::wstring_view path, bool wow32) {
    auto h = m_reg.open_key(capsule::HKEY_LOCAL_MACHINE, path, true, view_of(wow32));
    if (h.is_err()) return kErrorFileNotFound;
    m_reg.close_key(h.value());
    return kErrorSuccess;
}

u32 CapsuleMfRegistry::delete_tree(std::wstring_view path, bool wow32) {
    if (!key_exists(path, wow32)) return kErrorFileNotFound;
    for (const auto& child : subkeys(path, wow32)) {
        std::wstring sub(path);
        sub += L"\\";
        sub += child;
        (void)delete_tree(sub, wow32);
    }
    const usize cut = path.rfind(L'\\');
    const std::wstring parent(cut == std::wstring_view::npos ? std::wstring_view{} : path.substr(0, cut));
    const std::wstring leaf(cut == std::wstring_view::npos ? path : path.substr(cut + 1));
    auto h = m_reg.open_key(capsule::HKEY_LOCAL_MACHINE, parent, false, view_of(wow32));
    if (h.is_err()) return kErrorFileNotFound;
    auto r = m_reg.delete_key(h.value(), leaf, view_of(wow32));
    m_reg.close_key(h.value());
    return r.is_ok() ? kErrorSuccess : kErrorFileNotFound;
}

} // namespace vitreo::winapi::mfplat
