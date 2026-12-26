// SPDX-License-Identifier: LGPL-2.1-only

/// @file ole_picture_codec.cpp
/// @brief Stream formats of the OLE standard picture; see the header for the
///        measured contract.

#include "winapi/com/oleaut32/ole_picture_codec.hpp"

#include "graphics/common/image_codec.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace vitreo::winapi::olepic {

namespace {

u16 rd16(std::span<const u8> b, usize at) {
    return at + 2 <= b.size() ? static_cast<u16>(b[at] | (b[at + 1] << 8)) : 0;
}
u32 rd32(std::span<const u8> b, usize at) {
    return at + 4 <= b.size()
        ? static_cast<u32>(b[at]) | (static_cast<u32>(b[at + 1]) << 8) |
              (static_cast<u32>(b[at + 2]) << 16) | (static_cast<u32>(b[at + 3]) << 24)
        : 0;
}
void wr16(std::vector<u8>& b, usize at, u16 v) {
    b[at] = static_cast<u8>(v);
    b[at + 1] = static_cast<u8>(v >> 8);
}
void wr32(std::vector<u8>& b, usize at, u32 v) {
    for (int i = 0; i < 4; ++i) b[at + i] = static_cast<u8>(v >> (8 * i));
}
void put16(std::vector<u8>& b, u16 v) { b.push_back(static_cast<u8>(v)); b.push_back(static_cast<u8>(v >> 8)); }
void put32(std::vector<u8>& b, u32 v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<u8>(v >> (8 * i))); }

u32 stride_of(i32 width, u16 bpp) { return ((static_cast<u32>(width) * bpp + 31u) / 32u) * 4u; }

/// The 16-colour VGA palette, RGBQUAD (B, G, R, 0), as Windows writes it in
/// a saved picture icon (ole_picture_probe cpi_icon_saveasfile_mem1).
constexpr std::array<u32, 16> kVgaRgb = {
    0x000000, 0x800000, 0x008000, 0x808000, 0x000080, 0x800080, 0x008080, 0x808080,
    0xC0C0C0, 0xFF0000, 0x00FF00, 0xFFFF00, 0x0000FF, 0xFF00FF, 0x00FFFF, 0xFFFFFF};   // 0xRRGGBB

std::vector<u8> info_header(i32 w, i32 h, u16 bpp, u32 image_size, u32 colors) {
    std::vector<u8> b(40 + colors * 4, 0);
    wr32(b, 0, 40);
    wr32(b, 4, static_cast<u32>(w));
    wr32(b, 8, static_cast<u32>(h));
    wr16(b, 12, 1);
    wr16(b, 14, bpp);
    wr32(b, 20, image_size);
    return b;
}

// ---- BMP ---------------------------------------------------------------

