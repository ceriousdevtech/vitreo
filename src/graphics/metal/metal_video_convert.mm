// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_video_convert.mm
/// @brief MetalDevice::convert_video_planes: one video picture converted
/// between video layouts (backend_video_convert.hpp) by a render pass per
/// destination plane, in order with the recorded work.
///
/// Each pass draws one full-plane quad; the fragment for a destination
/// texel evaluates the picture at the luma-grid pixels it covers: outside
/// the destination rectangle the border colour, inside it the source at
/// the mapped position (rotation, mirror, bilinear scale), decoded from the
/// source's quantisation, through the colour matrices, and quantised for the
/// destination. Chroma planes are the tent of width 2 over those pixels, as
/// the system-memory converter down-samples. A same-grid YUV-to-YUV copy
/// with no geometry and one matrix re-quantises chroma where it is (the CPU
/// path's rule: a copy stays a copy).
///
/// A source without shader-read use (a decoder-only texture) is first
/// copied into a scratch texture of its format; a destination without
/// render-target use (YUY2, which D3D11 never renders to) is rendered into
/// a scratch texture and copied in. Both copies are blits on the same
/// timeline.

#import <Metal/Metal.h>
#include "metal_device.hpp"
#include "graphics/metal/metal_backend_texture_2d.hpp"

#include <cstring>

namespace vitreo::graphics {

namespace {

// Matches the MSL struct VC below: float4 / uint4 members only.
struct VideoConvertConstants {
    float src_rect[4];
    float dst_rect[4];
    float border[4];
    float coef[4];       // src Kr, src Kb, dst Kr, dst Kb
    u32 layout[4];       // src layout, dst layout, plane, rotation
    u32 flags[4];        // mirror_h, mirror_v, siting bits, direct chroma
    u32 range[4];        // src full, dst full, src bits, dst bits
    u32 size[4];         // src w, src h, dst w, dst h
    u32 rgb[4];          // src opaque, dst opaque, dst rgb bits, 0
};
static_assert(sizeof(VideoConvertConstants) == 144);

const char* const kVideoConvertMsl = R"(
#include <metal_stdlib>
using namespace metal;
struct VSIn { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };
struct VSOut { float4 position [[position]]; };
vertex VSOut vertex_main(VSIn in [[stage_in]]) {
    VSOut o;
    o.position = float4(in.pos, 0.0, 1.0);
    return o;
}

struct VC {
    float4 src_rect;
    float4 dst_rect;
    float4 border;
    float4 coef;
    uint4 layout;
    uint4 flags;
    uint4 range;
    uint4 size;
    uint4 rgb;
};

// Layouts: 0 RGB, 1 NV12, 2 P010, 3 AYUV, 4 YUY2.
static float storage_to_code(float v, uint bits) { return bits > 8 ? v * (65535.0 / 64.0) : v * 255.0; }
static float code_to_storage(float c, uint bits) { return bits > 8 ? c * (64.0 / 65535.0) : c / 255.0; }

static float dec_y(float v, uint bits, bool full) {
    const float code = storage_to_code(v, bits);
    const float s = exp2(float(bits) - 8.0);
    return full ? code / (exp2(float(bits)) - 1.0) : (code - 16.0 * s) / (219.0 * s);
}
static float dec_c(float v, uint bits, bool full) {
    const float code = storage_to_code(v, bits);
    const float s = exp2(float(bits) - 8.0);
    return full ? (code - exp2(float(bits) - 1.0)) / (exp2(float(bits)) - 1.0) : (code - 128.0 * s) / (224.0 * s);
}
static float enc_y(float y, uint bits, bool full) {
    const float top = exp2(float(bits)) - 1.0;
    const float s = exp2(float(bits) - 8.0);
    const float code = full ? y * top : (219.0 * y + 16.0) * s;
    return code_to_storage(clamp(rint(code), 0.0, top), bits);
}
static float enc_c(float c, uint bits, bool full) {
    const float top = exp2(float(bits)) - 1.0;
    const float s = exp2(float(bits) - 8.0);
    const float code = full ? c * top + exp2(float(bits) - 1.0) : (224.0 * c + 128.0) * s;
    return code_to_storage(clamp(rint(code), 0.0, top), bits);
}
static float enc_u(float v, float top) { return clamp(rint(v * top), 0.0, top) / top; }

static float3 to_rgb(float3 yuv, float kr, float kb) {
    const float r = yuv.x + 2.0 * (1.0 - kr) * yuv.z;
    const float b = yuv.x + 2.0 * (1.0 - kb) * yuv.y;
    const float g = (yuv.x - kr * r - kb * b) / (1.0 - kr - kb);
    return float3(r, g, b);
}
static float3 to_yuv(float3 rgb, float kr, float kb) {
    const float y = kr * rgb.x + (1.0 - kr - kb) * rgb.y + kb * rgb.z;
    return float3(y, (rgb.z - y) / (2.0 * (1.0 - kb)), (rgb.x - y) / (2.0 * (1.0 - kr)));
}

struct Src {
    texture2d<float> t0;
    texture2d<float> t1;
    constant VC* c;
    int2 lo, hi;  // the source rectangle's first and last pixel

