// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file dxgi_internal.hpp
/// @brief File-local DXGI helpers shared by the dxgi*.cpp files: the
///        GuidBytes alias, guid_equal (from guid_text.hpp) and dxgi_diag.
///        dxgi_diag is an external inline function so the process keeps
///        one cached VITREO_DXGI_DIAG check. Include from those files only.
///        Split out of dxgi.cpp as verbatim code motion.

#include "winapi/common/guid_text.hpp"
#include "winapi/graphics/dxgi/dxgi.hpp"
#include "winapi/graphics/dxgi/dxgi_switches.hpp"

#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

namespace vitreo::winapi::inline dxgi {
namespace {

using GuidBytes = std::array<u8, 16>;

} // namespace

inline void dxgi_diag(const char* format, ...) {
    if (!switches::dxgi::dxgi_diag.enabled()) return;

    std::fprintf(stderr, "[dxgi-diag] ");
    va_list args;
    va_start(args, format);
    std::vfprintf(stderr, format, args);
    va_end(args);
    std::fputc('\n', stderr);
}

} // namespace vitreo::winapi::dxgi
