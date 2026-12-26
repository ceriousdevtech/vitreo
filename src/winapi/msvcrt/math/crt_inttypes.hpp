// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file crt_inttypes.hpp
/// @brief ucrtbase's <inttypes.h> arithmetic: imaxabs, imaxdiv (crt_inttypes.cpp).

#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline msvcrt {

/// imaxabs and imaxdiv; msvcrt.dll has neither.
void add_ucrt_inttypes_exports(DllExports& exports);

} // namespace vitreo::winapi::msvcrt
