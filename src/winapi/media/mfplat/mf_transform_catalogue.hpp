// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_transform_catalogue.hpp
/// @brief Vitreo's built-in transforms as registrations: the in-box software
/// MFTs that live in the registry on Windows (H.264, AAC, MP3 and MPEG audio
/// decoders, video processor, colour converter, resampler) and the packaged
/// HEVC decoder (present as a machine with HEVC Video
/// Extensions installed). Categories, flags and type lists in their
/// recorded order; every listed subtype is a promise the class behind it
/// (M3 decoders, M5 processor / converter / resampler) keeps or removes with
/// a recorded reason. Friendly names are Vitreo's own (Windows' names are in
/// neither Learn nor the SDK; recordings keep only their length).
///
/// Sources: tests/oracle_data/mf_video_mft_probe64.expected "== Enumeration
/// video", mf_audio_mft_probe64.expected "== Enumeration audio",
/// mf_m2_registry_probe64.expected "== Catalogue types" and "== Registry
/// schema" (categories, Preferred values).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_transform_types.hpp"

#include <vector>

namespace vitreo::winapi::inline mfplat {

class MfRegistry;
class MfTransformRegistry;

struct MftCatalogueEntry {
    MftSource source;                      // Persistent (seeded into the registry) or Packaged
    MfGuid category;
    std::optional<MfGuid> clsid;
    const char16_t* name;
    u32 flags;                             // MFT_ENUM_FLAG_SYNCMFT for every built-in (recorded u32=1)
    std::vector<MftTypeInfo> inputs, outputs;
    std::vector<MfGuid> preferred_for;     // input subtypes whose Preferred value names this CLSID
    const char* recording;                 // the .expected rows the lists are copied from
};

[[nodiscard]] const std::vector<MftCatalogueEntry>& mft_catalogue();

/// As a registration (for the registry writer and the packaged list).
[[nodiscard]] MftRegistration mft_catalogue_registration(const MftCatalogueEntry& e);

/// Writes every Persistent catalogue entry and its Preferred values into
/// both registry views. Called by ctest now and by the M7 capsule bring-up;
/// never by production code while the gate is off. Idempotent. Returns an HRESULT.
[[nodiscard]] u32 seed_inbox_transforms(MfRegistry& reg);

/// Removes what seed_inbox_transforms writes (the VITREO_WS8=0 kill switch):
/// a value is deleted only when its type and data equal the seeded value, and
/// a key the seed creates is deleted once it holds no value and no subkey, so
/// an application's own MFTRegister rows survive. Both registry views;
/// idempotent. Returns an HRESULT.
[[nodiscard]] u32 unseed_inbox_transforms(MfRegistry& reg);

/// Adds the Packaged catalogue entries to @p transforms (process state, no
/// registry writes; MfTransformRegistry's constructor calls it).
void mft_install_packaged(MfTransformRegistry& transforms);

} // namespace vitreo::winapi::mfplat