    uint bits() const { return c->layout.x == 2 ? 10u : 8u; }
    bool full() const { return c->range.x != 0; }
    bool hcos() const { return (c->flags.z & 1u) != 0; }
    bool vcos() const { return (c->flags.z & 2u) != 0; }

    float luma_at(int2 i) const {
        i = clamp(i, lo, hi);
        if (c->layout.x == 4) {
            const float4 t = t0.read(uint2(uint(i.x) / 2u, uint(i.y)));
            return (i.x & 1) != 0 ? t.b : t.r;
        }
        return t0.read(uint2(i)).r;
    }
    float2 chroma_at(int2 j) const {
        if (c->layout.x == 4) {
            const int cw = int(c->size.x + 1u) / 2;
            j = clamp(j, int2(0), int2(cw - 1, int(c->size.y) - 1));
            const float4 t = t0.read(uint2(j));
            return float2(t.g, t.a);
        }
        const int2 cs = int2(t1.get_width(), t1.get_height());
        j = clamp(j, int2(0), cs - 1);
        return t1.read(uint2(j)).rg;
    }
    float4 texel_at(int2 i) const { return t0.read(uint2(clamp(i, lo, hi))); }

    // The source at continuous picture position p (pixel centres at +0.5),
    // in its own domain: (R, G, B, A) or (Y', Cb, Cr, A).
    float4 at(float2 p) const {
        p = clamp(p, float2(lo) + 0.5, float2(hi) + 0.5);
        const float2 q = p - 0.5;
        const int2 i0 = int2(floor(q));
        const float2 f = q - float2(i0);
        const uint l = c->layout.x;
        if (l == 0 || l == 3) {
            const float4 a = mix(texel_at(i0), texel_at(i0 + int2(1, 0)), f.x);
            const float4 b = mix(texel_at(i0 + int2(0, 1)), texel_at(i0 + int2(1, 1)), f.x);
            float4 v = mix(a, b, f.y);
            if (l == 0) {
                if (c->rgb.x != 0) v.a = 1.0;
                return v;
            }
            return float4(dec_y(v.b, 8u, full()), dec_c(v.g, 8u, full()), dec_c(v.r, 8u, full()), v.a);
        }
        const float ya = mix(luma_at(i0), luma_at(i0 + int2(1, 0)), f.x);
        const float yb = mix(luma_at(i0 + int2(0, 1)), luma_at(i0 + int2(1, 1)), f.x);
        const float y = mix(ya, yb, f.y);
        // Chroma sample index positions (pixel_convert chroma_pos):
        // co-sited x / 2, midway (x + 0.5) / 2 - 0.5, with x = p - 0.5.
        float2 cp;
        cp.x = hcos() ? q.x * 0.5 : p.x * 0.5 - 0.5;
        cp.y = l == 4 ? q.y : (vcos() ? q.y * 0.5 : p.y * 0.5 - 0.5);
        const int2 j0 = int2(floor(cp));
        const float2 g = cp - float2(j0);
        const float2 ca = mix(chroma_at(j0), chroma_at(j0 + int2(1, 0)), g.x);
        const float2 cb = mix(chroma_at(j0 + int2(0, 1)), chroma_at(j0 + int2(1, 1)), g.x);
        const float2 cc = mix(ca, cb, g.y);
        return float4(dec_y(y, bits(), full()), dec_c(cc.x, bits(), full()), dec_c(cc.y, bits(), full()), 1.0);
    }
};

static bool yuv_layout(uint l) { return l != 0; }

// The destination-domain colour of destination picture pixel X.
static float4 pix(thread const Src& s, int2 X) {
    constant VC& c = *s.c;
    const bool dst_yuv = yuv_layout(c.layout.y);
    const bool src_yuv = yuv_layout(c.layout.x);
    const float4 d = c.dst_rect;
    if (float(X.x) < d.x || float(X.x) >= d.z || float(X.y) < d.y || float(X.y) >= d.w) {
        const float3 b = c.border.rgb;
        return float4(dst_yuv ? to_yuv(b, c.coef.z, c.coef.w) : b, c.border.a);
    }
    const float sw = c.src_rect.z - c.src_rect.x, sh = c.src_rect.w - c.src_rect.y;
    const uint rot = c.layout.w;
    const bool swap = rot == 90u || rot == 270u;
    const float ow = swap ? sh : sw, oh = swap ? sw : sh;
    float lx = (float(X.x) + 0.5 - d.x) / (d.z - d.x) * ow;
    float ly = (float(X.y) + 0.5 - d.y) / (d.w - d.y) * oh;
    if (c.flags.x != 0) lx = ow - lx;
    if (c.flags.y != 0) ly = oh - ly;
    float sx = lx, sy = ly;
    if (rot == 90u) { sx = ly; sy = sh - lx; }
    else if (rot == 180u) { sx = sw - lx; sy = sh - ly; }
    else if (rot == 270u) { sx = sw - ly; sy = lx; }
    float4 v = s.at(float2(c.src_rect.x + sx, c.src_rect.y + sy));
    if (!dst_yuv) {
        if (src_yuv) v.rgb = to_rgb(v.rgb, c.coef.x, c.coef.y);
    } else if (!src_yuv) {
        v.rgb = to_yuv(v.rgb, c.coef.z, c.coef.w);
    } else if (c.coef.x != c.coef.z || c.coef.y != c.coef.w) {
        v.rgb = to_yuv(to_rgb(v.rgb, c.coef.x, c.coef.y), c.coef.z, c.coef.w);
    }
    return v;
}

// Tent of width 2 centred on chroma sample j along one axis (pixel_convert
// down_line): taps i in (centre - 2, centre + 2), weight 1 - |i - centre| / 2.
static int taps(int j, bool cosited, int n, thread int* idx, thread float* w) {
    const float centre = cosited ? float(j) * 2.0 : float(j) * 2.0 + 0.5;
    int k = 0;
    float sum = 0.0;
    for (int i = int(ceil(centre - 2.0 + 1e-4)); i <= int(floor(centre + 2.0 - 1e-4)); ++i) {
        if (i < 0 || i >= n) continue;
        const float wv = 1.0 - fabs(float(i) - centre) / 2.0;
        if (wv <= 0.0) continue;
        idx[k] = i;
        w[k] = wv;
        sum += wv;
        ++k;
    }
    for (int t = 0; t < k; ++t) w[t] /= sum;
    return k;
}

fragment float4 fragment_main(VSOut in [[stage_in]],
                              texture2d<float> t0 [[texture(0)]],
                              texture2d<float> t1 [[texture(1)]],
                              constant VC& c [[buffer(0)]]) {
    Src s{t0, t1, &c, int2(int(c.src_rect.x), int(c.src_rect.y)), int2(int(c.src_rect.z) - 1, int(c.src_rect.w) - 1)};
    const int2 P = int2(in.position.xy);
    const uint dl = c.layout.y;
    const uint dbits = dl == 2 ? 10u : 8u;
    const bool dfull = c.range.y != 0;
    const bool dhcos = (c.flags.z & 4u) != 0, dvcos = (c.flags.z & 8u) != 0;
    if (dl == 0) {
        float4 v = pix(s, P);
        const uint rb = c.rgb.z;
        if (rb != 0) {
            const float top = exp2(float(rb)) - 1.0;
            v.rgb = float3(enc_u(v.r, top), enc_u(v.g, top), enc_u(v.b, top));
            v.a = enc_u(v.a, rb == 10u ? 3.0 : top);
        } else {
            v = saturate(v);  // half floats hold 0..1 (pixel_convert clamps likewise)
        }
        if (c.rgb.y != 0) v.a = 1.0;
        return v;
    }
    if (dl == 3) {
        const float4 v = pix(s, P);
        return float4(enc_c(v.z, 8u, dfull), enc_c(v.y, 8u, dfull), enc_y(v.x, 8u, dfull), enc_u(v.a, 255.0));
    }
    const int W = int(c.size.z), H = int(c.size.w);
    if ((dl == 1 || dl == 2) && c.layout.z == 0) return float4(enc_y(pix(s, P).x, dbits, dfull), 0.0, 0.0, 1.0);
    // A chroma texel: (Cb, Cr) for NV12 / P010, (Y0, U, Y1, V) for YUY2.
    float2 cc = float2(0.0);
    if (c.flags.w != 0) {
        // Same chroma grid, no geometry, one matrix: re-quantised in place.
        const float2 raw = s.chroma_at(P);
        cc = float2(dec_c(raw.x, s.bits(), s.full()), dec_c(raw.y, s.bits(), s.full()));
    } else {
        int hx[4], vy[4];
        float hw[4], vw[4];
        const int nh = taps(P.x, dhcos, W, hx, hw);
        int nv = 1;
        vy[0] = P.y;
        vw[0] = 1.0;
        if (dl != 4) nv = taps(P.y, dvcos, H, vy, vw);
        for (int a = 0; a < nv; ++a)
            for (int b = 0; b < nh; ++b) cc += vw[a] * hw[b] * pix(s, int2(hx[b], vy[a])).yz;
    }
    if (dl == 4) {
        const float y0 = pix(s, int2(2 * P.x, P.y)).x;
        const float y1 = pix(s, int2(min(2 * P.x + 1, W - 1), P.y)).x;
        return float4(enc_y(y0, 8u, dfull), enc_c(cc.x, 8u, dfull), enc_y(y1, 8u, dfull), enc_c(cc.y, 8u, dfull));
    }
    return float4(enc_c(cc.x, dbits, dfull), enc_c(cc.y, dbits, dfull), 0.0, 1.0);
}
)";

void matrix_coefficients(u8 m, float& kr, float& kb) {
    switch (m) {
        case 1: kr = 0.2126f, kb = 0.0722f; break;  // BT.709-6
        case 2: kr = 0.2627f, kb = 0.0593f; break;  // BT.2020-2
        case 3: kr = 0.212f, kb = 0.087f; break;    // SMPTE 240M
        default: kr = 0.299f, kb = 0.114f; break;   // BT.601-7
    }
}

bool layout_matches(VideoLayout l, PixelFormat f) {
    switch (l) {
        case VideoLayout::Rgb:
            return f == PixelFormat::BGRA8Unorm || f == PixelFormat::RGB10A2Unorm || f == PixelFormat::RGBA16Float;
        case VideoLayout::Nv12: return f == PixelFormat::NV12;
        case VideoLayout::P010: return f == PixelFormat::P010;
        case VideoLayout::Ayuv:
        case VideoLayout::Yuy2: return f == PixelFormat::RGBA8Unorm;
    }
    return false;
}

bool side_ok(const VideoConvertSide& s) {
    if (s.texture == nullptr || !s.texture->valid()) return false;
    const auto& d = s.texture->desc();
    if (!layout_matches(s.layout, d.pixel_format) || d.sample_count > 1 || d.cube) return false;
    if (s.mip >= std::max(1u, d.mip_levels) || s.slice >= std::max(1u, d.array_size)) return false;
    const u32 tw = std::max(1u, d.width >> s.mip), th = std::max(1u, d.height >> s.mip);
    const u32 pw = s.layout == VideoLayout::Yuy2 ? tw * 2 : tw;
    if (s.width == 0 || s.height == 0 || (s.width != pw && !(s.layout == VideoLayout::Yuy2 && s.width + 1 == pw)) ||
        s.height != th)
        return false;
    const i32* r = s.rect;
    return r[0] >= 0 && r[1] >= 0 && r[2] > r[0] && r[3] > r[1] && r[2] <= static_cast<i32>(s.width) &&
           r[3] <= static_cast<i32>(s.height);
}

bool same_chroma_grid(VideoLayout a, VideoLayout b) {
    const auto grid = [](VideoLayout l) {
        switch (l) {
            case VideoLayout::Nv12:
            case VideoLayout::P010: return 420;
            case VideoLayout::Yuy2: return 422;
            default: return 444;
        }
    };
    return grid(a) == grid(b) && grid(a) != 444;
}

}  // namespace

