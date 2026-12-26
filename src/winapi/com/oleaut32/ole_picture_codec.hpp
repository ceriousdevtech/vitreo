// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ole_picture_codec.hpp
/// @brief The data side of the OLE standard picture (StdPicture): which
///        stream formats OleLoadPicture accepts, what each decodes to, and
///        the bytes SaveAsFile / IPersistStream::Save write. Pure host code;
///        the GDI handles are made by ole_picture.cpp.
///
/// Contract: Learn olectl.h (OleLoadPicture, OleLoadPictureEx, IPicture),
/// and what Learn leaves open measured by
/// tools/oracle_probe/ole_picture_probe.c (tests/oracle_data copies,
/// x86 = x64 apart from handle values):
///  - formats by signature: "lt\0\0" + length (IPersistStream data), BMP,
///    ICO / CUR, EMF, placeable WMF, GIF, JPEG. PNG, TIFF, anything else and
///    an empty stream are CTL_E_INVALIDPICTURE; a plain (non-placeable)
///    WMF is E_FAIL; a JPEG that does not decode is E_UNEXPECTED; a BMP
///    shorter than its header says is E_INVALIDARG;
///  - BMP keeps the file's own header, colour table and depth;
///  - JPEG (colour or gray) decodes to a 24 bpp DIB;
///  - GIF decodes its first image to a palettized DIB: a 2-entry table is
///    1 bpp, up to 16 entries 4 bpp, more 8 bpp; a transparent index makes
///    the picture PICTURE_TRANSPARENT and Render skips those pixels;
///  - ICO / CUR: the requested size (0 = the system icon size) picks an
///    exact match among the entries, otherwise every entry competes; within
///    that, LP_DEFAULT / LP_COLOR take the deepest image, LP_VGACOLOR the
///    deepest of at most 16 colours, LP_MONOCHROME a 1 bpp image, else the
///    shallowest; ties go to the first entry; reading stops at the end of
///    the chosen image (multi_* pos=);
///  - the stream is left after the data consumed: the whole read for BMP,
///    EMF, WMF, JPEG; a GIF's first image data, before its block terminator
///    (load_gif pos=90 of 92; an animated GIF the same); the chosen icon
///    image; nothing for a format that is not recognised;
///  - HIMETRIC size: pixels * 2540 / screen DPI rounded (106 x 79 for 4 x 3
///    at 96 DPI), the EMF header's rclFrame, a placeable WMF's bounding box
///    over its units per inch;
///  - SaveAsFile(fSaveMemCopy=TRUE): a bitmap as a BMP file at its depth
///    (32 bpp written as 24), with biSizeImage set and no resolution; an
///    icon as a 16-colour (VGA palette, nearest colour) icon file; an EMF as
///    its bits; a WMF as a placeable WMF at 1440 units per inch;
///    IPersistStream::Save writes "lt\0\0", the length, and those bytes (the
///    original file when KeepOriginalFormat).
/// Known differences:
///  - JPEG pixels come from ImageIO's decoder and can differ from Windows'
///    by small rounding (load_jpg_render);
///  - Windows' GIF decoder fills the last row of an interlaced image whose
///    height is not a multiple of 8 from another pass (load_ginter: row 8
///    repeats row 7's data); this follows the GIF specification;
///  - Windows writes extra zero bytes after a saved icon's
/// XOR image whose length depends on the icon size (16 px: +128, 48 px:
/// +384) and shifts the AND mask behind them; this writes the standard
/// layout (same header fields otherwise, same pixels).

#include <vitreo/common.hpp>

#include <span>
#include <string>
#include <vector>

