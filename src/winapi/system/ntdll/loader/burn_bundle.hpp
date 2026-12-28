// SPDX-License-Identifier: LGPL-2.1-only
/// @file burn_bundle.hpp
/// @brief The cabinets inside a WiX Burn installer (VC_redist.x64.exe is one).
///
/// The bundle is an ordinary executable. Its ".wixburn" section holds the
/// header the WiX Toolset documents for the engine: magic 0x00F14300, version
/// 2, the bundle's GUID, the size of the engine without its containers, the
/// place of the engine's own signature, the container format (1: cabinet) and
/// the container sizes. The first container, the installer's user interface,
/// follows the engine; the others follow the signature.
#pragma once

#include <vitreo/common.hpp>

#include <span>
#include <vector>

namespace vitreo::winapi::inline ntdll {

/// The containers of @p image in order, or nothing when it is not a bundle
/// this reader knows or one of them lies outside the file.
[[nodiscard]] std::vector<std::span<const u8>> burn_containers(std::span<const u8> image);

}  // namespace vitreo::winapi::ntdll