u32 decode_bmp(std::span<const u8> d, Decoded& out, usize& consumed) {
    if (d.size() < 14 + 12) return kEInvalidArg;
    const u32 off_bits = rd32(d, 10);
    const u32 header = rd32(d, 14);
    if (header != 12 && header < 40) return kEInvalidArg;
    i32 w = 0, h = 0;
    u16 bpp = 0;
    u32 compression = 0, image_size = 0, clr_used = 0;
    if (header == 12) {
        w = rd16(d, 18);
        h = static_cast<i16>(rd16(d, 20));
        bpp = rd16(d, 24);
    } else {
        w = static_cast<i32>(rd32(d, 18));
        h = static_cast<i32>(rd32(d, 22));
        bpp = rd16(d, 28);
        compression = rd32(d, 30);
        image_size = rd32(d, 34);
        clr_used = rd32(d, 46);
    }
    if (w <= 0 || h == 0 || (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32)) {
        return kEInvalidArg;
    }
    const u32 rows = static_cast<u32>(h < 0 ? -h : h);
    const bool rle = compression == 1 || compression == 2;
    const u32 bits_size = rle ? image_size : stride_of(w, bpp) * rows;
    if (off_bits < 14 + header || static_cast<u64>(off_bits) + bits_size > d.size()) return kEInvalidArg;

    Dib dib;
    dib.width = w;
    dib.height = h;
    dib.bpp = bpp;
    if (header == 12) {
        // BITMAPCOREHEADER with RGBTRIPLE colours -> BITMAPINFOHEADER / RGBQUAD.
        const u32 colors = bpp <= 8 ? (1u << bpp) : 0;
        dib.info = info_header(w, h, bpp, 0, colors);
        for (u32 i = 0; i < colors && 26 + i * 3 + 2 < d.size(); ++i) {
            dib.info[40 + i * 4] = d[26 + i * 3];
            dib.info[40 + i * 4 + 1] = d[26 + i * 3 + 1];
            dib.info[40 + i * 4 + 2] = d[26 + i * 3 + 2];
        }
    } else {
        dib.info.assign(d.begin() + 14, d.begin() + off_bits);
        // A colour table the header promises but the file does not hold.
        const u32 colors = clr_used ? clr_used : (bpp <= 8 ? (1u << bpp) : 0);
        const u32 masks = (compression == 3 && header == 40) ? 12u : 0u;
        if (dib.info.size() < header + masks + colors * 4) dib.info.resize(header + masks + colors * 4, 0);
    }
    dib.bits.assign(d.begin() + off_bits, d.begin() + off_bits + bits_size);
    out.type = kPicBitmap;
    out.dib = std::move(dib);
    consumed = d.size();
    return kSOk;
}

// ---- ICO / CUR ---------------------------------------------------------

u32 decode_icon(std::span<const u8> d, const LoadRequest& req, Decoded& out, usize& consumed) {
    const u16 type = rd16(d, 2);
    const u16 count = rd16(d, 4);
    if (count == 0 || d.size() < 6u + 16u * count) return kCtlEInvalidPicture;
    struct Entry { i32 w, h; u16 bpp; u32 size, offset; u16 hot_x, hot_y; };
    std::vector<Entry> entries;
    for (u16 i = 0; i < count; ++i) {
        const usize e = 6 + 16u * i;
        Entry en{};
        en.w = d[e] ? d[e] : 256;
        en.h = d[e + 1] ? d[e + 1] : 256;
        en.size = rd32(d, e + 8);
        en.offset = rd32(d, e + 12);
        en.hot_x = rd16(d, e + 4);
        en.hot_y = rd16(d, e + 6);
        if (static_cast<u64>(en.offset) + en.size > d.size() || en.size < 40) return kCtlEInvalidPicture;
        en.bpp = rd16(d, en.offset + 14);   // the image's own BITMAPINFOHEADER
        if (rd32(d, en.offset) == 0x474E5089u) en.bpp = 32;   // PNG-compressed image
        entries.push_back(en);
    }
    const i32 cx = req.icon_cx ? req.icon_cx : req.system_icon_size;
    const i32 cy = req.icon_cy ? req.icon_cy : req.system_icon_size;
    std::vector<usize> pool;
    for (usize i = 0; i < entries.size(); ++i)
        if (entries[i].w == cx && entries[i].h == cy) pool.push_back(i);
    if (pool.empty())
        for (usize i = 0; i < entries.size(); ++i) pool.push_back(i);
    auto better = [&](const Entry& a, const Entry& b) {   // a strictly better than b
        switch (req.flags) {
        case kLpVgaColor: {
            const bool av = a.bpp <= 4, bv = b.bpp <= 4;
            if (av != bv) return av;
            return av ? a.bpp > b.bpp : a.bpp < b.bpp;
        }
        case kLpMonochrome:
            if ((a.bpp == 1) != (b.bpp == 1)) return a.bpp == 1;
            return a.bpp < b.bpp;
        default:
            return a.bpp > b.bpp;
        }
    };
    usize pick = pool.front();
    for (usize i : pool)
        if (better(entries[i], entries[pick])) pick = i;
    const Entry& e = entries[pick];
    IconImage icon;
    icon.cursor = type == 2;
    icon.width = e.w;
    icon.height = e.h;
    if (icon.cursor) {
        put16(icon.resource, e.hot_x);
        put16(icon.resource, e.hot_y);
    }
    icon.resource.insert(icon.resource.end(), d.begin() + e.offset, d.begin() + e.offset + e.size);
    out.type = kPicIcon;
    out.icon = std::move(icon);
    out.attributes = kAttrTransparent;
    out.himetric_x = himetric_from_pixels(e.w, req.logical_dpi);
    out.himetric_y = himetric_from_pixels(e.h, req.logical_dpi);
    consumed = e.offset + e.size;
    return kSOk;
}

