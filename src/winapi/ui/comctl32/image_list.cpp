/// @file image_list.cpp
/// @brief comctl32 image list model (see image_list.hpp).

#include "winapi/ui/comctl32/image_list.hpp"

#include <algorithm>

namespace vitreo::winapi::inline comctl32 {

namespace {

ImageListImage cut_image(i32 cx, i32 cy, u32 flags, i32 width, i32 height, i32 column,
                         std::span<const u8> rgba, std::span<const u8> mask, bool alpha) {
    ImageListImage out;
    out.rgba.assign(static_cast<usize>(cx) * cy * 4, 0);
    out.mask.assign(static_cast<usize>(cx) * cy, 0);
    out.alpha = alpha;
    for (i32 y = 0; y < cy && y < height; ++y) {
        for (i32 x = 0; x < cx; ++x) {
            const i32 sx = column * cx + x;
            if (sx >= width) continue;
            const usize s = static_cast<usize>(y) * width + sx;
            const usize d = static_cast<usize>(y) * cx + x;
            for (int c = 0; c < 4; ++c) out.rgba[d * 4 + c] = rgba[s * 4 + c];
            if (!alpha) out.rgba[d * 4 + 3] = 255;
            if ((flags & ImageListStore::ILC_MASK) && !mask.empty()) out.mask[d] = mask[s] ? 1 : 0;
        }
    }
    return out;
}

ImageListImage blank_image(i32 cx, i32 cy) {
    ImageListImage out;
    out.rgba.assign(static_cast<usize>(std::max(cx, 0)) * std::max(cy, 0) * 4, 0);
    out.mask.assign(static_cast<usize>(std::max(cx, 0)) * std::max(cy, 0), 0);
    return out;
}

} // namespace

u32 ImageListStore::create(i32 cx, i32 cy, u32 flags, i32 initial, i32 grow) {
    if (cx <= 0 || cy <= 0) return 0;
    std::lock_guard lock(m_mutex);
    const u32 handle = m_next;
    m_next += 0x10;
    ImageListData data;
    data.cx = cx; data.cy = cy; data.flags = flags; data.initial = initial; data.grow = grow;
    m_lists.emplace(handle, std::move(data));
    return handle;
}

bool ImageListStore::destroy(u32 himl) {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end()) return false;
    if (!it->second.system) m_lists.erase(it);
    return true;
}

bool ImageListStore::exists(u32 himl) const {
    std::lock_guard lock(m_mutex);
    return m_lists.contains(himl);
}

void ImageListStore::mark_system(u32 himl) {
    std::lock_guard lock(m_mutex);
    if (auto it = m_lists.find(himl); it != m_lists.end()) it->second.system = true;
}

i32 ImageListStore::add_strip(u32 himl, i32 width, i32 height, std::span<const u8> rgba,
                              std::span<const u8> mask, bool alpha) {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end() || width <= 0 || height <= 0) return -1;
    auto& list = it->second;
    if (rgba.size() < static_cast<usize>(width) * height * 4) return -1;
    const i32 images = width / list.cx;
    if (images <= 0) return -1;  // imagelist_probe add_narrow
    const i32 first = static_cast<i32>(list.images.size());
    for (i32 i = 0; i < images; ++i)
        list.images.push_back(cut_image(list.cx, list.cy, list.flags, width, height, i, rgba, mask, alpha));
    ++list.generation;
    return first;
}

bool ImageListStore::replace(u32 himl, i32 index, i32 width, i32 height, std::span<const u8> rgba,
                             std::span<const u8> mask, bool alpha) {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end() || index < 0 || index >= static_cast<i32>(it->second.images.size()) ||
        width <= 0 || height <= 0 || rgba.size() < static_cast<usize>(width) * height * 4)
        return false;
    auto& list = it->second;
    list.images[index] = cut_image(list.cx, list.cy, list.flags, width, height, 0, rgba, mask, alpha);
    ++list.generation;
    return true;
}

