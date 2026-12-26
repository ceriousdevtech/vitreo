// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/guid.hpp>
#include "winapi/fwd.hpp"

#include <array>
#include <memory>
#include <string_view>

namespace vitreo::winapi::inline ole32 {

struct WicStream;

// Windows SDK wincodec.h, with the IStream methods in objidl.h order.
inline constexpr Guid kIidWicStream{
    0x135ff860, 0x22b7, 0x4ddf, {0xb0, 0xf6, 0x21, 0x8f, 0x4f, 0x29, 0x9a, 0x43}};
inline constexpr std::array<std::string_view, 18> kWicStreamMethodNames{
    "Vitreo_WIC_QueryInterface", "Vitreo_WIC_AddRef", "Vitreo_WIC_Release",
    "Vitreo_WIC_Stream_Read", "Vitreo_WIC_Stream_Write", "Vitreo_WIC_Stream_Seek",
    "Vitreo_WIC_Stream_SetSize", "Vitreo_WIC_Stream_CopyTo", "Vitreo_WIC_Stream_Commit",
    "Vitreo_WIC_Stream_Revert", "Vitreo_WIC_Stream_LockRegion", "Vitreo_WIC_Stream_UnlockRegion",
    "Vitreo_WIC_Stream_Stat", "Vitreo_WIC_Stream_Clone",
    "Vitreo_WIC_Stream_InitializeFromIStream", "Vitreo_WIC_Stream_InitializeFromFilename",
    "Vitreo_WIC_Stream_InitializeFromMemory", "Vitreo_WIC_Stream_InitializeFromIStreamRegion",
};

[[nodiscard]] std::shared_ptr<WicStream> create_wic_stream(FileManager* files);
[[nodiscard]] std::shared_ptr<WicStream> find_wic_stream(ComCoreManager& mgr, GuestAddr self);
void release_wic_stream(ComCoreManager& mgr, Marshaler& m, WicStream& stream);
void append_wic_stream_thunks(DllExports& exports, ComCoreManager& mgr);

} // namespace vitreo::winapi::ole32
