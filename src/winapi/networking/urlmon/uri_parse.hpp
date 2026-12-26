#pragma once
/// @file uri_parse.hpp
/// @brief CreateUri's parser and canonicalizer: the IUri properties of a URI
///        string under the Uri_CREATE_* flags.
///
/// Contract: Learn (CreateUri, IUri, Uri_PROPERTY, Uri_HOST_TYPE) plus
/// tools/oracle_probe/urlmon_download_probe ("uri" lines of
/// tests/oracle_data/urlmon_download_probe{32,64}.expected), which records
/// every property of 52 inputs under 11 flag sets; the IUriParse test replays
/// all of them.

#include <vitreo/common.hpp>

#include <array>
#include <optional>
#include <string>

namespace vitreo::winapi::uri {

using U16 = std::u16string;

// Uri_PROPERTY (urlmon.h).
enum Property : u32 {
    kAbsoluteUri = 0, kAuthority, kDisplayUri, kDomain, kExtension, kFragment, kHost,
    kPassword, kPath, kPathAndQuery, kQuery, kRawUri, kSchemeName, kUserInfo, kUserName,
    kStringLast = kUserName,
    kHostType = 15, kPort, kScheme, kZone,
    kDwordLast = kZone,
};

// Uri_CREATE_* (urlmon.h).
inline constexpr u32 kAllowRelative = 0x1;
inline constexpr u32 kAllowImplicitWildcardScheme = 0x2;
inline constexpr u32 kAllowImplicitFileScheme = 0x4;
inline constexpr u32 kNoFrag = 0x8;
inline constexpr u32 kNoCanonicalize = 0x10;
inline constexpr u32 kFileUseDosPath = 0x20;
inline constexpr u32 kDecodeExtraInfo = 0x40;
inline constexpr u32 kNoDecodeExtraInfo = 0x80;
inline constexpr u32 kCanonicalize = 0x100;
inline constexpr u32 kCrackUnknownSchemes = 0x200;
inline constexpr u32 kNoCrackUnknownSchemes = 0x400;
inline constexpr u32 kPreProcessHtmlUri = 0x800;
inline constexpr u32 kNoPreProcessHtmlUri = 0x1000;
inline constexpr u32 kIeSettings = 0x2000;
inline constexpr u32 kNoIeSettings = 0x4000;
inline constexpr u32 kNoEncodeForbiddenCharacters = 0x8000;
inline constexpr u32 kNormalizeIntlCharacters = 0x10000;
inline constexpr u32 kCanonicalizeAbsolute = 0x20000;

/// The parsed URI: every string property (nullopt = absent) and the DWORD
/// ones. Absent strings are reported as S_FALSE with an empty string.
struct Uri {
    std::array<std::optional<U16>, kStringLast + 1> strings;
    u32 host_type = 0;
    std::optional<u32> port;
    u32 scheme = 0;   ///< URL_SCHEME
    u32 create_flags = 0;
};

/// CreateUri's HRESULT for @p flags alone: E_INVALIDARG for a contradictory
/// pair or an undefined bit (probe uri-badflags).
[[nodiscard]] u32 validate_flags(u32 flags);

/// Parse @p input; nullopt for E_INVALIDARG.
[[nodiscard]] std::optional<Uri> parse(const U16& input, u32 flags);

/// Uri_HAS_* mask (IUri::GetProperties).
[[nodiscard]] u32 property_mask(const Uri& uri);

/// IUri::IsEqual: the canonical forms (ABSOLUTE_URI) compared exactly.
[[nodiscard]] bool equal(const Uri& a, const Uri& b);

}  // namespace vitreo::winapi::uri