i32 ImageListStore::replace_icon(u32 himl, i32 index, u32 width, u32 height,
                                 std::span<const u8> rgba, std::span<const u8> mask, bool alpha) {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end()) return -1;
    auto& list = it->second;
    if (index < -1 || index >= static_cast<i32>(list.images.size())) return -1;
    // Scale to the list's image size (nearest; the icon's own size when equal).
    ImageListImage image = blank_image(list.cx, list.cy);
    image.alpha = alpha;
    for (i32 y = 0; y < list.cy; ++y) {
        for (i32 x = 0; x < list.cx; ++x) {
            const u32 sx = static_cast<u32>((static_cast<u64>(2 * x + 1) * width) / (2 * list.cx));
            const u32 sy = static_cast<u32>((static_cast<u64>(2 * y + 1) * height) / (2 * list.cy));
            const usize s = static_cast<usize>(sy) * width + sx;
            const usize d = static_cast<usize>(y) * list.cx + x;
            if (s * 4 + 3 < rgba.size())
                for (int c = 0; c < 4; ++c) image.rgba[d * 4 + c] = rgba[s * 4 + c];
            if (!alpha) image.rgba[d * 4 + 3] = 255;
            const bool transparent = s < mask.size() && mask[s] != 0;
            // An icon is always drawn through its mask; a list without
            // ILC_MASK keeps the colour only, with masked pixels black.
            if (list.flags & ILC_MASK) image.mask[d] = transparent ? 1 : 0;
            if (transparent && !alpha) image.rgba[d * 4] = image.rgba[d * 4 + 1] = image.rgba[d * 4 + 2] = 0;
        }
    }
    ++list.generation;
    if (index == -1) {
        list.images.push_back(std::move(image));
        return static_cast<i32>(list.images.size()) - 1;
    }
    list.images[index] = std::move(image);
    return index;
}

bool ImageListStore::remove(u32 himl, i32 index) {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end()) return false;
    auto& list = it->second;
    ++list.generation;
    if (index == -1) { list.images.clear(); return true; }
    if (index < 0 || index >= static_cast<i32>(list.images.size())) return false;
    list.images.erase(list.images.begin() + index);
    return true;
}

bool ImageListStore::set_image_count(u32 himl, u32 count) {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end()) return false;
    auto& list = it->second;
    list.images.resize(count, blank_image(list.cx, list.cy));
    ++list.generation;
    return true;
}

bool ImageListStore::set_icon_size(u32 himl, i32 cx, i32 cy) {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end()) return false;
    // imagelist_probe seticonsize_zero: no validation, every image removed.
    it->second.cx = cx; it->second.cy = cy;
    it->second.images.clear();
    ++it->second.generation;
    return true;
}

bool ImageListStore::icon_size(u32 himl, i32& cx, i32& cy) const {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end()) return false;
    cx = it->second.cx; cy = it->second.cy;
    return true;
}

i32 ImageListStore::count(u32 himl) const {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    return it == m_lists.end() ? 0 : static_cast<i32>(it->second.images.size());
}

u32 ImageListStore::set_bk_color(u32 himl, u32 color) {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end()) return CLR_NONE;
    const u32 previous = it->second.bk_color;
    it->second.bk_color = color;
    ++it->second.generation;
    return previous;
}

u32 ImageListStore::bk_color(u32 himl) const {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    return it == m_lists.end() ? CLR_NONE : it->second.bk_color;
}

bool ImageListStore::set_overlay(u32 himl, i32 image, i32 overlay) {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end() || overlay < 1 || overlay > 15) return false;
    it->second.overlays[overlay - 1] = image;
    ++it->second.generation;
    return true;
}

i32 ImageListStore::overlay_image(u32 himl, i32 overlay) const {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end() || overlay < 1 || overlay > 15) return -1;
    return it->second.overlays[overlay - 1];
}

u32 ImageListStore::duplicate(u32 himl) {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end()) return 0;
    ImageListData copy = it->second;
    copy.system = false;
    const u32 handle = m_next;
    m_next += 0x10;
    m_lists.emplace(handle, std::move(copy));
    return handle;
}

bool ImageListStore::copy(u32 dst, i32 idst, u32 src, i32 isrc, u32 flags) {
    std::lock_guard lock(m_mutex);
    // imagelist_probe copy_other: only within one list.
    if (dst != src) return false;
    auto it = m_lists.find(dst);
    if (it == m_lists.end()) return false;
    auto& images = it->second.images;
    const i32 n = static_cast<i32>(images.size());
    if (idst < 0 || idst >= n || isrc < 0 || isrc >= n) return false;
    if (flags & 1u) std::swap(images[idst], images[isrc]);  // ILCF_SWAP
    else images[idst] = images[isrc];                       // ILCF_MOVE
    ++it->second.generation;
    return true;
}

