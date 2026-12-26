// SPDX-License-Identifier: LGPL-2.1-only
/// @file image_list_stream.cpp
/// @brief ImageList_Write / ImageList_Read (the image-list stream format over
///        a guest IStream) and ImageList_GetDragImage.
///
/// Contract: Learn (ImageList_Write, ImageList_Read, ImageList_GetDragImage)
/// and tests/oracle_data/imagelist_stream_probe{64,32}.expected, recorded
/// by tools/oracle_probe/imagelist_stream_probe.c on Windows 11 for
/// comctl32 5.82 and 6.0 (x86 = x64). Vitreo's comctl32 is version 6, so
/// ImageList_Write writes the 6.0 stream; ImageList_Read takes both.
///
/// Stream layout (little-endian):
///  * a 28-byte header: 'IL' (0x4C49), version (0x0101 in 5.82, 0x0620 in
///    6.0), image count, capacity, grow step, cx, cy, background COLORREF,
///    ILC_* flags (u16), and the images of overlays 1..4 (i16, -1 none);
///  * the colour bitmap as a BMP file (BITMAPFILEHEADER, BITMAPINFOHEADER,
///    colour table for <= 8 bpp, bottom-up rows): capacity images, 4 per
///    row in 5.82 and 1 per row in 6.0, at the list's depth (ILC_COLOR and
///    ILC_COLOR4 4 bpp, ILC_COLORDDB 32 bpp);
///  * with ILC_MASK, the 1 bpp mask bitmap the same way (1 = transparent);
///  * in 6.0 only, a block {1, 8, count, grow, 20 + 8 * count} followed by
///    {flags, 0} per image, flags bit 0 = the image has per-pixel alpha.
/// Measured details: 6.0 keeps 32 bpp images premultiplied ((c * a + 128)
/// / 255: 88 at alpha 184 is 64) and
/// 5.82 straight; a masked colour pixel of a non-alpha image is written as
/// the background colour, black for CLR_NONE; slots past the count are
/// zero. 6.0's grow step is (grow + 5) & ~3 and its capacity
/// initial + 1 rounded up to that step, then grown by it.
/// x86 comctl32 6.0 rounds some premultiplied values one lower than x64
/// (24 of 496 measured channels); Vitreo uses the x64 rounding for both.
/// The 4 and 8 bpp colour tables are GDI's default tables as Vitreo defines
/// them (default_palettes.hpp), not Windows' own 8 bpp table.

#include "winapi/ui/comctl32/comctl32.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/default_palettes.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <optional>
#include <vector>

namespace vitreo::winapi::inline comctl32 {

namespace {

constexpr u16 kMagic = 0x4C49;     // 'IL'
constexpr u16 kVersion5 = 0x0101;  // comctl32 5.82
constexpr u16 kVersion6 = 0x0620;  // comctl32 6.0
constexpr u32 ILC_MASK = 0x0001, ILC_COLORDDB = 0x00FE;
constexpr u32 CLR_NONE = 0xFFFFFFFFu;

void put16(std::vector<u8>& b, u16 v) { b.push_back(static_cast<u8>(v)); b.push_back(static_cast<u8>(v >> 8)); }
void put32(std::vector<u8>& b, u32 v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<u8>(v >> (8 * i))); }
u16 get16(const u8* p) { return static_cast<u16>(p[0] | (p[1] << 8)); }
u32 get32(const u8* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<u32>(p[3]) << 24); }

/// Bits per pixel of a list's colour bitmap (ILC_COLOR* in the flags).
u32 list_bpp(u32 flags) {
    switch (flags & ILC_COLORDDB) {
    case 0x00: case 0x04: return 4;
    case 0x08: return 8;
    case 0x10: return 16;
    case 0x18: return 24;
    default: return 32;  // ILC_COLOR32, ILC_COLORDDB
    }
}

u32 stride_of(u32 width, u32 bpp) { return ((width * bpp + 31) / 32) * 4; }

