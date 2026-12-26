/// @file image_list_exports.cpp
/// @brief comctl32 ImageList_* exports over ImageListStore.
///
/// Learn "Image Lists" reference (commctrl.h); behaviour Learn leaves open is
/// measured by tools/oracle_probe/imagelist_probe (both bitnesses identical).

#include "winapi/ui/comctl32/comctl32.hpp"
#include "winapi/ui/comctl32/image_list.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/user32/resources/icon_planes.hpp"
#include "winapi/user32/resources/resources.hpp"

#include <algorithm>
#include <cstdio>
#include <mutex>

namespace vitreo::winapi::inline comctl32 {

namespace {

constexpr u32 ILC_COLORMASK = 0x00FE, ILC_COLOR32 = 0x0020;
constexpr u32 ILD_OVERLAYMASK = 0x0F00, ILD_ROP = 0x0040, ILD_SCALE = 0x2000,
              ILD_DPISCALE = 0x4000, ILD_PRESERVEALPHA = 0x1000, ILD_ASYNC = 0x8000;
constexpr u32 ERROR_INVALID_CURSOR_HANDLE = 1402;
constexpr u32 COLOR_HIGHLIGHT = 13;

void unimplemented_once(std::once_flag& once, const char* what) {
    std::call_once(once, [what] { std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!%s\n", what); });
}

u64 sret(i32 v) { return static_cast<u64>(static_cast<i64>(v)); }

} // namespace

// ---------------------------------------------------------------------------
// Pixel sources
// ---------------------------------------------------------------------------

bool ComCtl32Manager::bitmap_pixels(u32 hbm, i32& width, i32& height, std::vector<u8>& rgba,
                                    bool& alpha) {
    if (m_gdi == nullptr || hbm == 0) return false;
    GdiManager::BitmapRgbaCopy copy;
    if (!m_gdi->copy_bitmap_rgba(hbm, copy) || copy.width <= 0 || copy.height <= 0) return false;
    width = copy.width;
    height = copy.height;
    rgba = std::move(copy.rgba);
    alpha = false;
    if (copy.bpp == 32) {
        for (usize i = 3; i < rgba.size(); i += 4) if (rgba[i] != 0 && rgba[i] != 255) { alpha = true; break; }
        if (!alpha) {
            // An all-zero alpha byte is a plain 32bpp image, all 255 is opaque.
            bool any = false;
            for (usize i = 3; i < rgba.size(); i += 4) if (rgba[i] != 0) { any = true; break; }
            bool all_zero = !any;
            if (!all_zero) {
                bool mixed = false;
                for (usize i = 3; i < rgba.size(); i += 4) if (rgba[i] == 0) { mixed = true; break; }
                alpha = mixed;
            }
        }
    }
    return true;
}

bool ComCtl32Manager::blacken_bitmap_pixels(u32 hbm, const std::vector<u8>& mask, i32 width,
                                            i32 height) {
    // ImageList_AddMasked changes the caller's bitmap: every key-coloured
    // pixel becomes black (Learn; imagelist_probe strip_bitmap_after).
    if (m_gdi == nullptr) return false;
    const auto dc = m_gdi->create_compatible_dc(0);
    if (dc == 0) return false;
    const auto old = m_gdi->select_object(dc, hbm);
    const bool ok = m_gdi->with_device_surface(dc, [&](GdiManager::DeviceSurface& s) {
        for (i32 y = 0; y < height && y < s.height; ++y)
            for (i32 x = 0; x < width && x < s.width; ++x)
                if (mask[static_cast<usize>(y) * width + x]) {
                    u8* p = s.rgba + (static_cast<usize>(y) * s.width + x) * 4;
                    p[0] = p[1] = p[2] = 0;
                }
    });
    if (old != 0) (void)m_gdi->select_object(dc, old);
    (void)m_gdi->delete_dc(dc);
    return ok;
}

i32 ComCtl32Manager::image_list_add_bitmap(u32 himl, u32 hbm, u32 hbm_mask) {
    if (!m_image_store.exists(himl)) return -1;
    i32 w = 0, h = 0;
    std::vector<u8> rgba;
    bool alpha = false;
    if (!bitmap_pixels(hbm, w, h, rgba, alpha)) return -1;
    std::vector<u8> mask;
    if (hbm_mask != 0) {
        i32 mw = 0, mh = 0;
        std::vector<u8> mrgba;
        bool ma = false;
        if (bitmap_pixels(hbm_mask, mw, mh, mrgba, ma)) {
            mask.assign(static_cast<usize>(w) * h, 0);
            for (i32 y = 0; y < h && y < mh; ++y)
                for (i32 x = 0; x < w && x < mw; ++x)
                    mask[static_cast<usize>(y) * w + x] = mrgba[(static_cast<usize>(y) * mw + x) * 4] > 127 ? 1 : 0;
        }
    }
    const auto data = m_image_store.snapshot(himl);
    const bool keep_alpha = alpha && data && (data->flags & ILC_COLORMASK) == ILC_COLOR32;
    return m_image_store.add_strip(himl, w, h, rgba, mask, keep_alpha);
}

i32 ComCtl32Manager::image_list_add_masked(u32 himl, u32 hbm, u32 key) {
    if (!m_image_store.exists(himl)) return -1;
    i32 w = 0, h = 0;
    std::vector<u8> rgba;
    bool alpha = false;
    if (!bitmap_pixels(hbm, w, h, rgba, alpha)) return -1;
    if (key == ImageListStore::CLR_DEFAULT && !rgba.empty())  // upper-left pixel
        key = rgba[0] | (rgba[1] << 8) | (rgba[2] << 16);
    std::vector<u8> mask(static_cast<usize>(w) * h, 0);
    bool any = false;
    if (key != ImageListStore::CLR_NONE) {
        for (usize i = 0; i < mask.size(); ++i) {
            const u8* p = rgba.data() + i * 4;
            if (p[0] == (key & 0xFF) && p[1] == ((key >> 8) & 0xFF) && p[2] == ((key >> 16) & 0xFF)) {
                mask[i] = 1;
                rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = 0;
                any = true;
            }
        }
    }
    if (any) (void)blacken_bitmap_pixels(hbm, mask, w, h);
    const auto data = m_image_store.snapshot(himl);
    const bool keep_alpha = alpha && data && (data->flags & ILC_COLORMASK) == ILC_COLOR32;
    return m_image_store.add_strip(himl, w, h, rgba, mask, keep_alpha);
}

i32 ComCtl32Manager::image_list_replace_icon(u32 himl, i32 index, u32 hicon) {
    if (!m_image_store.exists(himl)) return -1;
    if (m_resource_mgr == nullptr || hicon == 0) {
        set_last_error(ERROR_INVALID_CURSOR_HANDLE);
        return -1;
    }
    const auto planes = m_resource_mgr->icon_planes(hicon);
    if (!planes || !planes->valid()) {
        set_last_error(ERROR_INVALID_CURSOR_HANDLE);
        return -1;
    }
    const std::vector<u8> rgba = icon_display_rgba(*planes);
    std::vector<u8> mask(planes->mask.begin(),
                         planes->mask.begin() + std::min<usize>(planes->mask.size(),
                                                                static_cast<usize>(planes->width) * planes->height));
    return m_image_store.replace_icon(himl, index, planes->width, planes->height, rgba, mask,
                                      planes->has_alpha());
}

u32 ComCtl32Manager::image_list_get_icon(u32 himl, i32 index, u32 flags) {
    i32 cx = 0, cy = 0;
    auto image = m_image_store.image(himl, index, &cx, &cy);
    if (!image || m_resource_mgr == nullptr || cx <= 0 || cy <= 0) return 0;
    if (flags & ~(ILD_OVERLAYMASK | 0x1u /*ILD_TRANSPARENT*/)) {
        static std::once_flag once;
        unimplemented_once(once, "ImageList_GetIcon: ILD_BLEND25/BLEND50/MASK/IMAGE flags (the icon "
                                 "is the plain image and its overlay)");
    }
    IconPlanes planes;
    planes.is_icon = true;
    planes.width = static_cast<u32>(cx);
    planes.height = static_cast<u32>(cy);
    planes.color = image->rgba;
    planes.mask = image->mask;
    const usize n = static_cast<usize>(cx) * cy;
    if (!image->alpha) {
        // A masked image becomes an alpha icon so an overlay can sit on it.
        for (usize i = 0; i < n && i < planes.mask.size(); ++i) planes.color[i * 4 + 3] = planes.mask[i] ? 0 : 255;
    }
    // INDEXTOOVERLAYMASK(n): the overlay image registered with
    // ImageList_SetOverlayImage, composited over the image (Learn
    // ImageList_GetIcon / ImageList_Draw ILD_OVERLAYMASK).
    if (const u32 ov = (flags & ILD_OVERLAYMASK) >> 8; ov != 0) {
        const i32 oi = m_image_store.overlay_image(himl, static_cast<i32>(ov));
        if (auto overlay = oi >= 0 ? m_image_store.image(himl, oi) : std::nullopt) {
            for (usize i = 0; i < n && i * 4 + 3 < overlay->rgba.size(); ++i) {
                const u8* o = overlay->rgba.data() + i * 4;
                const u32 oa = overlay->alpha ? o[3] : (overlay->mask[i] ? 0u : 255u);
                if (oa == 0) continue;
                u8* d = planes.color.data() + i * 4;
                const u32 da = d[3];
                const u32 out_a = oa + da * (255 - oa) / 255;
                for (int c = 0; c < 3; ++c)
                    d[c] = static_cast<u8>(out_a ? (o[c] * oa + d[c] * da * (255 - oa) / 255) / out_a : 0);
                d[3] = static_cast<u8>(out_a);
                if (i < planes.mask.size()) planes.mask[i] = 0;
            }
        }
    }
    const bool any_alpha = image->alpha || (flags & ILD_OVERLAYMASK) != 0;
    if (!any_alpha) for (usize i = 3; i < planes.color.size(); i += 4) planes.color[i] = 0;
    return m_resource_mgr->create_icon_object(std::move(planes));
}

bool ComCtl32Manager::image_list_draw(u32 himl, i32 index, u32 hdc, i32 x, i32 y, i32 dx, i32 dy,
                                      u32 bk, u32 fg, u32 style) {
    i32 cx = 0, cy = 0;
    auto image = m_image_store.image(himl, index, &cx, &cy);
    if (!image || m_gdi == nullptr) return false;
    VITREO_TRACE("[comctl32] ImageList_Draw himl=0x%x i=%d hdc=0x%x at %d,%d style=0x%x bk=0x%x alpha=%d\n",
                 himl, index, hdc, x, y, style, bk, image->alpha ? 1 : 0);
    if (style & (ILD_ROP | ILD_SCALE | ILD_DPISCALE | ILD_ASYNC)) {
        static std::once_flag once;
        unimplemented_once(once, "ImageList_DrawIndirect: ILD_ROP/ILD_SCALE/ILD_DPISCALE/ILD_ASYNC "
                                 "(drawn as a plain image)");
    }
    (void)ILD_PRESERVEALPHA;
    if (bk == ImageListStore::CLR_DEFAULT) bk = m_image_store.bk_color(himl);
    u32 blend = fg;
    if (fg == ImageListStore::CLR_DEFAULT || fg == ImageListStore::CLR_NONE)
        blend = m_sys_color ? m_sys_color(COLOR_HIGHLIGHT) : 0x00D77800u;
    const i32 w = dx > 0 ? std::min(dx, cx) : cx;
    const i32 h = dy > 0 ? std::min(dy, cy) : cy;
    std::optional<ImageListImage> overlay;
    if (const u32 ov = (style & ILD_OVERLAYMASK) >> 8; ov != 0) {
        const i32 oi = m_image_store.overlay_image(himl, static_cast<i32>(ov));
        if (oi >= 0) overlay = m_image_store.image(himl, oi);
    }
    const bool drawn = m_gdi->with_device_surface(hdc, [&](GdiManager::DeviceSurface& s) {
        auto clipped = [&](i32 px, i32 py) {
            if (px < 0 || py < 0 || px >= s.width || py >= s.height) return true;
            if (s.clip == nullptr || !s.clip->valid) return false;
            for (const auto& r : s.clip->parts())
                if (px >= r[0] && px < r[2] && py >= r[1] && py < r[3]) return false;
            return true;
        };
        auto paint = [&](const ImageListImage& img, u32 st, u32 back) {
            for (i32 j = 0; j < h; ++j) {
                for (i32 i = 0; i < w; ++i) {
                    const double lx = x + i, ly = y + j;
                    const i32 px = static_cast<i32>(s.xform[0] * lx + s.xform[2] * ly + s.xform[4]);
                    const i32 py = static_cast<i32>(s.xform[1] * lx + s.xform[3] * ly + s.xform[5]);
                    if (clipped(px, py)) continue;
                    u8* d = s.rgba + (static_cast<usize>(py) * s.width + px) * 4;
                    if (image_list_compose_pixel(img, static_cast<usize>(j) * cx + i, st, back, blend,
                                                 px, py, d))
                        d[3] = s.alpha;
                }
            }
        };
        paint(*image, style, bk);
        if (overlay) paint(*overlay, (style & ~ILD_OVERLAYMASK) | 0x1u, ImageListStore::CLR_NONE);
    });
    return drawn;
}

u32 ComCtl32Manager::image_list_info_bitmaps(u32 himl, u32& mask_bitmap) {
    // The list's own bitmaps (Learn IMAGEINFO: "the application must not
    // delete them"): one column of images, rcImage at (0, i*cy)
    // (imagelist_probe getimageinfo1 rect=0,4,4,8 for cy 4).
    mask_bitmap = 0;
    auto data = m_image_store.snapshot(himl);
    if (!data || m_gdi == nullptr) return 0;
    std::lock_guard lock(m_info_mutex);
    auto& cached = m_info_bitmaps[himl];
    if (cached.image != 0 && cached.generation == data->generation) {
        mask_bitmap = cached.mask;
        return cached.image;
    }
    if (cached.image) (void)m_gdi->delete_object(cached.image);
    if (cached.mask) (void)m_gdi->delete_object(cached.mask);
    const i32 rows = std::max<i32>(1, static_cast<i32>(data->images.size()));
    std::vector<u8> rgba(static_cast<usize>(data->cx) * data->cy * rows * 4, 0);
    std::vector<u8> mask(static_cast<usize>(data->cx) * data->cy * rows, 0);
    for (usize i = 0; i < data->images.size(); ++i) {
        const auto& img = data->images[i];
        std::copy(img.rgba.begin(), img.rgba.end(), rgba.begin() + static_cast<std::ptrdiff_t>(i * img.rgba.size()));
        std::copy(img.mask.begin(), img.mask.end(), mask.begin() + static_cast<std::ptrdiff_t>(i * img.mask.size()));
    }
    cached.image = m_gdi->create_bitmap_from_rgba(data->cx, data->cy * rows, rgba);
    cached.mask = (data->flags & ImageListStore::ILC_MASK)
        ? m_gdi->create_mono_bitmap(data->cx, data->cy * rows, mask) : 0;
    cached.generation = data->generation;
    mask_bitmap = cached.mask;
    return cached.image;
}

// ---------------------------------------------------------------------------
// Exports
// ---------------------------------------------------------------------------

void ComCtl32Manager::impl_ImageList_Create(Marshaler& m) {
    // Learn ImageList_Create; cx/cy <= 0 -> NULL, last error untouched
    // (imagelist_probe create_cx0 / create_neg).
    const u32 handle = m_image_store.create(static_cast<i32>(m.arg32(0)), static_cast<i32>(m.arg32(1)),
                                            m.arg32(2), static_cast<i32>(m.arg32(3)),
                                            static_cast<i32>(m.arg32(4)));
    VITREO_TRACE("[comctl32] ImageList_Create cx=%d cy=%d flags=0x%x -> 0x%x\n",
                 static_cast<i32>(m.arg32(0)), static_cast<i32>(m.arg32(1)), m.arg32(2), handle);
    m.set_return(handle);
}

void ComCtl32Manager::impl_ImageList_Destroy(Marshaler& m) {
    const u32 himl = static_cast<u32>(m.arg(0));
    const bool ok = m_image_store.destroy(himl);
    if (ok && !m_image_store.exists(himl)) {
        std::lock_guard lock(m_info_mutex);
        if (auto it = m_info_bitmaps.find(himl); it != m_info_bitmaps.end()) {
            if (m_gdi && it->second.image) (void)m_gdi->delete_object(it->second.image);
            if (m_gdi && it->second.mask) (void)m_gdi->delete_object(it->second.mask);
            m_info_bitmaps.erase(it);
        }
    }
    m.set_return(ok ? 1u : 0u);
}

void ComCtl32Manager::impl_ImageList_Add(Marshaler& m) {
    m.set_return(sret(image_list_add_bitmap(static_cast<u32>(m.arg(0)), static_cast<u32>(m.arg(1)),
                                            static_cast<u32>(m.arg(2)))));
}

void ComCtl32Manager::impl_ImageList_AddMasked(Marshaler& m) {
    m.set_return(sret(image_list_add_masked(static_cast<u32>(m.arg(0)), static_cast<u32>(m.arg(1)),
                                            m.arg32(2))));
}

void ComCtl32Manager::impl_ImageList_Replace(Marshaler& m) {
    const u32 himl = static_cast<u32>(m.arg(0));
    const i32 index = static_cast<i32>(m.arg32(1));
    i32 w = 0, h = 0;
    std::vector<u8> rgba;
    bool alpha = false;
    bool ok = false;
    if (index >= 0 && index < m_image_store.count(himl) &&
        bitmap_pixels(static_cast<u32>(m.arg(2)), w, h, rgba, alpha)) {
        std::vector<u8> mask;
        i32 mw = 0, mh = 0;
        std::vector<u8> mrgba;
        bool ma = false;
        if (m.arg(3) != 0 && bitmap_pixels(static_cast<u32>(m.arg(3)), mw, mh, mrgba, ma)) {
            mask.assign(static_cast<usize>(w) * h, 0);
            for (i32 y = 0; y < h && y < mh; ++y)
                for (i32 x = 0; x < w && x < mw; ++x)
                    mask[static_cast<usize>(y) * w + x] = mrgba[(static_cast<usize>(y) * mw + x) * 4] > 127;
        }
        const auto data = m_image_store.snapshot(himl);
        ok = m_image_store.replace(himl, index, w, h, rgba, mask,
                                   alpha && data && (data->flags & ILC_COLORMASK) == ILC_COLOR32);
    }
    m.set_return(ok ? 1u : 0u);
}

void ComCtl32Manager::impl_ImageList_ReplaceIcon(Marshaler& m) {
    m.set_return(sret(image_list_replace_icon(static_cast<u32>(m.arg(0)), static_cast<i32>(m.arg32(1)),
                                              static_cast<u32>(m.arg(2)))));
}

void ComCtl32Manager::impl_ImageList_Remove(Marshaler& m) {
    m.set_return(m_image_store.remove(static_cast<u32>(m.arg(0)), static_cast<i32>(m.arg32(1))) ? 1u : 0u);
}

void ComCtl32Manager::impl_ImageList_GetImageCount(Marshaler& m) {
    m.set_return(sret(m_image_store.count(static_cast<u32>(m.arg(0)))));
}

void ComCtl32Manager::impl_ImageList_SetImageCount(Marshaler& m) {
    m.set_return(m_image_store.set_image_count(static_cast<u32>(m.arg(0)), m.arg32(1)) ? 1u : 0u);
}

void ComCtl32Manager::impl_ImageList_GetIconSize(Marshaler& m) {
    i32 cx = 0, cy = 0;
    const GuestAddr pcx = m.arg_ptr(1), pcy = m.arg_ptr(2);
    if (!m_image_store.icon_size(static_cast<u32>(m.arg(0)), cx, cy) || pcx == 0 || pcy == 0) {
        m.set_return(0u);
        return;
    }
    (void)m.write_u32(pcx, static_cast<u32>(cx));
    (void)m.write_u32(pcy, static_cast<u32>(cy));
    m.set_return(1u);
}

void ComCtl32Manager::impl_ImageList_SetIconSize(Marshaler& m) {
    m.set_return(m_image_store.set_icon_size(static_cast<u32>(m.arg(0)), static_cast<i32>(m.arg32(1)),
                                             static_cast<i32>(m.arg32(2))) ? 1u : 0u);
}

void ComCtl32Manager::impl_ImageList_SetBkColor(Marshaler& m) {
    m.set_return(m_image_store.set_bk_color(static_cast<u32>(m.arg(0)), m.arg32(1)));
}

void ComCtl32Manager::impl_ImageList_GetBkColor(Marshaler& m) {
    m.set_return(m_image_store.bk_color(static_cast<u32>(m.arg(0))));
}

void ComCtl32Manager::impl_ImageList_SetOverlayImage(Marshaler& m) {
    m.set_return(m_image_store.set_overlay(static_cast<u32>(m.arg(0)), static_cast<i32>(m.arg32(1)),
                                           static_cast<i32>(m.arg32(2))) ? 1u : 0u);
}

void ComCtl32Manager::impl_ImageList_Duplicate(Marshaler& m) {
    m.set_return(m_image_store.duplicate(static_cast<u32>(m.arg(0))));
}

void ComCtl32Manager::impl_ImageList_Copy(Marshaler& m) {
    m.set_return(m_image_store.copy(static_cast<u32>(m.arg(0)), static_cast<i32>(m.arg32(1)),
                                    static_cast<u32>(m.arg(2)), static_cast<i32>(m.arg32(3)),
                                    m.arg32(4)) ? 1u : 0u);
}

void ComCtl32Manager::impl_ImageList_Merge(Marshaler& m) {
    // Learn ImageList_Merge: a new list holding image i2 of himl2 drawn
    // transparently over image i1 of himl1, offset by (dx, dy); its size is
    // the union of the two placed images.
    const u32 l1 = static_cast<u32>(m.arg(0)), l2 = static_cast<u32>(m.arg(2));
    i32 c1x = 0, c1y = 0, c2x = 0, c2y = 0;
    auto a = m_image_store.image(l1, static_cast<i32>(m.arg32(1)), &c1x, &c1y);
    auto b = m_image_store.image(l2, static_cast<i32>(m.arg32(3)), &c2x, &c2y);
    const i32 dx = static_cast<i32>(m.arg32(4)), dy = static_cast<i32>(m.arg32(5));
    if (!a || !b) { m.set_return(0u); return; }
    const i32 left = std::min(0, dx), top = std::min(0, dy);
    const i32 w = std::max(c1x, dx + c2x) - left, h = std::max(c1y, dy + c2y) - top;
    const auto d1 = m_image_store.snapshot(l1);
    const u32 out = m_image_store.create(w, h, d1 ? d1->flags | ImageListStore::ILC_MASK : 0x21u, 1, 1);
    std::vector<u8> rgba(static_cast<usize>(w) * h * 4, 0), mask(static_cast<usize>(w) * h, 1);
    auto put_image = [&](const ImageListImage& img, i32 icx, i32 icy, i32 ox, i32 oy) {
        for (i32 y = 0; y < icy; ++y) for (i32 x = 0; x < icx; ++x) {
            const usize s = static_cast<usize>(y) * icx + x;
            const usize d = static_cast<usize>(y + oy - top) * w + (x + ox - left);
            const bool clear = img.alpha ? img.rgba[s * 4 + 3] == 0 : img.mask[s] != 0;
            if (clear) continue;
            for (int c = 0; c < 4; ++c) rgba[d * 4 + c] = img.rgba[s * 4 + c];
            mask[d] = 0;
        }
    };
    put_image(*a, c1x, c1y, 0, 0);
    put_image(*b, c2x, c2y, dx, dy);
    (void)m_image_store.add_strip(out, w, h, rgba, mask, a->alpha || b->alpha);
    m.set_return(out);
}

void ComCtl32Manager::impl_ImageList_GetImageInfo(Marshaler& m) {
    const u32 himl = static_cast<u32>(m.arg(0));
    const i32 index = static_cast<i32>(m.arg32(1));
    const GuestAddr info = m.arg_ptr(2);
    i32 cx = 0, cy = 0;
    if (info == 0 || index < 0 || index >= m_image_store.count(himl) ||
        !m_image_store.icon_size(himl, cx, cy)) {
        m.set_return(0u);
        return;
    }
    u32 mask = 0;
    const u32 image = image_list_info_bitmaps(himl, mask);
    // IMAGEINFO {HBITMAP hbmImage; HBITMAP hbmMask; int Unused1; int Unused2; RECT rcImage;}
    const u32 p = m.cpu_is_64bit() ? 8u : 4u;
    (void)m.write_ptr(info, image);
    (void)m.write_ptr(info + p, mask);
    const GuestAddr rc = info + 2 * p + 8;
    (void)m.write_u32(rc, 0);
    (void)m.write_u32(rc + 4, static_cast<u32>(index * cy));
    (void)m.write_u32(rc + 8, static_cast<u32>(cx));
    (void)m.write_u32(rc + 12, static_cast<u32>((index + 1) * cy));
    m.set_return(1u);
}

void ComCtl32Manager::impl_ImageList_GetIcon(Marshaler& m) {
    m.set_return(image_list_get_icon(static_cast<u32>(m.arg(0)), static_cast<i32>(m.arg32(1)), m.arg32(2)));
}

void ComCtl32Manager::impl_ImageList_Draw(Marshaler& m) {
    const bool ok = image_list_draw(static_cast<u32>(m.arg(0)), static_cast<i32>(m.arg32(1)),
                                    static_cast<u32>(m.arg(2)), static_cast<i32>(m.arg32(3)),
                                    static_cast<i32>(m.arg32(4)), 0, 0, ImageListStore::CLR_DEFAULT,
                                    ImageListStore::CLR_DEFAULT, m.arg32(5));
    m.set_return(ok ? 1u : 0u);
}

void ComCtl32Manager::impl_ImageList_DrawEx(Marshaler& m) {
    const bool ok = image_list_draw(static_cast<u32>(m.arg(0)), static_cast<i32>(m.arg32(1)),
                                    static_cast<u32>(m.arg(2)), static_cast<i32>(m.arg32(3)),
                                    static_cast<i32>(m.arg32(4)), static_cast<i32>(m.arg32(5)),
                                    static_cast<i32>(m.arg32(6)), m.arg32(7), m.arg32(8), m.arg32(9));
    m.set_return(ok ? 1u : 0u);
}

void ComCtl32Manager::impl_ImageList_DrawIndirect(Marshaler& m) {
    // IMAGELISTDRAWPARAMS: cbSize, himl, i, hdcDst, x, y, cx, cy, xBitmap,
    // yBitmap, rgbBk, rgbFg, fStyle, dwRop, fState, Frame, crEffect.
    const GuestAddr p = m.arg_ptr(0);
    if (p == 0) { m.set_return(0u); return; }
    const bool x64 = m.cpu_is_64bit();
    const u32 cb = m.read_u32(p).value_or(0);
    const u32 old_size = x64 ? 72u : 56u;  // through dwRop (IMAGELISTDRAWPARAMS_V3_SIZE)
    if (cb < old_size) { m.set_return(0u); return; }
    const u32 ps = x64 ? 8u : 4u;
    const u32 himl = static_cast<u32>(m.read_ptr(p + ps).value_or(0));
    const GuestAddr ints = p + 2 * ps;  // i (int), then hdcDst (pointer)
    const i32 index = static_cast<i32>(m.read_u32(ints).value_or(0));
    const GuestAddr hdc_at = x64 ? p + 24 : p + 12;
    const u32 hdc = static_cast<u32>(m.read_ptr(hdc_at).value_or(0));
    const GuestAddr q = hdc_at + ps;
    auto rd = [&](u32 off) { return m.read_u32(q + off).value_or(0); };
    const i32 x = static_cast<i32>(rd(0)), y = static_cast<i32>(rd(4));
    const i32 cx = static_cast<i32>(rd(8)), cy = static_cast<i32>(rd(12));
    const i32 xb = static_cast<i32>(rd(16)), yb = static_cast<i32>(rd(20));
    const u32 bk = rd(24), fg = rd(28), style = rd(32);
    if (xb != 0 || yb != 0 || (cb > old_size && rd(40) != 0)) {
        static std::once_flag once;
        unimplemented_once(once, "ImageList_DrawIndirect: xBitmap/yBitmap source offset and fState "
                                 "effects (drawn from the image origin, no effect)");
    }
    m.set_return(image_list_draw(himl, index, hdc, x, y, cx, cy, bk, fg, style) ? 1u : 0u);
}

void ComCtl32Manager::image_list_load_image(Marshaler& m, bool ansi) {
    // HIMAGELIST ImageList_LoadImage(HINSTANCE hi, LPCTSTR lpbmp, int cx,
    // int cGrow, COLORREF crMask, UINT uType, UINT uFlags): LoadImage the
    // resource, then split it into cx-wide images (bitmap) or add it (icon).
    const u64 hi = m.arg(0);
    const u64 name = m.arg(1);
    i32 cx = static_cast<i32>(m.arg32(2));
    const i32 grow = static_cast<i32>(m.arg32(3));
    const u32 key = m.arg32(4);
    const u32 type = m.arg32(5);
    const u32 flags = m.arg32(6);
    if (m_thunks == nullptr || !m_guest_call) { m.set_return(0u); return; }
    auto load = m_thunks->get_thunk_address("user32.dll", ansi ? "LoadImageA" : "LoadImageW");
    if (load.is_err()) { m.set_return(0u); return; }
    const u64 args[6] = {hi, name, type, 0, 0, flags};
    const bool x64 = m.cpu_is_64bit();
    u64 handle = m_guest_call(load.value(), args, 6, x64);
    if (!x64) handle &= 0xFFFFFFFFull;
    if (handle == 0) { m.set_return(0u); return; }
    constexpr u32 IMAGE_BITMAP = 0, IMAGE_ICON = 1, IMAGE_CURSOR = 2;
    const u32 list_flags = (key != ImageListStore::CLR_NONE ? ImageListStore::ILC_MASK : 0u) | ILC_COLOR32;
    u32 himl = 0;
    if (type == IMAGE_BITMAP) {
        i32 w = 0, h = 0;
        std::vector<u8> rgba;
        bool alpha = false;
        if (bitmap_pixels(static_cast<u32>(handle), w, h, rgba, alpha)) {
            if (cx <= 0) cx = h;
            himl = m_image_store.create(cx, h, list_flags, w / std::max(cx, 1), grow);
            if (himl != 0) (void)image_list_add_masked(himl, static_cast<u32>(handle), key);
        }
        if (m_gdi) (void)m_gdi->delete_object(static_cast<u32>(handle));
    } else if (type == IMAGE_ICON || type == IMAGE_CURSOR) {
        const auto planes = m_resource_mgr ? m_resource_mgr->icon_planes(static_cast<u32>(handle))
                                           : std::nullopt;
        if (planes) {
            if (cx <= 0) cx = static_cast<i32>(planes->width);
            himl = m_image_store.create(cx, static_cast<i32>(planes->height), list_flags | ImageListStore::ILC_MASK, 1, grow);
            if (himl != 0) (void)image_list_replace_icon(himl, -1, static_cast<u32>(handle));
        }
        if (m_resource_mgr) (void)m_resource_mgr->destroy_icon_object(static_cast<u32>(handle));
    }
    m.set_return(himl);
}

void ComCtl32Manager::impl_ImageList_LoadImageW(Marshaler& m) { image_list_load_image(m, false); }
void ComCtl32Manager::impl_ImageList_LoadImageA(Marshaler& m) { image_list_load_image(m, true); }

void ComCtl32Manager::impl_ImageList_Drag(Marshaler& m, const char* name) {
    // The drag image is a layered overlay window Vitreo does not present yet.
    // Fail where called: BeginDrag/DragEnter/DragMove/DragLeave/
    // DragShowNolock return FALSE, EndDrag has no result.
    static std::mutex mutex;
    static std::vector<std::string> reported;
    {
        std::lock_guard lock(mutex);
        if (std::find(reported.begin(), reported.end(), name) == reported.end()) {
            reported.emplace_back(name);
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!%s: drag-image overlay window\n", name);
        }
    }
    m.set_return(0u);
}

} // namespace vitreo::winapi::comctl32
