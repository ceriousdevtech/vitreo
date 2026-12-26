// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file crt_mktemp.hpp
/// @brief _mktemp, _wmktemp, _mktemp_s, _wmktemp_s (crt_mktemp.cpp).

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::capsule { class Vfs; }

namespace vitreo::winapi::inline msvcrt {

class CrtMemoryManager;
class CrtDataBlock;

/// The _mktemp family for both CRTs; msvcrt.dll's _mktemp/_wmktemp keep the
/// older failure behaviour (CrtDllFlavorScope decides at the call).
DllExports create_crt_mktemp_thunks(capsule::Vfs& vfs, CrtMemoryManager& memory_manager,
                                    const CrtDataBlock& crt_data);

} // namespace vitreo::winapi::msvcrt