namespace vitreo::winapi::olepic {

inline constexpr u32 kSOk = 0x00000000u;
inline constexpr u32 kEFail = 0x80004005u;
inline constexpr u32 kEInvalidArg = 0x80070057u;
inline constexpr u32 kEUnexpected = 0x8000FFFFu;
inline constexpr u32 kEOutOfMemory = 0x8007000Eu;
inline constexpr u32 kEPointer = 0x80004003u;
inline constexpr u32 kENoInterface = 0x80004002u;
inline constexpr u32 kENotImpl = 0x80004001u;
inline constexpr u32 kCtlEInvalidPicture = 0x800A01E1u;
inline constexpr u32 kCtlEInvalidPropertyValue = 0x800A017Cu;
inline constexpr u32 kCtlEFileNotFound = 0x800A0035u;
inline constexpr u32 kCtlEPathNotFound = 0x800A004Cu;

/// PICTYPE_*.
inline constexpr i16 kPicUninitialized = -1, kPicNone = 0, kPicBitmap = 1, kPicMetafile = 2,
                     kPicIcon = 3, kPicEnhMetafile = 4;
/// PICTURE_SCALABLE / PICTURE_TRANSPARENT.
inline constexpr u32 kAttrScalable = 1, kAttrTransparent = 2;
/// LP_* (OleLoadPictureEx dwFlags).
inline constexpr u32 kLpDefault = 0, kLpMonochrome = 1, kLpVgaColor = 2, kLpColor = 4;

/// A DIB as CreateDIBSection / SetDIBits take it.
struct Dib {
    i32 width{0};
    i32 height{0};              ///< > 0: bottom-up rows
    u16 bpp{0};
    std::vector<u8> info;       ///< BITMAPINFOHEADER (or larger) + masks + colour table
    std::vector<u8> bits;       ///< the rows the header describes
    /// GIF transparency: one bit per pixel, top-down rows of width bits
    /// rounded to 32, set where the pixel is transparent. Empty when none.
    std::vector<u8> transparent_mask;
};

/// One icon or cursor image as CreateIconFromResourceEx takes it.
struct IconImage {
    std::vector<u8> resource;   ///< BITMAPINFOHEADER... (cursor: hotspot WORDs first)
    bool cursor{false};
    i32 width{0};
    i32 height{0};
};

/// What a stream decodes to.
struct Decoded {
    i16 type{kPicNone};
    Dib dib;
    IconImage icon;
    std::vector<u8> emf;                  ///< ENHMETAHEADER... (SetEnhMetaFileBits)
    std::vector<u8> wmf;                  ///< METAHEADER... (SetMetaFileBitsEx)
    i32 wmf_ext_x{0}, wmf_ext_y{0};       ///< extents in 1440ths of an inch
    i32 himetric_x{0}, himetric_y{0};     ///< EMF / WMF / icon; bitmaps get theirs from the DPI
    u32 attributes{0};
};

struct LoadRequest {
    i32 icon_cx{0};          ///< 0: system icon size
    i32 icon_cy{0};
    u32 flags{kLpDefault};
    i32 system_icon_size{32};
    i32 logical_dpi{96};
};

/// Decode the picture at the start of @p data. On success @p consumed is
/// how far the stream moves; on CTL_E_INVALIDPICTURE it is 0.
[[nodiscard]] u32 decode(std::span<const u8> data, const LoadRequest& request, Decoded& out,
                         usize& consumed);

/// HIMETRIC from pixels: MulDiv(px, 2540, dpi).
[[nodiscard]] i32 himetric_from_pixels(i32 pixels, i32 dpi) noexcept;
/// MulDiv with Windows rounding (round half away from zero; -1 on /0).
[[nodiscard]] i32 mul_div(i32 a, i32 b, i32 c) noexcept;

/// A BMP file of @p dib (its header written with biSizeImage, no
/// resolution, the full colour table).
[[nodiscard]] std::vector<u8> encode_bmp_file(const Dib& dib);

/// A one-image 16-colour icon file from top-down 32 bpp colour pixels
/// (0x00RRGGBB) and a top-down AND mask (1 = transparent).
[[nodiscard]] std::vector<u8> encode_vga_icon(i32 width, i32 height, std::span<const u32> pixels,
                                              std::span<const u8> and_mask_top_down);

/// The VGA palette index nearest to an RGB colour.
[[nodiscard]] u8 nearest_vga_index(u32 rgb) noexcept;

/// A placeable WMF: the 22-byte header (bbox 0,0,ext; 1440 per inch;
/// checksum) followed by the metafile bits.
[[nodiscard]] std::vector<u8> encode_placeable_wmf(i32 ext_x, i32 ext_y, std::span<const u8> wmf);

/// IPersistStream framing: "lt\0\0", the length, then the bytes.
[[nodiscard]] std::vector<u8> frame_persisted(std::span<const u8> data);

} // namespace vitreo::winapi::olepic