// ---- EMF / WMF ---------------------------------------------------------

u32 decode_emf(std::span<const u8> d, Decoded& out, usize& consumed) {
    const u32 bytes = rd32(d, 48);
    if (bytes < 88 || bytes > d.size()) return kEInvalidArg;
    const i32 left = static_cast<i32>(rd32(d, 24)), top = static_cast<i32>(rd32(d, 28));
    const i32 right = static_cast<i32>(rd32(d, 32)), bottom = static_cast<i32>(rd32(d, 36));
    out.type = kPicEnhMetafile;
    out.emf.assign(d.begin(), d.begin() + bytes);
    out.himetric_x = right - left;
    out.himetric_y = bottom - top;
    out.attributes = kAttrScalable | kAttrTransparent;
    consumed = d.size();
    return kSOk;
}

u32 decode_placeable_wmf(std::span<const u8> d, Decoded& out, usize& consumed) {
    if (d.size() < 22 + 18) return kEInvalidArg;
    const i32 left = static_cast<i16>(rd16(d, 6)), top = static_cast<i16>(rd16(d, 8));
    const i32 right = static_cast<i16>(rd16(d, 10)), bottom = static_cast<i16>(rd16(d, 12));
    const i32 inch = rd16(d, 14) ? rd16(d, 14) : 1440;
    const u64 bytes = static_cast<u64>(rd32(d, 22 + 6)) * 2u;
    if (bytes < 18 || 22 + bytes > d.size()) return kEInvalidArg;
    out.type = kPicMetafile;
    out.wmf.assign(d.begin() + 22, d.begin() + 22 + static_cast<std::ptrdiff_t>(bytes));
    out.wmf_ext_x = mul_div(right - left, 1440, inch);
    out.wmf_ext_y = mul_div(bottom - top, 1440, inch);
    out.himetric_x = mul_div(right - left, 2540, inch);
    out.himetric_y = mul_div(bottom - top, 2540, inch);
    out.attributes = kAttrScalable | kAttrTransparent;
    consumed = d.size();
    return kSOk;
}

// ---- GIF ---------------------------------------------------------------