bool MetalDevice::ensure_video_convert(PixelFormat color_format) {
    if (m_video_vb == nullptr) {
        constexpr float k_quad[] = {
            -1.0f, 1.0f, 0.0f, 0.0f, 1.0f,  1.0f, 1.0f, 0.0f,
            -1.0f, -1.0f, 0.0f, 1.0f, -1.0f, -1.0f, 0.0f, 1.0f,
            1.0f,  1.0f, 1.0f, 0.0f, 1.0f,  -1.0f, 1.0f, 1.0f,
        };
        BackendBufferDesc vb{};
        vb.byte_width = sizeof(k_quad);
        vb.vertex_buffer = true;
        m_video_vb = create_buffer(vb, k_quad);
        if (m_video_vb == nullptr || !m_video_vb->valid()) {
            m_video_vb.reset();
            return false;
        }
    }
    const u32 key = static_cast<u32>(color_format);
    if (m_video_pipelines[key] != nullptr) return true;
    BackendPipelineDesc desc{};
    desc.vertex_shader_msl = kVideoConvertMsl;
    desc.fragment_shader_msl = kVideoConvertMsl;
    desc.vertex_attributes = {
        {0, 0, BackendVertexFormat::Float2, 0},
        {1, 8, BackendVertexFormat::Float2, 0},
    };
    desc.vertex_buffer_strides[0] = 16;
    desc.vertex_stride = 16;
    desc.color_format = color_format;
    desc.blend_enabled = false;
    desc.color_write_mask = 0xF;
    desc.sample_count = 1;
    desc.cache_key = 0x56434F4E00000000ull ^ static_cast<u64>(key);
    // Exact arithmetic: the quantisation must round as the CPU path does.
    desc.fragment_math_mode = BackendMathMode::Safe;
    auto pipeline = create_pipeline(desc);
    if (pipeline == nullptr || !pipeline->valid()) return false;
    m_video_pipelines[key] = std::move(pipeline);
    return true;
}