/// A BMP file of @p width x @p height (bottom-up) whose pixels the caller
/// fills by row/column through set().
struct BmpOut {
    u32 width, height, bpp;
    std::vector<u32> palette;  ///< 0x00RRGGBB, for bpp <= 8
    std::vector<u8> bits;

    BmpOut(u32 w, u32 h, u32 b, std::vector<u32> pal) : width(w), height(h), bpp(b), palette(std::move(pal)) {
        bits.assign(static_cast<usize>(stride_of(w, b)) * h, 0);
    }
    u8* row(u32 y_top_down) { return bits.data() + static_cast<usize>(height - 1 - y_top_down) * stride_of(width, bpp); }
    void set_index(u32 x, u32 y, u32 index) {
        u8* r = row(y);
        if (bpp == 1) {
            if (index) r[x / 8] |= static_cast<u8>(0x80 >> (x % 8));
        } else if (bpp == 4) {
            r[x / 2] |= static_cast<u8>((index & 0xF) << (x % 2 ? 0 : 4));
        } else {
            r[x] = static_cast<u8>(index);
        }
    }
    void serialize(std::vector<u8>& out) const {
        const u32 header = 14 + 40 + static_cast<u32>(palette.size()) * 4;
        put16(out, 0x4D42);
        put32(out, header);  // bfSize: measured, the headers without the bits
        put32(out, 0);
        put32(out, header);
        put32(out, 40);
        put32(out, width);
        put32(out, height);
        put16(out, 1);
        put16(out, static_cast<u16>(bpp));
        put32(out, 0);  // BI_RGB
        put32(out, static_cast<u32>(bits.size()));
        put32(out, 0);
        put32(out, 0);
        put32(out, 0);
        put32(out, 0);
        for (u32 c : palette) put32(out, ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF));
        out.insert(out.end(), bits.begin(), bits.end());
    }
};

u32 nearest(const std::vector<u32>& palette, u8 r, u8 g, u8 b) {
    u32 best = 0, best_d = ~0u;
    for (u32 i = 0; i < palette.size(); ++i) {
        const i32 dr = static_cast<i32>((palette[i] >> 16) & 0xFF) - r;
        const i32 dg = static_cast<i32>((palette[i] >> 8) & 0xFF) - g;
        const i32 db = static_cast<i32>(palette[i] & 0xFF) - b;
        const u32 d = static_cast<u32>(dr * dr + dg * dg + db * db);
        if (d < best_d) { best_d = d; best = i; }
    }
    return best;
}

/// A decoded BMP: top-down 0x00RRGGBB-with-alpha words (A in bits 24-31).
struct BmpIn {
    u32 width = 0, height = 0, bpp = 0;
    std::vector<u32> pixels;  ///< BGRA bytes as a little-endian word: B | G<<8 | R<<16 | A<<24
};

}  // namespace

/// The guest IStream at @p stream: Read (slot 3) and Write (slot 4) through
/// a scratch block from LocalAlloc.
struct ComCtl32Manager::GuestStream {
    ComCtl32Manager& mgr;
    Marshaler& m;
    GuestAddr stream;
    GuestAddr scratch = 0;
    static constexpr u32 kChunk = 0x8000;