/// The first image of a GIF as palette indices (logical-screen sized).
u32 decode_gif(std::span<const u8> d, Decoded& out, usize& consumed) {
    if (d.size() < 13) return kEUnexpected;
    const i32 sw = rd16(d, 6), sh = rd16(d, 8);
    const u8 packed = d[10];
    const u8 background = d[11];
    usize at = 13;
    std::vector<u32> global;
    if (packed & 0x80) {
        const usize n = 1u << ((packed & 7) + 1);
        if (at + n * 3 > d.size()) return kEUnexpected;
        for (usize i = 0; i < n; ++i) global.push_back((d[at + i * 3] << 16) | (d[at + i * 3 + 1] << 8) | d[at + i * 3 + 2]);
        at += n * 3;
    }
    int transparent = -1;
    bool image_done = false;
    usize first_image_end = 0;
    std::vector<u8> pixels;
    std::vector<u32> table = global;
    while (at < d.size()) {
        const u8 tag = d[at++];
        if (tag == 0x3B) break;   // trailer
        if (tag == 0x21) {        // extension
            if (at >= d.size()) return kEUnexpected;
            const u8 label = d[at++];
            bool first = true;
            while (at < d.size()) {
                const u8 len = d[at++];
                if (len == 0) break;
                if (at + len > d.size()) return kEUnexpected;
                if (label == 0xF9 && first && len >= 4 && !image_done && (d[at] & 1)) transparent = d[at + 3];
                first = false;
                at += len;
            }
            continue;
        }
        if (tag != 0x2C) return kEUnexpected;
        if (at + 9 > d.size()) return kEUnexpected;
        const i32 fx = rd16(d, at), fy = rd16(d, at + 2), fw = rd16(d, at + 4), fh = rd16(d, at + 6);
        const u8 ip = d[at + 8];
        at += 9;
        std::vector<u32> local;
        if (ip & 0x80) {
            const usize n = 1u << ((ip & 7) + 1);
            if (at + n * 3 > d.size()) return kEUnexpected;
            for (usize i = 0; i < n; ++i) local.push_back((d[at + i * 3] << 16) | (d[at + i * 3 + 1] << 8) | d[at + i * 3 + 2]);
            at += n * 3;
        }
        if (at >= d.size()) return kEUnexpected;
        const u8 min_code = d[at++];
        std::vector<u8> data;
        while (at < d.size()) {
            const u8 len = d[at++];
            if (len == 0) {
                // Windows stops reading after the first image's data
                // sub-blocks, before their terminator (load_gif pos=90 of 92).
                if (!image_done) first_image_end = at - 1;
                break;
            }
            if (at + len > d.size()) return kEUnexpected;
            data.insert(data.end(), d.begin() + at, d.begin() + at + len);
            at += len;
        }
        if (image_done) continue;   // later frames: skipped, but the trailer still ends the read
        image_done = true;
        if (!local.empty()) table = local;
        if (min_code < 2 || min_code > 11 || fw <= 0 || fh <= 0) return kEUnexpected;
        // LZW (GIF89a appendix F).
        std::vector<u8> indices;
        indices.reserve(static_cast<usize>(fw) * fh);
        const u32 clear = 1u << min_code, end = clear + 1;
        std::vector<u16> prefix(4096);
        std::vector<u8> suffix(4096), stack;
        u32 next = end + 1, width = min_code + 1u, old = 0xFFFF;
        u8 first_char = 0;
        u32 bitbuf = 0, bits = 0;
        usize pos = 0;
        for (u32 c = 0; c < clear; ++c) suffix[c] = static_cast<u8>(c);
        while (indices.size() < static_cast<usize>(fw) * fh) {
            while (bits < width && pos < data.size()) { bitbuf |= static_cast<u32>(data[pos++]) << bits; bits += 8; }
            if (bits < width) break;
            u32 code = bitbuf & ((1u << width) - 1);
            bitbuf >>= width;
            bits -= width;
            if (code == clear) { next = end + 1; width = min_code + 1; old = 0xFFFF; continue; }
            if (code == end) break;
            if (old == 0xFFFF) {
                if (code >= clear) return kEUnexpected;
                indices.push_back(static_cast<u8>(code));
                old = code;
                first_char = static_cast<u8>(code);
                continue;
            }
            u32 in = code;
            stack.clear();
            if (code >= next) {
                if (code > next) return kEUnexpected;
                stack.push_back(first_char);
                code = old;
            }
            while (code >= clear) { stack.push_back(suffix[code]); code = prefix[code]; }
            first_char = static_cast<u8>(code);
            stack.push_back(first_char);
            for (auto it = stack.rbegin(); it != stack.rend(); ++it) indices.push_back(*it);
            if (next < 4096) {
                prefix[next] = static_cast<u16>(old);
                suffix[next] = first_char;
                ++next;
                if (next == (1u << width) && width < 12) ++width;
            }
            old = in;
        }
        indices.resize(static_cast<usize>(fw) * fh, 0);
        // De-interlace into a logical-screen raster.
        const u8 fill = transparent >= 0 ? static_cast<u8>(transparent) : background;
        pixels.assign(static_cast<usize>(sw) * sh, fill);
        std::vector<i32> row_of(fh);
        if (ip & 0x40) {
            i32 r = 0;
            for (i32 y = 0; y < fh; y += 8) row_of[r++] = y;
            for (i32 y = 4; y < fh; y += 8) row_of[r++] = y;
            for (i32 y = 2; y < fh; y += 4) row_of[r++] = y;
            for (i32 y = 1; y < fh; y += 2) row_of[r++] = y;
        } else {
            for (i32 y = 0; y < fh; ++y) row_of[y] = y;
        }
        for (i32 r = 0; r < fh; ++r) {
            const i32 y = fy + row_of[r];
            if (y < 0 || y >= sh) continue;
            for (i32 x = 0; x < fw; ++x) {
                if (fx + x < sw) pixels[static_cast<usize>(y) * sw + fx + x] = indices[static_cast<usize>(r) * fw + x];
            }
        }
    }
    if (!image_done || sw <= 0 || sh <= 0 || table.empty()) return kEUnexpected;
    const u16 bpp = table.size() <= 2 ? 1 : table.size() <= 16 ? 4 : 8;
    Dib dib;
    dib.width = sw;
    dib.height = sh;
    dib.bpp = bpp;
    const u32 colors = 1u << bpp;
    const u32 stride = stride_of(sw, bpp);
    dib.info = info_header(sw, sh, bpp, 0, colors);
    for (usize i = 0; i < table.size() && i < colors; ++i) {
        dib.info[40 + i * 4] = static_cast<u8>(table[i]);
        dib.info[40 + i * 4 + 1] = static_cast<u8>(table[i] >> 8);
        dib.info[40 + i * 4 + 2] = static_cast<u8>(table[i] >> 16);
    }
    dib.bits.assign(stride * static_cast<u32>(sh), 0);
    for (i32 y = 0; y < sh; ++y) {
        u8* row = dib.bits.data() + stride * static_cast<u32>(sh - 1 - y);
        for (i32 x = 0; x < sw; ++x) {
            const u8 v = static_cast<u8>(pixels[static_cast<usize>(y) * sw + x] & (colors - 1));
            if (bpp == 8) row[x] = v;
            else if (bpp == 4) row[x / 2] |= static_cast<u8>(x % 2 ? v : v << 4);
            else if (v) row[x / 8] |= static_cast<u8>(0x80 >> (x % 8));
        }
    }
    if (transparent >= 0) {
        const u32 mstride = stride_of(sw, 1);
        dib.transparent_mask.assign(mstride * static_cast<u32>(sh), 0);
        for (i32 y = 0; y < sh; ++y)
            for (i32 x = 0; x < sw; ++x)
                if (pixels[static_cast<usize>(y) * sw + x] == transparent)
                    dib.transparent_mask[mstride * static_cast<u32>(y) + x / 8] |= static_cast<u8>(0x80 >> (x % 8));
        out.attributes = kAttrTransparent;
    }
    out.type = kPicBitmap;
    out.dib = std::move(dib);
    consumed = first_image_end ? first_image_end : at;
    return kSOk;
}

