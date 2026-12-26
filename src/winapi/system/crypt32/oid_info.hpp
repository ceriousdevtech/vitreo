// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file oid_info.hpp
/// @brief crypt32's OID information (CryptFindOIDInfo, CryptEnumOIDInfo).
///
/// Sources: Learn "CryptFindOIDInfo", "CryptEnumOIDInfo",
/// "CryptRegisterOIDInfo", "CRYPT_OID_INFO"; wincrypt.h 10.0.26100.0 for the
/// constants and layout. The table is Windows' own, generated from
/// tests/oracle_data/crypt_oid_info_probe{32,64}.expected by
/// tools/gen_crypt_oid_info.py (oid_info_table.inc). The lookup rules are
/// measured by the same probe (every entry by each key type, the key flags,
/// AES bit lengths, CRYPT_OID_PREFER_CNG_ALGID_FLAG) and replayed in
/// tests/winapi/crypt32/test_oid_info.cpp:
///  - the first entry in enumeration order whose key matches and whose
///    dwGroupId equals the requested group (0: any group) is returned;
///  - OID keys compare exactly; an empty OID key matches nothing; name and
///    CNG keys compare case-insensitively (an empty name matches an empty
///    name);
///  - ALGID compares dwValue in every group; SIGN compares dwValue with
///    ALG_ID[0] and ExtraInfo DWORD[0] (0 without ExtraInfo) with ALG_ID[1];
///    CNG_SIGN compares pwszCNGAlgid and pwszCNGExtraAlgid;
///  - the CRYPT_OID_INFO_PUBKEY_{SIGN,ENCRYPT,PURE,PREHASH}_KEY_FLAG bits of
///    dwKeyType skip public-key entries whose ExtraInfo flags say
///    ENCRYPT_ONLY / SIGN_ONLY / PREHASH_ONLY / PURE_ONLY respectively;
///  - a bit length in dwGroupId (bits 16..27) skips encryption entries whose
///    ExtraInfo DWORD[0] (their bit length) differs; entries without one match;
///  - CRYPT_OID_PREFER_CNG_ALGID_FLAG returns the first match with a
///    non-empty pwszCNGAlgid, else the first match;
///    CRYPT_OID_DISABLE_SEARCH_DS_FLAG changes nothing;
///  - a key type other than 1..6 is NULL with E_INVALIDARG; any other miss is
///    NULL with the last error untouched.
/// Enumeration order: entries registered with CRYPT_INSTALL_OID_INFO_BEFORE_FLAG,
/// crypt32's main table, the other registered entries
/// (HKLM\SOFTWARE\Microsoft\Cryptography\OID\EncodingType 0\CryptDllFindOIDInfo,
/// in the caller's registry view), then crypt32's named-curve table.

#include <vitreo/common.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline crypt32 {

inline constexpr u32 CRYPT_OID_INFO_OID_KEY = 1;
inline constexpr u32 CRYPT_OID_INFO_NAME_KEY = 2;
inline constexpr u32 CRYPT_OID_INFO_ALGID_KEY = 3;
inline constexpr u32 CRYPT_OID_INFO_SIGN_KEY = 4;
inline constexpr u32 CRYPT_OID_INFO_CNG_ALGID_KEY = 5;
inline constexpr u32 CRYPT_OID_INFO_CNG_SIGN_KEY = 6;
inline constexpr u32 CRYPT_OID_INFO_OID_KEY_FLAGS_MASK = 0xFFFF0000u;
inline constexpr u32 CRYPT_OID_INFO_PUBKEY_SIGN_KEY_FLAG = 0x80000000u;
inline constexpr u32 CRYPT_OID_INFO_PUBKEY_ENCRYPT_KEY_FLAG = 0x40000000u;
inline constexpr u32 CRYPT_OID_INFO_PUBKEY_PURE_KEY_FLAG = 0x08000000u;
inline constexpr u32 CRYPT_OID_INFO_PUBKEY_PREHASH_KEY_FLAG = 0x04000000u;
inline constexpr u32 CRYPT_OID_DISABLE_SEARCH_DS_FLAG = 0x80000000u;
inline constexpr u32 CRYPT_OID_PREFER_CNG_ALGID_FLAG = 0x40000000u;
inline constexpr u32 CRYPT_OID_INFO_OID_GROUP_BIT_LEN_MASK = 0x0FFF0000u;
inline constexpr u32 CRYPT_OID_INFO_OID_GROUP_BIT_LEN_SHIFT = 16;
inline constexpr u32 CRYPT_ENCRYPT_ALG_OID_GROUP_ID = 2;
inline constexpr u32 CRYPT_PUBKEY_ALG_OID_GROUP_ID = 3;
inline constexpr u32 CRYPT_OID_PUBKEY_SIGN_ONLY_FLAG = 0x80000000u;
inline constexpr u32 CRYPT_OID_PUBKEY_ENCRYPT_ONLY_FLAG = 0x40000000u;
inline constexpr u32 CRYPT_OID_PUBKEY_PURE_ONLY_FLAG = 0x08000000u;
inline constexpr u32 CRYPT_OID_PUBKEY_PREHASH_ONLY_FLAG = 0x04000000u;
inline constexpr u32 CRYPT_INSTALL_OID_INFO_BEFORE_FLAG = 1;

/// One row of the generated table (oid_info_table.inc).
struct OidInfoRow {
    u32 group;
    const char* oid;
    const char16_t* name;
    u32 value;
    const char* extra;
    u32 extra_size;
    const char16_t* cng;
    const char16_t* cng_extra;
};

/// One CRYPT_OID_INFO.
struct OidInfo {
    u32 group{0};
    std::string oid;
    std::u16string name;
    u32 value{0};
    std::vector<u8> extra;
    std::u16string cng;
    std::u16string cng_extra;
};

/// An entry registered in the registry (CryptRegisterOIDInfo's layout).
struct RegisteredOidInfo {
    OidInfo info;
    u32 flags{0};  ///< CRYPT_INSTALL_OID_INFO_BEFORE_FLAG
};

/// The registry key name of a registered entry: "<oid>!<group>"; nullopt
/// when it is not one.
[[nodiscard]] std::optional<std::pair<std::string, u32>> parse_registered_key(std::string_view name);

/// The enumeration order for this process: registered-before, main table,
/// registered-after, named curves.
[[nodiscard]] std::vector<OidInfo> oid_info_table(const std::vector<RegisteredOidInfo>& registered);

/// The built-in rows alone (for tests).
[[nodiscard]] usize builtin_main_count();
[[nodiscard]] usize builtin_curve_count();

/// What pvKey points to, already read from the guest for dwKeyType.
struct OidKey {
    std::string oid;                 ///< OID_KEY
    std::u16string text;             ///< NAME_KEY, CNG_ALGID_KEY
    u32 algid[2]{0, 0};              ///< ALGID_KEY ([0]), SIGN_KEY
    std::u16string cng[2];           ///< CNG_SIGN_KEY
};

struct OidFindResult {
    std::optional<usize> index;
    bool invalid_key_type{false};    ///< NULL with E_INVALIDARG
};

[[nodiscard]] OidFindResult find_oid_info(const std::vector<OidInfo>& table, u32 key_type, const OidKey& key,
                                          u32 group_id);

}  // namespace vitreo::winapi::crypt32
