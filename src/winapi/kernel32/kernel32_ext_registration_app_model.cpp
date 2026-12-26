// SPDX-License-Identifier: LGPL-2.1-only

/// @file kernel32_ext_registration_app_model.cpp
/// @brief App-model (package identity) queries of an unpackaged process,
///        AppPolicyGetWindowingModel, NeedCurrentDirectoryForExePathW and the
///        Toolhelp heap list.
///
/// A guest is never a packaged (MSIX) app and the capsule has no package
/// repository. Every answer below is measured on Windows 11 for an
/// unpackaged desktop process (tools/oracle_probe/wine_staples_payload_probe.c,
/// tests/oracle_data/wine_staples_payload_probe{32,64}.expected; x86 and x64
/// identical but for pointer-sized layouts).

#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_registration_parts.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/object/handle.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

namespace {

constexpr u32 APPMODEL_ERROR_NO_PACKAGE = 15700;
constexpr u32 APPMODEL_ERROR_NO_APPLICATION = 15703;
constexpr u32 ERROR_NOT_FOUND = 1168;
constexpr u32 PACKAGE_INFORMATION_BASIC = 0x00000000;

std::optional<std::u16string> read_u16z(Marshaler& m, GuestAddr at) {
    if (at == 0) return std::nullopt;
    std::u16string s;
    for (usize i = 0; i < 32768; ++i) {
        auto c = m.memory().read_u16(at + 2 * i);
        if (c.is_err()) return std::nullopt;
        if (c.value() == 0) return s;
        s.push_back(static_cast<char16_t>(c.value()));
    }
    return std::nullopt;
}

bool write_u16z(Marshaler& m, GuestAddr at, const std::u16string& s) {
    for (usize i = 0; i <= s.size(); ++i) {
        if (m.memory().write_u16(at + 2 * i, i < s.size() ? s[i] : 0).is_err()) return false;
    }
    return true;
}

/// A package full name, "Name_Version_Architecture_ResourceId_PublisherId"
/// (Learn, "Package identity overview": Name 3-50 characters of A-Z a-z 0-9
/// . -; Version four 16-bit decimal parts; Architecture x86, x64, arm,
/// arm64, x86a64 or neutral; ResourceId up to 30 characters, may be empty;
/// PublisherId 13 characters of Crockford base32, lower case). The probe's
/// one-character name "A" is rejected (ERROR_INVALID_PARAMETER).
struct PackageFullName {
    std::u16string name, resource_id, publisher_id;
    u64 version = 0;
    u32 architecture = 0;  // PROCESSOR_ARCHITECTURE_*
};

std::optional<PackageFullName> parse_full_name(const std::u16string& s) {
    std::vector<std::u16string> parts;
    std::u16string cur;
    for (char16_t c : s) {
        if (c == u'_') {
            parts.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    parts.push_back(cur);
    if (parts.size() != 5) return std::nullopt;
    auto name_char = [](char16_t c) {
        return (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z') || (c >= u'0' && c <= u'9') || c == u'.' ||
               c == u'-';
    };
    PackageFullName out;
    out.name = parts[0];
    if (out.name.size() < 3 || out.name.size() > 50) return std::nullopt;
    for (char16_t c : out.name) {
        if (!name_char(c)) return std::nullopt;
    }
    // Version: a.b.c.d, each 0..65535.
    u64 version = 0;
    int fields = 0;
    u32 value = 0;
    bool digits = false;
    for (usize i = 0; i <= parts[1].size(); ++i) {
        const char16_t c = i < parts[1].size() ? parts[1][i] : u'.';
        if (c == u'.') {
            if (!digits || value > 0xFFFF || ++fields > 4) return std::nullopt;
            version = (version << 16) | value;
            value = 0;
            digits = false;
        } else if (c >= u'0' && c <= u'9') {
            value = value * 10 + static_cast<u32>(c - u'0');
            if (value > 0xFFFF) return std::nullopt;
            digits = true;
        } else {
            return std::nullopt;
        }
    }
    if (fields != 4) return std::nullopt;
    out.version = version;
    // winnt.h PROCESSOR_ARCHITECTURE_*; appmodel "neutral" is
    // PROCESSOR_ARCHITECTURE_NEUTRAL (11).
    static const struct { const char16_t* text; u32 value; } kArch[] = {
        {u"x86", 0}, {u"arm", 5}, {u"x64", 9}, {u"neutral", 11}, {u"arm64", 12}, {u"x86a64", 14}};
    bool arch_ok = false;
    for (const auto& a : kArch) {
        if (parts[2] == a.text) {
            out.architecture = a.value;
            arch_ok = true;
        }
    }
    if (!arch_ok) return std::nullopt;
    out.resource_id = parts[3];
    if (out.resource_id.size() > 30) return std::nullopt;
    for (char16_t c : out.resource_id) {
        if (!name_char(c)) return std::nullopt;
    }
    out.publisher_id = parts[4];
    if (out.publisher_id.size() != 13) return std::nullopt;
    for (char16_t c : out.publisher_id) {
        const bool base32 = (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'z' && c != u'i' && c != u'l' &&
                                                         c != u'o' && c != u'u');
        if (!base32) return std::nullopt;
    }
    return out;
}

// LONG GetCurrentPackageFamilyName(UINT32* packageFamilyNameLength, PWSTR)
// LONG GetCurrentApplicationUserModelId(UINT32* length, PWSTR)
// An unpackaged process: APPMODEL_ERROR_NO_PACKAGE /
// APPMODEL_ERROR_NO_APPLICATION, nothing written; a NULL length is
// ERROR_INVALID_PARAMETER. The last error is never set.
void current_identity(Marshaler& m, u32 no_identity) {
    const GuestAddr length = m.arg_ptr(0);
    (void)m.arg_ptr(1);
    m.set_return(length == 0 ? error_codes::ERROR_INVALID_PARAMETER : no_identity);
}

void kernel32_GetCurrentPackageFamilyName(Marshaler& m, Kernel32ExtManager&) {
    current_identity(m, APPMODEL_ERROR_NO_PACKAGE);
}

void kernel32_GetCurrentApplicationUserModelId(Marshaler& m, Kernel32ExtManager&) {
    current_identity(m, APPMODEL_ERROR_NO_APPLICATION);
}

// LONG GetCurrentPackageInfo(UINT32 flags, UINT32* bufferLength, BYTE*,
//     UINT32* count): APPMODEL_ERROR_NO_PACKAGE; *count untouched.
void kernel32_GetCurrentPackageInfo(Marshaler& m, Kernel32ExtManager&) {
    (void)m.arg32(0);
    const GuestAddr length = m.arg_ptr(1);
    (void)m.arg_ptr(2);
    (void)m.arg_ptr(3);
    m.set_return(length == 0 ? error_codes::ERROR_INVALID_PARAMETER : APPMODEL_ERROR_NO_PACKAGE);
}

// LONG OpenPackageInfoByFullName(PCWSTR packageFullName, UINT32 reserved,
//     PACKAGE_INFO_REFERENCE* packageInfoReference)
// NULL name or reference -> ERROR_INVALID_PARAMETER (last error untouched);
// a malformed name -> ERROR_INVALID_PARAMETER with the last error 0; a
// well-formed name no installed package has -> ERROR_NOT_FOUND with the last
// error ERROR_PATH_NOT_FOUND; the reference is not written.
void kernel32_OpenPackageInfoByFullName(Marshaler& m, Kernel32ExtManager&) {
    const GuestAddr name = m.arg_ptr(0);
    (void)m.arg32(1);
    const GuestAddr reference = m.arg_ptr(2);
    if (name == 0 || reference == 0) return m.set_return(error_codes::ERROR_INVALID_PARAMETER);
    auto text = read_u16z(m, name);
    if (!text || !parse_full_name(*text)) {
        set_last_error(0);
        return m.set_return(error_codes::ERROR_INVALID_PARAMETER);
    }
    set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
    m.set_return(ERROR_NOT_FOUND);
}

// LONG ClosePackageInfo(PACKAGE_INFO_REFERENCE) / LONG GetPackageInfo(
//     PACKAGE_INFO_REFERENCE, UINT32 flags, UINT32* bufferLength, BYTE*,
//     UINT32* count): OpenPackageInfoByFullName never hands out a reference,
// so every reference is invalid: ERROR_INVALID_PARAMETER (NULL measured).
void kernel32_ClosePackageInfo(Marshaler& m, Kernel32ExtManager&) {
    (void)m.arg_ptr(0);
    m.set_return(error_codes::ERROR_INVALID_PARAMETER);
}

void kernel32_GetPackageInfo(Marshaler& m, Kernel32ExtManager&) {
    (void)m.arg_ptr(0);
    (void)m.arg32(1);
    (void)m.arg_ptr(2);
    (void)m.arg_ptr(3);
    (void)m.arg_ptr(4);
    m.set_return(error_codes::ERROR_INVALID_PARAMETER);
}

// LONG FindPackagesByPackageFamily(PCWSTR packageFamilyName, UINT32
//     packageFilters, UINT32* count, PWSTR* packageFullNames, UINT32*
//     bufferLength, WCHAR* buffer, UINT32* packageProperties)
// Measured: a NULL family, packageFilters 0, or the size query with NULL
// arrays -> ERROR_INVALID_PARAMETER with the last error 0, outputs untouched.
// With the arrays supplied no package of the family exists here: *count
// and *bufferLength 0, ERROR_SUCCESS (Learn: count receives the number of
// packages found).
void kernel32_FindPackagesByPackageFamily(Marshaler& m, Kernel32ExtManager&) {
    const GuestAddr family = m.arg_ptr(0);
    const u32 filters = m.arg32(1);
    const GuestAddr count = m.arg_ptr(2);
    const GuestAddr names = m.arg_ptr(3);
    const GuestAddr length = m.arg_ptr(4);
    const GuestAddr buffer = m.arg_ptr(5);
    (void)m.arg_ptr(6);
    if (family == 0 || filters == 0 || count == 0 || length == 0 || names == 0 || buffer == 0) {
        set_last_error(0);
        return m.set_return(error_codes::ERROR_INVALID_PARAMETER);
    }
    (void)m.write_u32(count, 0);
    (void)m.write_u32(length, 0);
    m.set_return(0);
}

// LONG PackageFamilyNameFromFullName(PCWSTR packageFullName, UINT32*
//     packageFamilyNameLength, PWSTR packageFamilyName)
// The family name is "Name_PublisherId". Measured: ERROR_SUCCESS with the
// length in characters including the terminator; a short or NULL buffer ->
// ERROR_INSUFFICIENT_BUFFER with that length; a malformed or NULL name ->
// ERROR_INVALID_PARAMETER, length untouched. The last error is never set.
void kernel32_PackageFamilyNameFromFullName(Marshaler& m, Kernel32ExtManager&) {
    const GuestAddr name = m.arg_ptr(0);
    const GuestAddr length = m.arg_ptr(1);
    const GuestAddr out = m.arg_ptr(2);
    auto text = read_u16z(m, name);
    std::optional<PackageFullName> parsed = text ? parse_full_name(*text) : std::nullopt;
    if (!parsed || length == 0) return m.set_return(error_codes::ERROR_INVALID_PARAMETER);
    const std::u16string family = parsed->name + u"_" + parsed->publisher_id;
    const u32 needed = static_cast<u32>(family.size() + 1);
    auto have = m.read_u32(length);
    const u32 capacity = have.is_ok() ? have.value() : 0;
    (void)m.write_u32(length, needed);
    if (out == 0 || capacity < needed) return m.set_return(error_codes::ERROR_INSUFFICIENT_BUFFER);
    if (!write_u16z(m, out, family)) return m.set_return(error_codes::ERROR_NOACCESS);
    m.set_return(0);
}

// LONG PackageIdFromFullName(PCWSTR packageFullName, UINT32 flags, UINT32*
//     bufferLength, BYTE* buffer)
// PACKAGE_INFORMATION_BASIC: a PACKAGE_ID { UINT32 reserved; UINT32
// processorArchitecture; PACKAGE_VERSION version; PWSTR name, publisher,
// resourceId, publisherId; } (24 + 4 pointers: 32 bytes on x86, 48 on x64)
// followed by the name, resourceId and publisherId strings; publisher is
// NULL (a full name carries only the publisher ID). Measured layouts and
// errors as for PackageFamilyNameFromFullName. PACKAGE_INFORMATION_FULL
// needs the installed package, which never exists here: ERROR_NOT_FOUND.
void kernel32_PackageIdFromFullName(Marshaler& m, Kernel32ExtManager&) {
    const GuestAddr name = m.arg_ptr(0);
    const u32 flags = m.arg32(1);
    const GuestAddr length = m.arg_ptr(2);
    const GuestAddr buffer = m.arg_ptr(3);
    auto text = read_u16z(m, name);
    std::optional<PackageFullName> parsed = text ? parse_full_name(*text) : std::nullopt;
    if (!parsed || length == 0) return m.set_return(error_codes::ERROR_INVALID_PARAMETER);
    if (flags != PACKAGE_INFORMATION_BASIC) return m.set_return(ERROR_NOT_FOUND);
    const bool x64 = m.cpu_is_64bit();
    const u32 ps = x64 ? 8 : 4;
    const u32 header = 16 + 4 * ps;
    const u32 name_at = header;
    const u32 resource_at = name_at + static_cast<u32>(2 * (parsed->name.size() + 1));
    const u32 publisher_at = resource_at + static_cast<u32>(2 * (parsed->resource_id.size() + 1));
    const u32 needed = publisher_at + static_cast<u32>(2 * (parsed->publisher_id.size() + 1));
    auto have = m.read_u32(length);
    const u32 capacity = have.is_ok() ? have.value() : 0;
    (void)m.write_u32(length, needed);
    if (buffer == 0 || capacity < needed) return m.set_return(error_codes::ERROR_INSUFFICIENT_BUFFER);
    (void)m.write_u32(buffer, 0);
    (void)m.write_u32(buffer + 4, parsed->architecture);
    (void)m.write_u64(buffer + 8, parsed->version);
    (void)m.write_ptr(buffer + 16, buffer + name_at);
    (void)m.write_ptr(buffer + 16 + ps, 0);
    (void)m.write_ptr(buffer + 16 + 2 * ps, buffer + resource_at);
    (void)m.write_ptr(buffer + 16 + 3 * ps, buffer + publisher_at);
    if (!write_u16z(m, buffer + name_at, parsed->name) || !write_u16z(m, buffer + resource_at, parsed->resource_id) ||
        !write_u16z(m, buffer + publisher_at, parsed->publisher_id)) {
        return m.set_return(error_codes::ERROR_NOACCESS);
    }
    m.set_return(0);
}

// LONG AppPolicyGetWindowingModel(HANDLE processToken,
//     AppPolicyWindowingModel* policy)
// An unpackaged desktop process: AppPolicyWindowingModel_ClassicDesktop (2)
// for its token or the GetCurrentProcessToken pseudo handle; a NULL token
// -> ERROR_INVALID_PARAMETER, policy untouched; a handle that is not a
// token -> STATUS_INVALID_HANDLE as an HRESULT (0xD0000008) with policy 0.
void kernel32_AppPolicyGetWindowingModel(Marshaler& m, Kernel32ExtManager& mgr) {
    const u64 token = m.arg(0);
    const GuestAddr policy = m.arg_ptr(1);
    constexpr u32 kClassicDesktop = 2;
    if (token == 0 || policy == 0) return m.set_return(error_codes::ERROR_INVALID_PARAMETER);
    const u64 low = m.cpu_is_64bit() ? token : (token & 0xFFFFFFFFull);
    const bool pseudo = low == static_cast<u64>(-4) || low == static_cast<u64>(-5) || low == static_cast<u64>(-6) ||
                        low == 0xFFFFFFFCull || low == 0xFFFFFFFBull || low == 0xFFFFFFFAull;
    HandleTable* handles = mgr.handle_table();
    const bool real = handles != nullptr && handles->is_valid(static_cast<Handle>(low)) &&
                      handles->get_type(static_cast<Handle>(low)) == HandleType::Token;
    if (!pseudo && !real) {
        (void)m.write_u32(policy, 0);
        return m.set_return(0xD0000008u);
    }
    (void)m.write_u32(policy, kClassicDesktop);
    m.set_return(0);
}

// BOOL NeedCurrentDirectoryForExePathW(LPCWSTR ExeName)
// Learn: FALSE only when NoDefaultCurrentDirectoryInExePath is set and the
// name has no backslash. Measured: the variable counts when present even
// with an empty value; only '\\' counts (a '/' does not); an empty name with
// the variable set is FALSE. The last error is untouched.
void kernel32_NeedCurrentDirectoryForExePathW(Marshaler& m, Kernel32ExtManager& mgr) {
    auto name = read_u16z(m, m.arg_ptr(0));
    const bool backslash = name && name->find(u'\\') != std::u16string::npos;
    EnvironmentManager* env = mgr.environment_manager();
    const bool set = env != nullptr && env->get_variable("NoDefaultCurrentDirectoryInExePath").is_ok();
    m.set_return(!set || backslash ? 1u : 0u);
}

constexpr ExportRow<Kernel32ExtManager> kAppModelExports[] = {
    row<Kernel32ExtManager, kernel32_GetCurrentPackageFamilyName>("GetCurrentPackageFamilyName", 0, 8),
    row<Kernel32ExtManager, kernel32_GetCurrentApplicationUserModelId>("GetCurrentApplicationUserModelId", 0, 8),
    row<Kernel32ExtManager, kernel32_GetCurrentPackageInfo>("GetCurrentPackageInfo", 0, 16),
    row<Kernel32ExtManager, kernel32_OpenPackageInfoByFullName>("OpenPackageInfoByFullName", 0, 12),
    row<Kernel32ExtManager, kernel32_ClosePackageInfo>("ClosePackageInfo", 0, 4),
    row<Kernel32ExtManager, kernel32_GetPackageInfo>("GetPackageInfo", 0, 20),
    row<Kernel32ExtManager, kernel32_FindPackagesByPackageFamily>("FindPackagesByPackageFamily", 0, 28),
    row<Kernel32ExtManager, kernel32_PackageFamilyNameFromFullName>("PackageFamilyNameFromFullName", 0, 12),
    row<Kernel32ExtManager, kernel32_PackageIdFromFullName>("PackageIdFromFullName", 0, 16),
    row<Kernel32ExtManager, kernel32_AppPolicyGetWindowingModel>("AppPolicyGetWindowingModel", 0, 8),
    row<Kernel32ExtManager, kernel32_NeedCurrentDirectoryForExePathW>("NeedCurrentDirectoryForExePathW", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_Heap32ListFirst>("Heap32ListFirst", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_Heap32ListNext>("Heap32ListNext", 0, 8),
};

}  // namespace

void append_app_model_exports(Kernel32ExtManager& mgr, DllExports& exports) {
    append_rows(exports, kAppModelExports, mgr);
}

}  // namespace vitreo::winapi::kernel32