// ---- JPEG --------------------------------------------------------------

u32 decode_jpeg(std::span<const u8> d, Decoded& out, usize& consumed) {
    consumed = d.size();
    i32 w = 0, h = 0;
    std::vector<u32> argb;
    if (::vitreo::graphics::image_codec::decode(d, 0, w, h, argb, ::vitreo::graphics::image_codec::PixelPolicy::AllowReconstruction) !=
            ::vitreo::graphics::image_codec::DecodeResult::Success ||
        w <= 0 || h <= 0 || argb.size() < static_cast<usize>(w) * h) {
        return kEUnexpected;   // load_jpg_truncated
    }
    Dib dib;
    dib.width = w;
    dib.height = h;
    dib.bpp = 24;
    const u32 stride = stride_of(w, 24);
    dib.info = info_header(w, h, 24, 0, 0);
    dib.bits.assign(stride * static_cast<u32>(h), 0);
    for (i32 y = 0; y < h; ++y) {
        u8* row = dib.bits.data() + stride * static_cast<u32>(h - 1 - y);
        for (i32 x = 0; x < w; ++x) {
            const u32 p = argb[static_cast<usize>(y) * w + x];
            row[x * 3] = static_cast<u8>(p);
            row[x * 3 + 1] = static_cast<u8>(p >> 8);
            row[x * 3 + 2] = static_cast<u8>(p >> 16);
        }
    }
    out.type = kPicBitmap;
    out.dib = std::move(dib);
    return kSOk;
}

} // namespace

