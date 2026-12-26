// SPDX-License-Identifier: LGPL-2.1-only

/// @file host_bitmap_decode.cpp
/// @brief Host bitmap handles as GDI bitmaps.
///
/// cocoa_bitmap_to_soft decodes the BMP bytes behind a CocoaBridge bitmap
/// handle (LoadBitmap / LoadImage) into a SoftBitmap a DC can select.

#include "bmp_decode.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/graphics/gdi32/gdi32_internal.hpp"
#include "winapi/graphics/gdi32/bitmap_codec.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "core/memory/guest_memory.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "ipc/hwnd_registry.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include <cmath>
#include <cstring>
#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>

namespace vitreo::winapi::inline gdi32 {

// =============================================================================
// BMP → SoftBitmap conversion for CocoaBridge bitmap handles
// =============================================================================

std::shared_ptr<SoftBitmap> GdiManager::cocoa_bitmap_to_soft(Handle handle) {
    ApiLock api_lock(*this);
    if (!m_cocoa_bridge) return nullptr;

    std::vector<u8> bmp_snapshot;
    const auto bridge = m_cocoa_bridge;
    {
        ApiUnlock unlocked(*this);
        const auto* data = bridge->get_bitmap_bmp_data(static_cast<u32>(handle));
        if (!data) return nullptr;
        bmp_snapshot = *data;
    }
    const auto* bmp_data = &bmp_snapshot;

    // One BMP decoder serves GDI, LoadImage and WIC alike.
    auto decoded = decode_bmp_file(
        std::span<const u8>(bmp_data->data(), bmp_data->size()));
    if (!decoded) return nullptr;

    auto soft = std::make_shared<SoftBitmap>();
    soft->width = decoded->width;
    soft->height = decoded->height;
    // ICONINFO consumers must distinguish an RGB bitmap plus AND mask from
    // a 32-bit alpha image. The image decoder's opaque presentation alpha is
    // not evidence that the source bitmap contains an alpha channel.
    //
    // These handles come from LoadBitmap / LoadImage, which build a bitmap
    // compatible with the display: a 1 bpp DIB is monochrome (and blits
    // through the destination's text/background colours) only when its
    // colour table is black and white. Treating a {red,white} table as
    // monochrome turned every red pixel into the background colour.
    u16 display_bpp = 32;
    for (const auto& [id, value] : gdi::kGdiDisplayCaps) {
        if (id == BITSPIXEL) display_bpp = static_cast<u16>(value);
    }
    soft->bpp = compatible_bitmap_bpp(*decoded, display_bpp);
    soft->pixels = std::move(decoded->rgba);
    return soft;
}


} // namespace vitreo::winapi::gdi32