    u64 call_export(const char* dll, const char* name, std::initializer_list<u64> args) {
        if (mgr.m_thunks == nullptr || !mgr.m_guest_call) return 0;
        auto fn = mgr.m_thunks->get_thunk_address(dll, name);
        if (fn.is_err()) return 0;
        std::vector<u64> v(args);
        const u64 r = mgr.m_guest_call(fn.value(), v.data(), v.size(), m.cpu_is_64bit());
        return m.cpu_is_64bit() ? r : (r & 0xFFFFFFFFu);
    }
    u32 call_slot(u32 slot, std::initializer_list<u64> rest) {
        const u32 size = m.cpu_is_64bit() ? 8u : 4u;
        auto vtable = m.read_ptr(stream);
        if (vtable.is_err() || vtable.value() == 0) return 0x80004003u;  // E_POINTER
        auto fn = m.read_ptr(static_cast<GuestAddr>(vtable.value()) + slot * size);
        if (fn.is_err() || fn.value() == 0 || !mgr.m_guest_call) return 0x80004003u;
        std::vector<u64> v{stream};
        v.insert(v.end(), rest);
        return static_cast<u32>(mgr.m_guest_call(static_cast<GuestAddr>(fn.value()), v.data(), v.size(),
                                                 m.cpu_is_64bit()));
    }
    bool open() {
        scratch = static_cast<GuestAddr>(call_export("kernel32.dll", "LocalAlloc", {0x40, kChunk + 16}));
        return scratch != 0;
    }
    ~GuestStream() {
        if (scratch != 0) (void)call_export("kernel32.dll", "LocalFree", {scratch});
    }
    /// IStream::Read of @p size bytes; the count read in @p got.
    bool read(std::vector<u8>& out, usize size, usize& got) {
        got = 0;
        out.resize(size);
        while (got < size) {
            const u32 want = static_cast<u32>(std::min<usize>(kChunk, size - got));
            (void)m.write_u32(scratch + kChunk, 0);
            const u32 hr = call_slot(3, {scratch, want, scratch + kChunk});
            const u32 n = std::min(m.read_u32(scratch + kChunk).value_or(0), want);
            if (n != 0 && m.memory().read_bytes(scratch, out.data() + got, n).is_err()) return false;
            got += n;
            if ((hr & 0x80000000u) != 0 || n < want) return got == size;
        }
        return true;
    }
    bool write(const std::vector<u8>& bytes) {
        for (usize at = 0; at < bytes.size();) {
            const u32 n = static_cast<u32>(std::min<usize>(kChunk, bytes.size() - at));
            if (m.memory().write_bytes(scratch, bytes.data() + at, n).is_err()) return false;
            (void)m.write_u32(scratch + kChunk, 0);
            const u32 hr = call_slot(4, {scratch, n, scratch + kChunk});
            if ((hr & 0x80000000u) != 0 || m.read_u32(scratch + kChunk).value_or(0) != n) return false;
            at += n;
        }
        return true;
    }
    /// One BMP file from the stream.
    bool read_bmp(BmpIn& bmp) {
        std::vector<u8> head;
        usize got = 0;
        if (!read(head, 14 + 40, got) || get16(head.data()) != 0x4D42) return false;
        const u8* ih = head.data() + 14;
        const u32 header_size = get32(ih);
        const i32 width = static_cast<i32>(get32(ih + 4));
        const i32 height = static_cast<i32>(get32(ih + 8));
        const u32 bpp = get16(ih + 14);
        const u32 compression = get32(ih + 16);
        u32 colors = get32(ih + 32);
        if (header_size < 40 || width <= 0 || height == 0 || compression != 0 ||
            (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32))
            return false;
        std::vector<u8> skip;
        if (header_size > 40 && !read(skip, header_size - 40, got)) return false;
        if (bpp <= 8 && colors == 0) colors = 1u << bpp;
        if (bpp > 8) colors = 0;
        std::vector<u8> table;
        if (colors != 0 && !read(table, static_cast<usize>(colors) * 4, got)) return false;
        const u32 rows = static_cast<u32>(height < 0 ? -height : height);
        const u32 stride = stride_of(static_cast<u32>(width), bpp);
        std::vector<u8> bits;
        if (!read(bits, static_cast<usize>(stride) * rows, got)) return false;
        bmp.width = static_cast<u32>(width);
        bmp.height = rows;
        bmp.bpp = bpp;
        bmp.pixels.assign(static_cast<usize>(bmp.width) * rows, 0);
        for (u32 y = 0; y < rows; ++y) {
            const u8* r = bits.data() + static_cast<usize>(height > 0 ? rows - 1 - y : y) * stride;
            for (u32 x = 0; x < bmp.width; ++x) {
                u32 v = 0;
                if (bpp <= 8) {
                    u32 index = 0;
                    if (bpp == 1) index = (r[x / 8] >> (7 - x % 8)) & 1;
                    else if (bpp == 4) index = (r[x / 2] >> (x % 2 ? 0 : 4)) & 0xF;
                    else index = r[x];
                    if (index < colors) v = get32(table.data() + index * 4) & 0x00FFFFFFu;
                    if (bpp == 1) v |= index << 24;  // keep the bit for masks
                } else if (bpp == 16) {
                    const u32 p = r[x * 2] | (r[x * 2 + 1] << 8);
                    const u32 b5 = p & 0x1F, g5 = (p >> 5) & 0x1F, r5 = (p >> 10) & 0x1F;
                    v = ((b5 << 3) | (b5 >> 2)) | (((g5 << 3) | (g5 >> 2)) << 8) | (((r5 << 3) | (r5 >> 2)) << 16);
                } else if (bpp == 24) {
                    v = r[x * 3] | (r[x * 3 + 1] << 8) | (r[x * 3 + 2] << 16);
                } else {
                    v = get32(r + x * 4);
                }
                bmp.pixels[static_cast<usize>(y) * bmp.width + x] = v;
            }
        }
        return true;
    }
};

