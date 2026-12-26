// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_inventory_exports.hpp
/// @brief factory inventory: the mfplat.dll exports that had neither a staged
/// nor a live handler, each built from its SDK prototype and
/// Learn page or failing as the recording mf_m7_probe{64,32}.expected "== M7
/// factory inventory" shows Windows failing on a machine without the feature.
/// Merged last into the gate-on mfplat.dll table by
/// create_media_foundation_modules.
///
/// Contract sources: mfapi.h / mfidl.h prototypes (argument order and
/// widths; x86 bytes checked against mf_export_table.inc), Learn
/// MFConvertToFP16Array / MFConvertFromFP16Array, MFConvertColorInfoToDXVA /
/// MFConvertColorInfoFromDXVA, DXVA2_ExtendedFormat (dxva2api.h),
/// MFCreateContentProtectionDevice, MFIsContentProtectionDeviceSupported,
/// MFGetContentProtectionSystemCLSID, MFCreateContentDecryptorContext; every
/// value Learn leaves open from the recording (cited in the .cpp).

#pragma once

#include "winapi/core/thunk_registry.hpp"

#include <vector>

namespace vitreo::winapi::inline mfplat {

class MfPlatManager;

[[nodiscard]] DllExports create_mfplat_inventory_exports(MfPlatManager& mgr);

/// mfplat's half-float conversion as recorded ("MFConvertToFP16Array -> ...
/// 0000 3c00 c000 7bff 0000 7c46 3555"): exponent 31 is a normal exponent
/// (no infinity / NaN encoding), values above 131008 saturate to 0x7FFF,
/// rounding is to nearest even, values below the smallest denormal flush to
/// a signed zero.
[[nodiscard]] u16 mf_float_to_half(u32 float_bits);
/// The inverse ("MFConvertFromFP16Array -> ... 4788c000"): exponent 31 is a
/// normal exponent; denormals are normalised.
[[nodiscard]] u32 mf_half_to_float(u16 half);

}  // namespace vitreo::winapi::mfplat