i32 mul_div(i32 a, i32 b, i32 c) noexcept {
    if (c == 0) return -1;
    const i64 n = static_cast<i64>(a) * b;
    const i64 half = (c < 0 ? -static_cast<i64>(c) : c) / 2;
    const bool negative = (n < 0) != (c < 0);
    const i64 an = n < 0 ? -n : n, ac = c < 0 ? -static_cast<i64>(c) : c;
    const i64 q = (an + half) / ac;
    return static_cast<i32>(negative ? -q : q);
}

i32 himetric_from_pixels(i32 pixels, i32 dpi) noexcept { return mul_div(pixels, 2540, dpi > 0 ? dpi : 96); }

u32 decode(std::span<const u8> d, const LoadRequest& request, Decoded& out, usize& consumed) {
    consumed = 0;
    out = Decoded{};
    if (d.size() >= 8 && d[0] == 'l' && d[1] == 't' && d[2] == 0 && d[3] == 0) {
        const u32 len = rd32(d, 4);
        if (8ull + len > d.size()) return kEInvalidArg;
        if (len == 0) {
            out.type = kPicNone;
            consumed = 8;
            return kSOk;
        }
        usize inner = 0;
        const u32 hr = decode(d.subspan(8, len), request, out, inner);
        if (hr == kSOk) consumed = 8 + len;
        return hr;
    }
    // A recognised format that fails to decode still consumed the read
    // (load_bmp24_short E_INVALIDARG pos=20).
    auto whole = [&](u32 hr) {
        if (hr != kSOk && hr != kCtlEInvalidPicture) consumed = d.size();
        return hr;
    };
    if (d.size() >= 2 && d[0] == 'B' && d[1] == 'M') return whole(decode_bmp(d, out, consumed));
    if (d.size() >= 6 && rd16(d, 0) == 0 && (rd16(d, 2) == 1 || rd16(d, 2) == 2)) {
        return decode_icon(d, request, out, consumed);
    }
    if (d.size() >= 52 && rd32(d, 0) == 1 && rd32(d, 40) == 0x464D4520u) return whole(decode_emf(d, out, consumed));
    if (d.size() >= 4 && rd32(d, 0) == 0x9AC6CDD7u) return whole(decode_placeable_wmf(d, out, consumed));
    if (d.size() >= 6 && (rd16(d, 0) == 1 || rd16(d, 0) == 2) && rd16(d, 2) == 9) {
        consumed = d.size();   // a plain METAHEADER: no extents (load_wmf_plain E_FAIL pos=60)
        return kEFail;
    }
    if (d.size() >= 6 && std::memcmp(d.data(), "GIF8", 4) == 0) {
        const u32 hr = decode_gif(d, out, consumed);
        if (hr != kSOk) consumed = d.size();
        return hr;
    }
    if (d.size() >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) return decode_jpeg(d, out, consumed);
    return kCtlEInvalidPicture;
}

std::vector<u8> encode_bmp_file(const Dib& dib) {
    const u32 colors = dib.bpp <= 8 ? (1u << dib.bpp) : 0;
    const u32 rows = static_cast<u32>(dib.height < 0 ? -dib.height : dib.height);
    const u32 image = stride_of(dib.width, dib.bpp) * rows;
    std::vector<u8> b(14, 0);
    std::vector<u8> head = info_header(dib.width, dib.height, dib.bpp, image, colors);
    // Colour table from the DIB's own header (after its biSize).
    const u32 header = dib.info.size() >= 4 ? rd32(dib.info, 0) : 40;
    for (u32 i = 0; i < colors && header + i * 4 + 4 <= dib.info.size(); ++i)
        std::memcpy(head.data() + 40 + i * 4, dib.info.data() + header + i * 4, 4);
    b[0] = 'B';
    b[1] = 'M';
    wr32(b, 2, static_cast<u32>(14 + head.size() + image));
    wr32(b, 10, static_cast<u32>(14 + head.size()));
    b.insert(b.end(), head.begin(), head.end());
    b.insert(b.end(), dib.bits.begin(), dib.bits.begin() + std::min<usize>(dib.bits.size(), image));
    b.resize(14 + head.size() + image, 0);
    return b;
}

