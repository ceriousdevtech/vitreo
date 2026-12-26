// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_transform_types.hpp
/// @brief The data every transform-registration component shares: one
/// MFT_REGISTER_TYPE_INFO, one registration (local, persistent or packaged),
/// the registry's packed type-array blob, the CLSID text forms of the
/// registry keys and values, and the type-matching rule enumeration applies.
///
/// Contract sources: mfobjects.h / mftransform.h (MFT_REGISTER_TYPE_INFO is
/// two GUIDs, 32 bytes on both ABIs), Learn MFTRegister / MFTEnumEx, and
/// tests/oracle_data/mf_m2_registry_probe{64,32}.expected for everything
/// Learn leaves open ("== Registry schema" key and value forms, "== Matching"
/// match rules, "MFTRegisterLocal cInputTypes=1 NULL array").

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline mfplat {

/// MFT_REGISTER_TYPE_INFO {GUID guidMajorType; GUID guidSubtype;}.
struct MftTypeInfo {
    MfGuid major;
    MfGuid subtype;
    [[nodiscard]] bool operator==(const MftTypeInfo& o) const noexcept {
        return major == o.major && subtype == o.subtype;
    }
};
inline constexpr u32 kMftTypeInfoBytes = 32;

/// Where a registration lives: the process-local list (MFTRegisterLocal*),
/// the registry (MFTRegister), or Vitreo's packaged list (an MFT that, like
/// a Store codec package, is enumerable without a COM class or registry key).
enum class MftSource : u8 { Local, Persistent, Packaged };

/// _MFT_ENUM_FLAG (mfapi.h).
inline constexpr u32 kMftEnumSync = 0x1;
inline constexpr u32 kMftEnumAsync = 0x2;
inline constexpr u32 kMftEnumHardware = 0x4;
inline constexpr u32 kMftEnumFieldOfUse = 0x8;
inline constexpr u32 kMftEnumLocal = 0x10;
inline constexpr u32 kMftEnumTranscodeOnly = 0x20;
inline constexpr u32 kMftEnumSortAndFilter = 0x40;
inline constexpr u32 kMftEnumApprovedOnly = 0xC0;
inline constexpr u32 kMftEnumWebOnly = 0x140;
inline constexpr u32 kMftEnumWebOnlyEdgeMode = 0x240;
inline constexpr u32 kMftEnumUntrustedStore = 0x400;
inline constexpr u32 kMftEnumAll = 0x3F;

struct MftRegistration {
    MftSource source{MftSource::Persistent};
    MfGuid category{};
    std::optional<MfGuid> clsid;          // nullopt only for Packaged and factory-backed Local
    std::u16string name;                  // friendly name
    u32 flags{0};                         // registered flags as given (0 kept as 0)
    std::vector<MftTypeInfo> inputs, outputs;
    std::vector<u8> attributes_blob;      // AFMI blob (persistent) or empty
    GuestAddr class_factory{0};           // Local by IClassFactory; 0 for by-CLSID
    u64 order{0};                         // registration sequence (local) / key enumeration index (persistent)
    std::optional<u32> merit;             // MFT_CODEC_MERIT_Attribute from the blob
};

/// Enumeration's type test. Recorded ("== Matching"): a NULL query matches
/// everything; a registration with no types of that direction matches any
/// query ("no-input registration by Video/H264: found probe-b=1"); otherwise
/// one registered entry must equal the query in both GUIDs: GUID_NULL is a
/// value, not a wildcard, on either side ("in Video/GUID_NULL: found
/// probe-a=0", "wildcard registration by Video/H264: found probe-b=0",
/// "major-null registration by Video/H264: found probe-b=0").
[[nodiscard]] bool mft_type_matches(const std::vector<MftTypeInfo>& registered, const MftTypeInfo* query);

/// The registry InputTypes / OutputTypes REG_BINARY: the packed array.
[[nodiscard]] std::vector<u8> mft_types_to_blob(const std::vector<MftTypeInfo>& types);
/// nullopt when the size is not a multiple of 32.
[[nodiscard]] std::optional<std::vector<MftTypeInfo>> mft_types_from_blob(std::span<const u8> bytes);

/// A guest MFT_REGISTER_TYPE_INFO array. Recorded: a count with a NULL array
/// is accepted as no types ("MFTRegisterLocal cInputTypes=1 NULL array ->
/// 00000000"). An unreadable array faults as the native reader would: the
/// access violation is raised in the guest and @p hr is E_POINTER.
struct MftTypesRead {
    std::vector<MftTypeInfo> types;
    u32 hr{0};
};
[[nodiscard]] MftTypesRead mft_read_guest_types(Marshaler& m, GuestAddr arr, u32 count);
/// Writes @p types as a guest array at @p at (32 bytes each).
[[nodiscard]] bool mft_write_guest_types(Marshaler& m, GuestAddr at, const std::vector<MftTypeInfo>& types);

/// Registry key name of a CLSID or category: recorded "key present=1
/// braces=0 case=lower" for the in-box keys MFTRegister's own schema uses.
[[nodiscard]] std::wstring mft_clsid_key_text(const MfGuid& g);
/// The Preferred value form: braced, upper case (StringFromGUID2's form;
/// recorded "Preferred name forms braces=1" / "data forms braces=1").
[[nodiscard]] std::wstring mft_guid_braced_text(const MfGuid& g);
/// Parses a GUID with or without braces, any case; nullopt otherwise.
[[nodiscard]] std::optional<MfGuid> mft_parse_guid_text(std::wstring_view text);
[[nodiscard]] std::optional<MfGuid> mft_parse_guid_text(std::u16string_view text);

} // namespace vitreo::winapi::mfplat