BackendTexture2D* MetalDevice::video_scratch(const BackendTexture2DDesc& like, u32 width, u32 height, bool target) {
    const u64 key = (static_cast<u64>(like.pixel_format) << 40) | (static_cast<u64>(width) << 20) | height |
                    (target ? (1ull << 63) : 0);
    auto& slot = m_video_scratch[key];
    if (slot == nullptr) {
        BackendTexture2DDesc d{};
        d.width = width;
        d.height = height;
        d.pixel_format = like.pixel_format;
        d.shader_resource = true;
        d.render_target = target;
        slot = create_texture_2d(d, nullptr, 0);
        if (slot == nullptr || !slot->valid()) {
            slot.reset();
            return nullptr;
        }
    }
    return slot.get();
}

bool MetalDevice::convert_video_planes(const VideoConvertDesc& in) {
    if (!available()) return false;
    if (!side_ok(in.src) || !side_ok(in.dst)) return false;
    if (in.rotation != 0 && in.rotation != 90 && in.rotation != 180 && in.rotation != 270) return false;
    if (in.src.texture == in.dst.texture) return false;
    std::lock_guard<std::mutex> lock(m_video_mu);

    // The source as a shader-readable mip 0 / slice 0 or the given level.
    BackendTexture2D* src = in.src.texture;
    unsigned src_mip = in.src.mip, src_slice = in.src.slice;
    const auto& sd = src->desc();
    const u32 stw = std::max(1u, sd.width >> src_mip), sth = std::max(1u, sd.height >> src_mip);
    if (!sd.shader_resource) {
        BackendTexture2D* scratch = video_scratch(sd, stw, sth, false);
        if (scratch == nullptr ||
            !copy_texture_2d_region(scratch, 0, 0, src, 0, 0, stw, sth, 0, 0, src_mip, src_slice))
            return false;
        src = scratch;
        src_mip = 0;
        src_slice = 0;
    }
    BackendTexture2D* dst = in.dst.texture;
    const auto& dd = dst->desc();
    const u32 dtw = std::max(1u, dd.width >> in.dst.mip), dth = std::max(1u, dd.height >> in.dst.mip);
    BackendTexture2D* target = dst;
    unsigned dst_mip = in.dst.mip, dst_slice = in.dst.slice;
    if (!dd.render_target) {
        target = video_scratch(dd, dtw, dth, true);
        if (target == nullptr) return false;
        dst_mip = 0;
        dst_slice = 0;
    }

    VideoConvertConstants k{};
    for (int i = 0; i < 4; ++i) {
        k.src_rect[i] = static_cast<float>(in.src.rect[i]);
        k.dst_rect[i] = static_cast<float>(in.dst.rect[i]);
    }
    k.border[0] = static_cast<float>((in.border_argb >> 16) & 0xFF) / 255.0f;
    k.border[1] = static_cast<float>((in.border_argb >> 8) & 0xFF) / 255.0f;
    k.border[2] = static_cast<float>(in.border_argb & 0xFF) / 255.0f;
    k.border[3] = static_cast<float>(in.border_argb >> 24) / 255.0f;
    matrix_coefficients(in.src.matrix, k.coef[0], k.coef[1]);
    matrix_coefficients(in.dst.matrix, k.coef[2], k.coef[3]);
    // RGB has no matrix: both sides of an RGB-to-YUV conversion use the YUV side's.
    if (in.src.layout == VideoLayout::Rgb) k.coef[0] = k.coef[2], k.coef[1] = k.coef[3];
    if (in.dst.layout == VideoLayout::Rgb) k.coef[2] = k.coef[0], k.coef[3] = k.coef[1];
    k.layout[0] = static_cast<u32>(in.src.layout);
    k.layout[1] = static_cast<u32>(in.dst.layout);
    k.layout[3] = in.rotation;
    k.flags[0] = in.mirror_h ? 1u : 0u;
    k.flags[1] = in.mirror_v ? 1u : 0u;
    // pixel_convert h_cosited / v_cosited: 0 is the MPEG-2 default.
    const auto hcos = [](u32 s) { return s == 0 || (s & 0x4) != 0; };
    const auto vcos = [](u32 s) { return s != 0 && (s & 0x2) != 0; };
    k.flags[2] = (hcos(in.src.chroma_siting) ? 1u : 0u) | (vcos(in.src.chroma_siting) ? 2u : 0u) |
                 (hcos(in.dst.chroma_siting) ? 4u : 0u) | (vcos(in.dst.chroma_siting) ? 8u : 0u);
    const bool geometry = in.rotation != 0 || in.mirror_h || in.mirror_v || in.src.width != in.dst.width ||
                          in.src.height != in.dst.height || in.src.rect[0] != 0 || in.src.rect[1] != 0 ||
                          in.src.rect[2] != static_cast<i32>(in.src.width) ||
                          in.src.rect[3] != static_cast<i32>(in.src.height) || in.dst.rect[0] != 0 ||
                          in.dst.rect[1] != 0 || in.dst.rect[2] != static_cast<i32>(in.dst.width) ||
                          in.dst.rect[3] != static_cast<i32>(in.dst.height);
    k.flags[3] = !geometry && same_chroma_grid(in.src.layout, in.dst.layout) &&
                         in.src.chroma_siting == in.dst.chroma_siting && in.src.matrix == in.dst.matrix
                     ? 1u
                     : 0u;
    k.range[0] = in.src.full_range ? 1u : 0u;
    k.range[1] = in.dst.full_range ? 1u : 0u;
    k.range[2] = in.src.layout == VideoLayout::P010 ? 10u : 8u;
    k.range[3] = in.dst.layout == VideoLayout::P010 ? 10u : 8u;
    k.size[0] = in.src.width;
    k.size[1] = in.src.height;
    k.size[2] = in.dst.width;
    k.size[3] = in.dst.height;
    k.rgb[0] = in.src.opaque ? 1u : 0u;
    k.rgb[1] = in.dst.opaque ? 1u : 0u;
    k.rgb[2] = in.dst.rgb_bits;

    // Source bindings: one texture, or a planar texture's luma and chroma views.
    BackendDrawCall base{};
    base.topology = BackendPrimitiveTopology::TriangleList;
    base.vertex_count = 6;
    base.cull_mode = BackendCullMode::None;
    base.depth_test_enabled = false;
    base.depth_write_enabled = false;
    const bool planar_src = in.src.layout == VideoLayout::Nv12 || in.src.layout == VideoLayout::P010;
    for (int t = 0; t < 2; ++t) {
        base.textures[t] = src;
        base.texture_views[t].dimension = BackendTextureViewDimension::Texture2D;
        base.texture_views[t].most_detailed_mip = src_mip;
        base.texture_views[t].mip_levels = 1;
        base.texture_views[t].first_array_slice = src_slice;
        base.texture_views[t].array_size = 1;
    }
    if (planar_src) {
        const bool p010 = in.src.layout == VideoLayout::P010;
        base.texture_views[0].pixel_format = p010 ? PixelFormat::R16Unorm : PixelFormat::R8Unorm;
        base.texture_views[1].pixel_format = p010 ? PixelFormat::RG16Unorm : PixelFormat::RG8Unorm;
    }

    struct Pass {
        PixelFormat format;
        PixelFormat view;
        u32 width, height, plane;
    };
    Pass passes[2];
    int count = 0;
    switch (in.dst.layout) {
        case VideoLayout::Nv12:
            passes[count++] = {PixelFormat::R8Unorm, PixelFormat::R8Unorm, dtw, dth, 0};
            passes[count++] = {PixelFormat::RG8Unorm, PixelFormat::RG8Unorm, dtw / 2, dth / 2, 1};
            break;
        case VideoLayout::P010:
            passes[count++] = {PixelFormat::R16Unorm, PixelFormat::R16Unorm, dtw, dth, 0};
            passes[count++] = {PixelFormat::RG16Unorm, PixelFormat::RG16Unorm, dtw / 2, dth / 2, 1};
            break;
        default:
            passes[count++] = {dd.pixel_format, PixelFormat::Unknown, dtw, dth, 0};
            break;
    }
    for (int i = 0; i < count; ++i) {
        const Pass& p = passes[i];
        if (p.width == 0 || p.height == 0) continue;
        if (!ensure_video_convert(p.format)) return false;
        BackendPipeline* pipeline = m_video_pipelines[static_cast<u32>(p.format)].get();
        BackendRenderPassDesc pass_desc{};
        pass_desc.color_targets[0] = target;
        pass_desc.color_formats[0] = p.view;
        pass_desc.color_levels[0] = dst_mip;
        pass_desc.color_slices[0] = dst_slice;
        pass_desc.color_array_sizes[0] = 1;
        pass_desc.preserve_color_contents = false;  // every texel is drawn
        auto pass = create_render_pass_standalone(pass_desc);
        if (pass == nullptr || !pass->valid()) return false;
        k.layout[2] = p.plane;
        BackendDrawCall call = base;
        call.pipeline = pipeline;
        call.vertex_buffer = m_video_vb.get();
        call.fragment_constants = &k;
        call.fragment_constants_size = sizeof(k);
        call.viewport = {0.0f, 0.0f, static_cast<float>(p.width), static_cast<float>(p.height), 0.0f, 1.0f};
        call.scissor_enabled = true;
        call.scissor = {0, 0, static_cast<int>(p.width), static_cast<int>(p.height)};
        const bool drawn = pass->draw(call);
        const bool ended = pass->end();
        if (!drawn || !ended) return false;
    }
    if (target != dst &&
        !copy_texture_2d_region(dst, 0, 0, target, 0, 0, dtw, dth, in.dst.mip, in.dst.slice, 0, 0))
        return false;
    return true;
}

}  // namespace vitreo::graphics