u8 nearest_vga_index(u32 rgb) noexcept {
    u8 best = 0;
    i64 best_d = -1;
    for (u8 i = 0; i < 16; ++i) {
        const i64 dr = static_cast<i64>((rgb >> 16) & 255) - ((kVgaRgb[i] >> 16) & 255);
        const i64 dg = static_cast<i64>((rgb >> 8) & 255) - ((kVgaRgb[i] >> 8) & 255);
        const i64 db = static_cast<i64>(rgb & 255) - (kVgaRgb[i] & 255);
        const i64 dist = dr * dr + dg * dg + db * db;
        if (best_d < 0 || dist < best_d) { best_d = dist; best = i; }
    }
    return best;
}

std::vector<u8> encode_vga_icon(i32 w, i32 h, std::span<const u32> pixels, std::span<const u8> and_top_down) {
    const u32 xs = stride_of(w, 4), ms = stride_of(w, 1);
    const u32 xor_size = xs * static_cast<u32>(h), and_size = ms * static_cast<u32>(h);
    const u32 entry_size = 40 + 64 + xor_size + and_size;
    std::vector<u8> b;
    put16(b, 0);
    put16(b, 1);
    put16(b, 1);
    b.push_back(static_cast<u8>(w));
    b.push_back(static_cast<u8>(h));
    b.push_back(16);
    b.push_back(0);
    put16(b, 0);   // planes and bit count as Windows writes them (0, 0)
    put16(b, 0);
    put32(b, entry_size);
    put32(b, 22);
    std::vector<u8> head = info_header(w, h * 2, 4, xor_size + and_size, 16);
    for (u32 i = 0; i < 16; ++i) {
        head[40 + i * 4] = static_cast<u8>(kVgaRgb[i]);
        head[40 + i * 4 + 1] = static_cast<u8>(kVgaRgb[i] >> 8);
        head[40 + i * 4 + 2] = static_cast<u8>(kVgaRgb[i] >> 16);
    }
    b.insert(b.end(), head.begin(), head.end());
    const usize xor_at = b.size();
    b.resize(xor_at + xor_size + and_size, 0);
    for (i32 y = 0; y < h; ++y) {
        u8* row = b.data() + xor_at + xs * static_cast<u32>(h - 1 - y);
        for (i32 x = 0; x < w; ++x) {
            const usize i = static_cast<usize>(y) * w + x;
            const u8 v = i < pixels.size() ? nearest_vga_index(pixels[i] & 0xFFFFFF) : 0;
            row[x / 2] |= static_cast<u8>(x % 2 ? v : v << 4);
        }
        if (static_cast<usize>(ms) * (y + 1) <= and_top_down.size()) {
            std::memcpy(b.data() + xor_at + xor_size + ms * static_cast<u32>(h - 1 - y),
                        and_top_down.data() + ms * static_cast<u32>(y), ms);
        }
    }
    return b;
}

std::vector<u8> encode_placeable_wmf(i32 ext_x, i32 ext_y, std::span<const u8> wmf) {
    std::vector<u8> b(22, 0);
    wr32(b, 0, 0x9AC6CDD7u);
    wr16(b, 10, static_cast<u16>(ext_x));
    wr16(b, 12, static_cast<u16>(ext_y));
    wr16(b, 14, 1440);
    u16 sum = 0;
    for (int i = 0; i < 10; ++i) sum ^= rd16(b, static_cast<usize>(i) * 2);
    wr16(b, 20, sum);
    b.insert(b.end(), wmf.begin(), wmf.end());
    return b;
}

std::vector<u8> frame_persisted(std::span<const u8> data) {
    std::vector<u8> b = {'l', 't', 0, 0};
    put32(b, static_cast<u32>(data.size()));
    b.insert(b.end(), data.begin(), data.end());
    return b;
}

} // namespace vitreo::winapi::olepic
