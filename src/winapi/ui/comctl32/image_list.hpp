#pragma once
/// @file image_list.hpp
/// @brief comctl32 image lists (HIMAGELIST): the images, masks, background
/// colour and overlays behind every ImageList_* export, and the pixels the
/// native common controls (toolbar, list view, ComboBoxEx) present.
///
/// Contract: Learn "Image Lists" (commctrl.h ImageList_*), plus the values
/// tools/oracle_probe/imagelist_probe measured on Windows 11
/// (tests/oracle_data/imagelist_probe{32,64}.expected).

#include <vitreo/common.hpp>

#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline comctl32 {

/// One image: straight-alpha RGBA, top-down, cx*cy*4 bytes, and a 0/1 mask
/// per pixel (1 = transparent, the ILC_MASK plane).
struct ImageListImage {
    std::vector<u8> rgba;
    std::vector<u8> mask;
    bool alpha = false;  ///< per-pixel alpha (ILC_COLOR32 source with alpha)
};

struct ImageListData {
    i32 cx = 0;
    i32 cy = 0;
    u32 flags = 0;      ///< ILC_*
    i32 initial = 0;
    i32 grow = 0;
    u32 bk_color = 0xFFFFFFFFu;  ///< CLR_NONE
    i32 overlays[15]{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
    std::vector<ImageListImage> images;
    bool system = false;  ///< a shell system image list: ImageList_Destroy keeps it
    u64 generation = 0;   ///< bumped on every change (presentation caches)
};

/// The image lists of one process.
class ImageListStore {
public:
    static constexpr u32 ILC_MASK = 0x0001;
    static constexpr u32 CLR_NONE = 0xFFFFFFFFu;
    static constexpr u32 CLR_DEFAULT = 0xFF000000u;

    /// ImageList_Create: 0 for cx/cy <= 0 (imagelist_probe create_cx0/neg).
    [[nodiscard]] u32 create(i32 cx, i32 cy, u32 flags, i32 initial, i32 grow);
    /// ImageList_Destroy: false for an unknown list; a system list answers
    /// true and survives (comctl_bars_probe destroy_syslist).
    bool destroy(u32 himl);
    [[nodiscard]] bool exists(u32 himl) const;
    void mark_system(u32 himl);

    /// Append the images of a strip @p width x @p height (width / cx images;
    /// -1 when narrower than one image). @p mask is one 0/1 byte per pixel
    /// (1 = transparent) or empty. Returns the first new index or -1.
    [[nodiscard]] i32 add_strip(u32 himl, i32 width, i32 height, std::span<const u8> rgba,
                                std::span<const u8> mask, bool alpha);
    /// Replace image @p index with the first image of a strip; false out of range.
    bool replace(u32 himl, i32 index, i32 width, i32 height, std::span<const u8> rgba,
                 std::span<const u8> mask, bool alpha);
    /// ImageList_ReplaceIcon: @p index -1 appends; -1 out of range. The image is
    /// scaled to the list's size.
    [[nodiscard]] i32 replace_icon(u32 himl, i32 index, u32 width, u32 height,
                                   std::span<const u8> rgba, std::span<const u8> mask, bool alpha);
    /// ImageList_Remove: -1 removes all (true even when empty); false out of range.
    bool remove(u32 himl, i32 index);
    bool set_image_count(u32 himl, u32 count);
    bool set_icon_size(u32 himl, i32 cx, i32 cy);
    [[nodiscard]] bool icon_size(u32 himl, i32& cx, i32& cy) const;
    [[nodiscard]] i32 count(u32 himl) const;
    /// ImageList_SetBkColor: the previous colour, CLR_NONE for an unknown list.
    u32 set_bk_color(u32 himl, u32 color);
    [[nodiscard]] u32 bk_color(u32 himl) const;
    /// ImageList_SetOverlayImage: @p overlay 1..15.
    bool set_overlay(u32 himl, i32 image, i32 overlay);
    [[nodiscard]] i32 overlay_image(u32 himl, i32 overlay) const;
    /// ImageList_Duplicate.
    [[nodiscard]] u32 duplicate(u32 himl);
    /// ImageList_Copy within one list (ILCF_MOVE 0 / ILCF_SWAP 1).
    bool copy(u32 dst, i32 idst, u32 src, i32 isrc, u32 flags);
    /// A snapshot of image @p index.
    [[nodiscard]] std::optional<ImageListImage> image(u32 himl, i32 index, i32* cx = nullptr,
                                                      i32* cy = nullptr) const;
    [[nodiscard]] std::optional<ImageListData> snapshot(u32 himl) const;
    [[nodiscard]] u64 generation(u32 himl) const;

    /// Display pixels (straight RGBA) of image @p index as the list draws it
    /// with ILD_TRANSPARENT: masked pixels clear, alpha kept.
    [[nodiscard]] bool display_rgba(u32 himl, i32 index, std::vector<u8>& rgba, i32& cx,
                                    i32& cy) const;

private:
    mutable std::mutex m_mutex;
    std::unordered_map<u32, ImageListData> m_lists;
    u32 m_next = 0x00A10010u;
};

/// The pixel a list draws at one image position for an ILD_* style over
/// destination @p dst (0x00BBGGRR-free RGBA bytes), given the background
/// colour in effect (CLR_NONE = transparent) and the blend colour
/// (COLOR_HIGHLIGHT) for ILD_BLEND25/50 at device pixel (@p dx, @p dy).
/// Returns false when the destination is left alone.
[[nodiscard]] bool image_list_compose_pixel(const ImageListImage& image, usize pixel, u32 style,
                                            u32 bk_color, u32 blend_rgb, i32 dx, i32 dy,
                                            u8 dst[4]);

} // namespace vitreo::winapi::comctl32