void ComCtl32Manager::impl_ImageList_Write(Marshaler& m) {
    // BOOL ImageList_Write(HIMAGELIST himl, LPSTREAM pstm). Measured: an
    // unknown list fails with the last error untouched.
    const u32 himl = static_cast<u32>(m.arg(0));
    const GuestAddr stream = m.arg_ptr(1);
    const auto data = m_image_store.snapshot(himl);
    if (!data || stream == 0) {
        m.set_return(0u);
        return;
    }
    const u32 count = static_cast<u32>(data->images.size());
    const u32 grow = (static_cast<u32>(std::max(data->grow, 0)) + 5) & ~3u;
    u32 capacity = ((static_cast<u32>(std::max(data->initial, 0)) + 1 + grow - 1) / grow) * grow;
    while (capacity < count) capacity += grow;
    const u32 cx = static_cast<u32>(data->cx), cy = static_cast<u32>(data->cy);
    const u32 bpp = list_bpp(data->flags);
    const bool masked = (data->flags & ILC_MASK) != 0;

    std::vector<u8> out;
    put16(out, kMagic);
    put16(out, kVersion6);
    put16(out, static_cast<u16>(count));
    put16(out, static_cast<u16>(capacity));
    put16(out, static_cast<u16>(grow));
    put16(out, static_cast<u16>(cx));
    put16(out, static_cast<u16>(cy));
    put32(out, data->bk_color);
    put16(out, static_cast<u16>(data->flags & 0xFFFF));
    for (int i = 0; i < 4; ++i) put16(out, static_cast<u16>(static_cast<i16>(data->overlays[i])));

    std::vector<u32> palette;
    if (bpp == 4) palette.assign(gdi::kGdiDefaultPalette4.begin(), gdi::kGdiDefaultPalette4.end());
    if (bpp == 8) palette.assign(gdi::kGdiDefaultPalette8.begin(), gdi::kGdiDefaultPalette8.end());
    BmpOut color(cx, cy * capacity, bpp, palette);
    BmpOut mask(cx, cy * capacity, 1, {0x000000, 0xFFFFFF});
    for (u32 i = 0; i < count; ++i) {
        const auto& image = data->images[i];
        for (u32 y = 0; y < cy; ++y) {
            for (u32 x = 0; x < cx; ++x) {
                const usize p = static_cast<usize>(y) * cx + x;
                const bool transparent = p < image.mask.size() && image.mask[p] != 0;
                if (masked && transparent) mask.set_index(x, i * cy + y, 1);
                u8 r = image.rgba[p * 4], g = image.rgba[p * 4 + 1], b = image.rgba[p * 4 + 2];
                u8 a = image.alpha ? image.rgba[p * 4 + 3] : 0;
                if (!image.alpha && masked && transparent) {
                    const u32 fill = data->bk_color == CLR_NONE ? 0u : data->bk_color;
                    r = static_cast<u8>(fill & 0xFF);
                    g = static_cast<u8>((fill >> 8) & 0xFF);
                    b = static_cast<u8>((fill >> 16) & 0xFF);
                }
                u8* row = color.row(i * cy + y);
                if (bpp == 32) {
                    if (image.alpha) {  // 6.0 keeps alpha images premultiplied
                        r = static_cast<u8>((r * a + 128) / 255);
                        g = static_cast<u8>((g * a + 128) / 255);
                        b = static_cast<u8>((b * a + 128) / 255);
                    }
                    row[x * 4] = b; row[x * 4 + 1] = g; row[x * 4 + 2] = r; row[x * 4 + 3] = a;
                } else if (bpp == 24) {
                    row[x * 3] = b; row[x * 3 + 1] = g; row[x * 3 + 2] = r;
                } else if (bpp == 16) {
                    const u16 v = static_cast<u16>(((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
                    row[x * 2] = static_cast<u8>(v); row[x * 2 + 1] = static_cast<u8>(v >> 8);
                } else {
                    color.set_index(x, i * cy + y, nearest(palette, r, g, b));
                }
            }
        }
    }
    color.serialize(out);
    if (masked) mask.serialize(out);
    put32(out, 1);
    put32(out, 8);
    put32(out, count);
    put32(out, grow);
    put32(out, 20 + 8 * count);
    for (u32 i = 0; i < count; ++i) {
        put32(out, data->images[i].alpha ? 1u : 0u);
        put32(out, 0);
    }
    GuestStream s{*this, m, stream};
    m.set_return(s.open() && s.write(out) ? 1u : 0u);
}

void ComCtl32Manager::impl_ImageList_Read(Marshaler& m) {
    // HIMAGELIST ImageList_Read(LPSTREAM pstm). Measured: a header that is
    // short or not 'IL' fails (NULL) after reading what the stream had, and
    // a read that returned any bytes leaves the last error 0; an empty
    // stream leaves it untouched.
    const GuestAddr stream = m.arg_ptr(0);
    GuestStream s{*this, m, stream};
    if (stream == 0 || !s.open()) {
        m.set_return(0u);
        return;
    }
    std::vector<u8> head;
    usize got = 0;
    const bool full = s.read(head, 28, got);
    if (got != 0) set_last_error(0);
    const u16 version = full ? get16(head.data() + 2) : 0;
    if (!full || get16(head.data()) != kMagic || (version != kVersion5 && version != kVersion6)) {
        m.set_return(0u);
        return;
    }
    const u8* h = head.data();
    const u32 count = get16(h + 4), capacity = get16(h + 6), grow = get16(h + 8);
    const i32 cx = static_cast<i16>(get16(h + 10)), cy = static_cast<i16>(get16(h + 12));
    const u32 bk = get32(h + 14), flags = get16(h + 18);
    if (cx <= 0 || cy <= 0 || count > capacity) {
        m.set_return(0u);
        return;
    }
    BmpIn color, mask;
    const bool masked = (flags & ILC_MASK) != 0;
    if (!s.read_bmp(color) || (masked && !s.read_bmp(mask)) || color.width < static_cast<u32>(cx)) {
        m.set_return(0u);
        return;
    }
    const u32 per_row = color.width / static_cast<u32>(cx);
    if (static_cast<u64>((capacity + per_row - 1) / per_row) * static_cast<u32>(cy) > color.height ||
        (masked && (mask.width < color.width || mask.height < color.height))) {
        m.set_return(0u);
        return;
    }
    std::vector<u32> image_flags(count, 0);
    if (version == kVersion6) {
        std::vector<u8> block;
        if (!s.read(block, 20, got) || get32(block.data()) != 1 || get32(block.data() + 4) != 8 ||
            get32(block.data() + 16) < 20) {
            m.set_return(0u);
            return;
        }
        const u32 entries = get32(block.data() + 8);
        std::vector<u8> rest;
        if (!s.read(rest, get32(block.data() + 16) - 20, got)) {
            m.set_return(0u);
            return;
        }
        for (u32 i = 0; i < count && i < entries && (i + 1) * 8 <= rest.size(); ++i)
            image_flags[i] = get32(rest.data() + i * 8);
    }
    // 6.0 stores the grow step (g + 5) & ~3 and the capacity rounded to it:
    // the list keeps the values that write them back unchanged.
    const u32 himl = m_image_store.create(cx, cy, flags, static_cast<i32>(capacity) - 1,
                                          version == kVersion6 ? std::max<i32>(static_cast<i32>(grow) - 2, 0)
                                                               : static_cast<i32>(grow));
    if (himl == 0) {
        m.set_return(0u);
        return;
    }
    const usize pixels = static_cast<usize>(cx) * cy;
    for (u32 i = 0; i < count; ++i) {
        const u32 ox = (i % per_row) * static_cast<u32>(cx), oy = (i / per_row) * static_cast<u32>(cy);
        std::vector<u8> rgba(pixels * 4), bits(masked ? pixels : 0);
        bool alpha = color.bpp == 32 && (version == kVersion6 ? (image_flags[i] & 1) != 0 : false);
        if (color.bpp == 32 && version == kVersion5) {
            for (i32 y = 0; y < cy && !alpha; ++y)
                for (i32 x = 0; x < cx; ++x)
                    if ((color.pixels[static_cast<usize>(oy + y) * color.width + ox + x] >> 24) != 0) alpha = true;
        }
        for (i32 y = 0; y < cy; ++y) {
            for (i32 x = 0; x < cx; ++x) {
                const u32 v = color.pixels[static_cast<usize>(oy + y) * color.width + ox + x];
                u32 b = v & 0xFF, g = (v >> 8) & 0xFF, r = (v >> 16) & 0xFF;
                const u32 a = alpha ? (v >> 24) : 255;
                if (alpha && version == kVersion6) {  // premultiplied in the stream
                    b = a ? std::min<u32>(255, (b * 255 + a / 2) / a) : 0;
                    g = a ? std::min<u32>(255, (g * 255 + a / 2) / a) : 0;
                    r = a ? std::min<u32>(255, (r * 255 + a / 2) / a) : 0;
                }
                const usize p = static_cast<usize>(y) * cx + x;
                rgba[p * 4] = static_cast<u8>(r);
                rgba[p * 4 + 1] = static_cast<u8>(g);
                rgba[p * 4 + 2] = static_cast<u8>(b);
                rgba[p * 4 + 3] = static_cast<u8>(a);
                if (masked) bits[p] = (mask.pixels[static_cast<usize>(oy + y) * mask.width + ox + x] >> 24) & 1;
            }
        }
        (void)m_image_store.add_strip(himl, cx, cy, rgba, bits, alpha);
    }
    (void)m_image_store.set_bk_color(himl, bk);
    for (i32 overlay = 1; overlay <= 4; ++overlay) {
        const i32 image = static_cast<i16>(get16(h + 20 + (overlay - 1) * 2));
        if (image >= 0) (void)m_image_store.set_overlay(himl, image, overlay);
    }
    m.set_return(himl);
}

void ComCtl32Manager::impl_ImageList_GetDragImage(Marshaler& m) {
    // HIMAGELIST ImageList_GetDragImage(POINT* ppt, POINT* pptHotspot):
    // Learn, the temporary image list of the drag in progress; NULL when no
    // drag is in progress, the points untouched and the last error alone
    // (measured "drag-image-idle"). ImageList_BeginDrag never starts a drag
    // in Vitreo (it fails loudly, image_list_exports.cpp), so no drag image
    // list exists to report.
    (void)m.arg_ptr(0);
    (void)m.arg_ptr(1);
    m.set_return(0u);
}

}  // namespace vitreo::winapi::comctl32