std::optional<ImageListImage> ImageListStore::image(u32 himl, i32 index, i32* cx, i32* cy) const {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end() || index < 0 || index >= static_cast<i32>(it->second.images.size()))
        return std::nullopt;
    if (cx) *cx = it->second.cx;
    if (cy) *cy = it->second.cy;
    return it->second.images[index];
}

std::optional<ImageListData> ImageListStore::snapshot(u32 himl) const {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    if (it == m_lists.end()) return std::nullopt;
    return it->second;
}

u64 ImageListStore::generation(u32 himl) const {
    std::lock_guard lock(m_mutex);
    auto it = m_lists.find(himl);
    return it == m_lists.end() ? 0 : it->second.generation;
}

bool ImageListStore::display_rgba(u32 himl, i32 index, std::vector<u8>& rgba, i32& cx,
                                  i32& cy) const {
    auto img = image(himl, index, &cx, &cy);
    if (!img) return false;
    rgba = img->rgba;
    const usize n = static_cast<usize>(cx) * cy;
    for (usize i = 0; i < n; ++i) {
        if (!img->alpha) rgba[i * 4 + 3] = img->mask[i] ? 0 : 255;
    }
    return true;
}

bool image_list_compose_pixel(const ImageListImage& image, usize pixel, u32 style, u32 bk_color,
                              u32 blend_rgb, i32 dx, i32 dy, u8 dst[4]) {
    constexpr u32 ILD_TRANSPARENT = 0x1, ILD_BLEND25 = 0x2, ILD_BLEND50 = 0x4, ILD_MASK = 0x10,
                  ILD_IMAGE = 0x20;
    const u8* src = image.rgba.data() + pixel * 4;
    const bool masked = image.mask[pixel] != 0;
    if (style & ILD_MASK) {
        // imagelist_probe draw_mask: the mask ANDed onto the destination.
        if (!masked) { dst[0] = dst[1] = dst[2] = 0; return true; }
        return false;
    }
    if (style & ILD_IMAGE) {
        dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2];
        return true;
    }
    u8 out[3] = {src[0], src[1], src[2]};
    if (image.alpha) {
        // An alpha image is blended over the background colour when one is
        // in effect (ILD_NORMAL with a colour, not CLR_NONE), else over the
        // destination (imagelist_probe alpha_bkblack_normal,
        // alpha_drawex_blue_normal, alphaicon_bk*: over the colour;
        // alpha_bkblack_transparent, alpha_draw_normal: over the destination).
        // Apps recover an icon's alpha by drawing it on black and on white.
        const u32 a = src[3];
        const bool over_bk = !(style & ILD_TRANSPARENT) && bk_color != ImageListStore::CLR_NONE;
        u8 under[3] = {dst[0], dst[1], dst[2]};
        if (over_bk) {
            under[0] = static_cast<u8>(bk_color & 0xFF);
            under[1] = static_cast<u8>((bk_color >> 8) & 0xFF);
            under[2] = static_cast<u8>((bk_color >> 16) & 0xFF);
        }
        if (a == 0 && !over_bk) return false;
        for (int c = 0; c < 3; ++c)
            out[c] = static_cast<u8>((src[c] * a + under[c] * (255 - a) + 127) / 255);
    } else if (masked) {
        if ((style & ILD_TRANSPARENT) || bk_color == ImageListStore::CLR_NONE) return false;
        dst[0] = static_cast<u8>(bk_color & 0xFF);
        dst[1] = static_cast<u8>((bk_color >> 8) & 0xFF);
        dst[2] = static_cast<u8>((bk_color >> 16) & 0xFF);
        return true;
    }
    // ILD_BLEND50 / ILD_BLEND25 dither the blend colour over the image
    // (imagelist_probe draw_blend50 / draw_blend25 at an odd/odd pixel).
    const bool blend50 = (style & ILD_BLEND50) && ((dx + dy) & 1) == 0;
    const bool blend25 = !(style & ILD_BLEND50) && (style & ILD_BLEND25) && (dx & 1) == 0 && (dy & 1) == 0;
    if (blend50 || blend25) {
        out[0] = static_cast<u8>(blend_rgb & 0xFF);
        out[1] = static_cast<u8>((blend_rgb >> 8) & 0xFF);
        out[2] = static_cast<u8>((blend_rgb >> 16) & 0xFF);
    }
    dst[0] = out[0]; dst[1] = out[1]; dst[2] = out[2];
    return true;
}

} // namespace vitreo::winapi::comctl32
