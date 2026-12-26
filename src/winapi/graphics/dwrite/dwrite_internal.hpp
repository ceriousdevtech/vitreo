#pragma once
/// @file dwrite_internal.hpp
/// @brief Shared surface between the dwrite*.cpp files.
///
/// Private to the DirectWrite implementation. These helpers were file-local
/// (anonymous namespace) to dwrite.cpp before it was split by interface.
/// They live in a named namespace so that sharing them across translation
/// units cannot collide with a same-named symbol elsewhere in
/// vitreo::winapi; the using-directive below keeps unqualified use as it was.

#include "winapi/graphics/dwrite/dwrite.hpp"

#include "winapi/core/marshaler.hpp"
#include "vitreo/case_fold.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <vitreo/common.hpp>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::winapi::inline dwrite::dwrite_internal {

// A multi-process guest spreads font work over its browser, GPU, and
// renderer processes, which all log here, so the pid is what makes the
// trace readable.
void dwrite_diag_printf(const char* format, ...)
    __attribute__((format(printf, 1, 2)));
bool dwrite_diag_enabled();

using hresult::S_OK;
using hresult::E_NOINTERFACE;
using hresult::E_POINTER;
using hresult::E_INVALIDARG;
using hresult::E_OUTOFMEMORY;
inline constexpr u32 E_NOT_SUFFICIENT_BUFFER = 0x8007007au;
using hresult::E_NOTIMPL;
using hresult::E_FAIL;
inline constexpr u32 DWRITE_E_FILEFORMAT = 0x88985000u;
inline constexpr u32 DWRITE_E_NOFONT = 0x88985002u;  // winerror.h, SDK 10.0.26100.0
inline constexpr u32 DWRITE_E_ALREADYREGISTERED = 0x88985006u;

inline constexpr usize MAX_FALLBACK_TEXT_UNITS = 0x10000;
inline constexpr usize MAX_CUSTOM_FONT_FILE_SIZE = 256 * 1024 * 1024;

// DWRITE_FONT_SIMULATIONS and DWRITE_FONT_STYLE (dwrite.h).
inline constexpr u32 DWRITE_FONT_SIMULATIONS_BOLD = 1;
inline constexpr u32 DWRITE_FONT_SIMULATIONS_OBLIQUE = 2;
inline constexpr u32 DWRITE_FONT_STYLE_OBLIQUE = 1;

inline float float_from_bits(u32 bits) {
    float value = 0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

inline float read_float_argument(Marshaler& m, usize index) {
    if (m.cpu_is_64bit() && index < 4 && m.has_cpu()) {
        return float_from_bits(m.cpu()->sse.xmm[index].u32_[0]);
    }
    return float_from_bits(static_cast<u32>(m.arg(index)));
}

inline u32 reported_weight(const dwrite::MatchedFont& font, u32 simulations) {
    // dwrite_gdi_interop_probe: an emboldened Light, Regular, Semibold or
    // Bold face all report DWRITE_FONT_WEIGHT_BOLD.
    return (simulations & DWRITE_FONT_SIMULATIONS_BOLD) != 0
        ? std::max<u32>(font.weight, 700u) : font.weight;
}

inline u32 reported_style(const dwrite::MatchedFont& font, u32 simulations) {
    return (simulations & DWRITE_FONT_SIMULATIONS_OBLIQUE) != 0
        ? DWRITE_FONT_STYLE_OBLIQUE : font.style;
}

}  // namespace vitreo::winapi::dwrite::dwrite_internal

namespace vitreo::winapi::inline dwrite {
using namespace dwrite_internal;
}  // namespace vitreo::winapi::dwrite
