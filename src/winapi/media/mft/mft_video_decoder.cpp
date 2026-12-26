// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_video_decoder.hpp"

#include "media/codec/yuv_convert.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_companions.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"

#include <atomic>

#include <algorithm>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

namespace vitreo::winapi::inline mft {

using namespace mft;
using vitreo::media::DecodedImage;
using vitreo::media::DecodedPicture;
using vitreo::media::PictureFormat;

namespace {

constexpr u32 kFourccHevc = 0x43564548u;      // FCC('HEVC'): "mfguid::MF_MT_ORIGINAL_4CC -> u32=fourcc:HEVC"
constexpr u32 kInterlaceProgressive = 2;      // MFVideoInterlace_Progressive
constexpr u32 kInterlaceMixed = 7;            // MFVideoInterlace_MixedInterlaceOrProgressive ("u32=7")
constexpr u32 kNominal0255 = 1;               // MFNominalRange_0_255
constexpr u32 kNominal16235 = 2;              // MFNominalRange_16_235
constexpr u64 kUnconfiguredW = 1920, kUnconfiguredH = 1088;  // "unconfigured GetOutputStreamInfo ... size=4177920"

std::optional<std::pair<u32, u32>> pair_of(const mfconv::Items& t, const MfGuid& k) {
    auto v = mfconv::get_u64(t, k);
    if (!v) return std::nullopt;
    return std::make_pair(static_cast<u32>(*v >> 32), static_cast<u32>(*v));
}

std::optional<vitreo::media::codec::YuvTarget> target_of(const MfGuid& st) {
    using vitreo::media::codec::YuvTarget;
    if (st == MFVideoFormat_NV12) return YuvTarget::Nv12;
    if (st == MFVideoFormat_YV12) return YuvTarget::Yv12;
    if (st == MFVideoFormat_IYUV || st == MFVideoFormat_I420) return YuvTarget::Iyuv;
    if (st == MFVideoFormat_YUY2) return YuvTarget::Yuy2;
    if (st == MFVideoFormat_P010) return YuvTarget::P010;
    if (st == MFVideoFormat_AYUV) return YuvTarget::Ayuv;
    if (st == MFVideoFormat_Y210) return YuvTarget::Y210;
    if (st == MFVideoFormat_Y410) return YuvTarget::Y410;
    return std::nullopt;
}

// MFVideoArea {MFOffset OffsetX {WORD fract; short value}, OffsetY, SIZE {LONG cx, cy}}: 16 bytes.
std::vector<u8> area_blob(u32 x, u32 y, u32 w, u32 h) {
    std::vector<u8> b(16, 0);
    const u16 xs = static_cast<u16>(x), ys = static_cast<u16>(y);
    std::memcpy(b.data() + 2, &xs, 2);
    std::memcpy(b.data() + 6, &ys, 2);
    std::memcpy(b.data() + 8, &w, 4);
    std::memcpy(b.data() + 12, &h, 4);
    return b;
}

// The coded-size picture VideoToolbox does not produce: it returns the
// cropped picture, so the padding columns / rows repeat the last decoded
// sample of each row / the last row.
class PaddedImage final : public DecodedImage {
public:
    PaddedImage(const DecodedImage& src, u32 w, u32 h) : m_w(w), m_h(h), m_bps(src.bytes_per_sample()) {
        const u32 sw = src.width(), sh = src.height();
        m_pitch[0] = u64{w} * m_bps;
        m_pitch[1] = u64{(w + 1) / 2} * 2 * m_bps;
        m_plane[0].resize(m_pitch[0] * h);
        m_plane[1].resize(m_pitch[1] * ((h + 1) / 2));
        for (u32 r = 0; r < h; ++r) {
            const u8* s = src.plane(0) + u64{std::min(r, sh - 1)} * src.pitch(0);
            u8* d = m_plane[0].data() + u64{r} * m_pitch[0];
            std::memcpy(d, s, u64{sw} * m_bps);
            for (u32 x = sw; x < w; ++x) std::memcpy(d + u64{x} * m_bps, s + u64{sw - 1} * m_bps, m_bps);
        }
        const u32 scw = (sw + 1) / 2, sch = (sh + 1) / 2, cw = (w + 1) / 2, ch = (h + 1) / 2;
        const u32 cs = 2 * m_bps;  // one CbCr pair
        for (u32 r = 0; r < ch; ++r) {
            const u8* s = src.plane(1) + u64{std::min(r, sch - 1)} * src.pitch(1);
            u8* d = m_plane[1].data() + u64{r} * m_pitch[1];
            std::memcpy(d, s, u64{scw} * cs);
            for (u32 x = scw; x < cw; ++x) std::memcpy(d + u64{x} * cs, s + u64{scw - 1} * cs, cs);
        }
    }
    [[nodiscard]] const u8* plane(u32 i) const override { return m_plane[i ? 1 : 0].data(); }
    [[nodiscard]] u32 pitch(u32 i) const override { return static_cast<u32>(m_pitch[i ? 1 : 0]); }
    [[nodiscard]] u32 width() const override { return m_w; }
    [[nodiscard]] u32 height() const override { return m_h; }
    [[nodiscard]] u8 bytes_per_sample() const override { return m_bps; }

private:
    u32 m_w, m_h;
    u8 m_bps;
    u64 m_pitch[2]{};
    std::vector<u8> m_plane[2];
};

// NV12 / P010: the padding columns and rows of a coded-size picture, written
// after the decoded w x h part (the same samples PaddedImage gives).
void pad_biplanar(u8* dst, i64 pitch, u32 plane_rows, u32 sw, u32 sh, u32 w, u32 h, u32 bps) {
    auto row = [&](u8* base, u32 r) { return base + static_cast<i64>(r) * pitch; };
    for (u32 r = 0; r < sh; ++r) {
        u8* d = row(dst, r);
        for (u32 x = sw; x < w; ++x) std::memcpy(d + u64{x} * bps, d + u64{sw - 1} * bps, bps);
    }
    for (u32 r = sh; r < h; ++r) std::memcpy(row(dst, r), row(dst, sh - 1), u64{w} * bps);
    u8* uv = dst + static_cast<i64>(plane_rows) * pitch;
    const u32 scw = (sw + 1) / 2, sch = (sh + 1) / 2, cw = (w + 1) / 2, ch = (h + 1) / 2, cs = 2 * bps;
    for (u32 r = 0; r < sch; ++r) {
        u8* d = row(uv, r);
        for (u32 x = scw; x < cw; ++x) std::memcpy(d + u64{x} * cs, d + u64{scw - 1} * cs, cs);
    }
    for (u32 r = sch; r < ch; ++r) std::memcpy(row(uv, r), row(uv, sch - 1), u64{cw} * cs);
}

// The w x h picture into guest memory at data: straight into the guest's
// pages when the whole image is writable there (bytes yuv_write does not
// reach, the row padding past the picture, are zeroed as the staging path
// leaves them), else staged and copied with write_bytes (at most limit
// bytes). A picture smaller than w x h is padded (design deviation).
// S_OK, E_FAIL when the picture cannot be converted, E_POINTER when the guest
// range cannot be written.
u32 write_picture(GuestMemory& mem, const vitreo::media::DecodedImage* img, u32 w, u32 h, vitreo::media::codec::YuvTarget t,
                   GuestAddr data, i64 row_pitch, u64 image_bytes, u64 limit) {
    using vitreo::media::codec::YuvTarget;
    if (!img) return kEFail;
    const bool biplanar = t == YuvTarget::Nv12 || t == YuvTarget::P010;
    const bool needs_pad = img->width() < w || img->height() < h;
    std::unique_ptr<PaddedImage> padded;
    const vitreo::media::DecodedImage* src = img;
    if (needs_pad && !biplanar) {
        padded = std::make_unique<PaddedImage>(*img, w, h);
        src = padded.get();
    }
    auto render = [&](u8* dst) {
        if (needs_pad && biplanar) {
            const u32 sw = std::min(img->width(), w), sh = std::min(img->height(), h);
            if (!vitreo::media::codec::yuv_write(*img, sw, sh, t, dst, row_pitch, h)) return false;
            pad_biplanar(dst, row_pitch, h, sw, sh, w, h, t == YuvTarget::P010 ? 2 : 1);
            return true;
        }
        return vitreo::media::codec::yuv_write(*src, w, h, t, dst, row_pitch, h);
    };
    if (image_bytes <= limit) {
        if (Byte* direct = mem.host_ptr_store(data, static_cast<usize>(image_bytes))) {
            if (static_cast<u64>(row_pitch) > vitreo::media::codec::yuv_min_pitch(t, w)) std::memset(direct, 0, image_bytes);
            return render(reinterpret_cast<u8*>(direct)) ? kSOk : kEFail;
        }
    }
    std::vector<u8> host(image_bytes, 0);
    if (!render(host.data())) return kEFail;
    const u64 n = std::min<u64>(host.size(), limit);
    return mem.write_bytes(data, host.data(), n).is_err() ? kEPointer : kSOk;
}

}  // namespace

// ---- H.273 -> mfobjects.h (MFVideoPrimaries, MFVideoTransferFunction, MFVideoTransferMatrix)
std::optional<u32> mft_mf_primaries(u8 c) {
    switch (c) {
        case 1: return 2;    // BT.709 -> MFVideoPrimaries_BT709
        case 4: return 3;    // BT.470 System M -> _BT470_2_SysM
        case 5: return 4;    // BT.470 B/G -> _BT470_2_SysBG
        case 6: return 5;    // SMPTE 170M -> _SMPTE170M
        case 7: return 6;    // SMPTE 240M -> _SMPTE240M
        case 9: return 9;    // BT.2020 -> _BT2020
        case 10: return 10;  // SMPTE ST 428 (CIE XYZ) -> _XYZ
        case 11: return 11;  // SMPTE RP 431 (DCI-P3) -> _DCI_P3
        case 22: return 7;   // EBU Tech 3213 -> _EBU3213
        default: return std::nullopt;
    }
}
std::optional<u32> mft_mf_transfer(u8 c) {
    switch (c) {
        case 1: case 6: case 14: return 5;  // BT.709 curve -> MFVideoTransFunc_709
        case 4: return 4;                   // gamma 2.2 -> _22
        case 5: return 8;                   // gamma 2.8 -> _28
        case 7: return 6;                   // SMPTE 240M -> _240M
        case 8: return 1;                   // linear -> _10
        case 9: return 9;                   // log 100:1 -> _Log_100
        case 10: return 10;                 // log 316:1 -> _Log_316
        case 13: return 7;                  // IEC 61966-2-1 -> _sRGB
        case 15: return 13;                 // BT.2020 12-bit -> _2020
        case 16: return 15;                 // SMPTE ST 2084 -> _2084
        case 17: return 14;                 // SMPTE ST 428 -> _26
        case 18: return 16;                 // ARIB STD-B67 -> _HLG
        default: return std::nullopt;
    }
}
std::optional<u32> mft_mf_matrix(u8 c) {
    switch (c) {
        case 1: return 1;          // BT.709 -> MFVideoTransferMatrix_BT709
        case 5: case 6: return 2;  // BT.601 -> _BT601
        case 7: return 3;          // SMPTE 240M -> _SMPTE240M
        case 9: return 4;          // BT.2020 non-constant -> _BT2020_10
        case 10: return 5;         // BT.2020 constant -> _BT2020_12
        default: return std::nullopt;
    }
}

MfVideoDecoderMft::MfVideoDecoderMft(MfPlatManager& mgr, const MftVideoProfile& profile,
                                     std::unique_ptr<vitreo::media::IVideoDecoder> dec)
    : MfTransformObject(mgr.runtime()),
      m_mgr(mgr),
      m_profile(profile),
      m_d3d(std::make_shared<MftD3DOutput>(mgr)),
      m_dec(std::move(dec)) {}

MfVideoDecoderMft::~MfVideoDecoderMft() = default;

namespace {
std::atomic<u64> g_cpu_plane_copies{0};
}  // namespace

u64 MfVideoDecoderMft::cpu_plane_copies() { return g_cpu_plane_copies.load(); }

u32 MfVideoDecoderMft::create(MfPlatManager& mgr, const MftVideoProfile& profile, Marshaler& m, const MfGuid& iid,
                              GuestAddr out) {
    if (out == 0) return kEPointer;
    auto obj = std::make_shared<MfVideoDecoderMft>(mgr, profile, vitreo::media::create_video_decoder(profile.codec));
    std::optional<MfIface> face = iid == kIID_IUnknown ? std::optional<MfIface>(MfIface::Transform) : obj->query(iid);
    if (!face) {
        (void)m.write_ptr(out, 0);
        return kENoInterface;
    }
    const GuestAddr cell = mgr.table().create(m, obj, MfIface::Transform);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return kEOutOfMemory;
    }
    obj->ensure_attributes(m);
    // The creation reference is the caller's.
    const GuestAddr ret = *face == MfIface::Transform ? cell : mgr.table().cell_for(m, obj, *face);
    (void)m.write_ptr(out, ret);
    return ret ? kSOk : kEOutOfMemory;
}

void MfVideoDecoderMft::ensure_attributes(Marshaler& m) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (m_attrs) return;
    m_attrs = std::make_shared<MfAttributeObject>(rt());
    for (const auto& [k, v] : m_profile.attributes) m_attrs->attrs.set_u32(m, k, v);
    m_attrs_cell = rt().table.create(m, m_attrs, MfIface::Attributes);
    if (!m_profile.companions.empty() && m_profile.companions.front() == MfIface::CodecApi)
        m_codec_api = std::make_unique<MftCodecApi>(m_attrs->attrs, h264_codec_properties());
}

void MfVideoDecoderMft::on_final_release(Marshaler& m) {
    GuestAddr attrs = 0, d3d = 0;
    std::shared_ptr<MfAttributeObject> out_attrs;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        attrs = m_attrs_cell;
        d3d = m_d3d_manager;
        m_attrs_cell = m_d3d_manager = 0;
        m_codec_api.reset();
        out_attrs = std::move(m_out_attrs);
    }
    m_d3d->detach(m);  // outstanding samples stay valid
    if (out_attrs) (void)rt().table.release_object(m, out_attrs);
    {
        // Destroying the VideoToolbox session waits for the frames it owes.
        std::lock_guard<std::mutex> lock(m_decode_mu);
        m_dec.reset();
    }
    if (d3d) (void)rt().release(m, d3d);
    if (attrs) (void)rt().release(m, attrs);
}

u64 MfVideoDecoderMft::rate_support_call(u32 slot, Marshaler& m) {
    // IMFRateSupport (mfidl.h: GetSlowestRate 3, GetFastestRate 4,
    // IsRateSupported 5) as mf_m6_session_probe "== Session rate
    // components" records the H.264 decoder: slowest 0 in every direction,
    // fastest 3.0 forward unthinned, 128 thinned, -128 reverse thinned,
    // reverse unthinned MF_E_REVERSE_UNSUPPORTED with *pflRate untouched.
    constexpr u32 kReverse = 1, kReverseUnsupported = 0xC00D36D2u;
    auto write_rate = [&m](GuestAddr p, float f) -> u32 {
        if (p == 0) return 0x80004003u;  // E_POINTER
        u32 bits = 0;
        std::memcpy(&bits, &f, 4);
        return m.write_u32(p, bits).is_ok() ? 0u : 0x80004003u;
    };
    auto fastest = [](u32 dir, bool thin, float& out) -> u32 {
        if (dir == kReverse && !thin) return kReverseUnsupported;
        out = dir == kReverse ? -128.0f : (thin ? 128.0f : 3.0f);
        return 0;
    };
    switch (slot) {
        case 3:  // GetSlowestRate(MFRATE_DIRECTION, BOOL, float*)
            return write_rate(m.arg_ptr(3), 0.0f);
        case 4: {  // GetFastestRate
            float f = 0.0f;
            const u32 hr = fastest(m.arg32(1), m.arg32(2) != 0, f);
            if (hr) return hr;
            return write_rate(m.arg_ptr(3), f);
        }
        case 5: {  // IsRateSupported(BOOL, float, float*)
            // Not recorded: the nearest supported rate written when the rate
            // is outside the range above (Learn IsRateSupported).
            float nearest = 0.0f;
            const u32 hr = check_rate(m.arg32(1) != 0, m.arg_f32(2), nearest);
            if (const GuestAddr out = m.arg_ptr(3)) (void)write_rate(out, nearest);
            return hr;
        }
        default:
            return kENotImpl;
    }
}

u32 MfVideoDecoderMft::check_rate(bool thin, float rate, float& nearest) {
    constexpr u32 kUnsupportedRate = 0xC00D36D0u;
    // A session over it alone answers unthinned reverse with
    // MF_E_UNSUPPORTED_RATE ("v.mp4 running IsRateSupported(0, -1.000) ->
    // c00d36d0"), where GetFastestRate says MF_E_REVERSE_UNSUPPORTED;
    // mf_m6_mft_service_probe "H264 rate control SetRate(0, -3.000) -> c00d36d0".
    if (rate < 0.0f && !thin) {
        nearest = 0.0f;
        return kUnsupportedRate;
    }
    const float fastest = rate < 0.0f ? -128.0f : (thin ? 128.0f : 3.0f);
    if (std::fabs(rate) > std::fabs(fastest)) {
        nearest = fastest;
        return kUnsupportedRate;  // "SetRate(0, 1000.000) -> c00d36d0", "SetRate(1, 200.000) -> c00d36d0"
    }
    nearest = rate;
    return 0;
}

u64 MfVideoDecoderMft::rate_control_call(u32 slot, Marshaler& m) {
    // IMFRateControl (mfidl.h: SetRate 3, GetRate 4) as
    // mf_m6_mft_service_probe{64,32} "== MFT GetService" records the H.264
    // decoder: a rate inside IsRateSupported's range is kept (0 included:
    // "SetRate(1, 0.000) -> 00000000 then GetRate -> ... thin=1 rate=0.000"),
    // any other is MF_E_UNSUPPORTED_RATE with the previous rate kept;
    // GetRate needs both outputs ("GetRate(NULL, &rate) -> 80004003
    // rate=99.000", "GetRate(&thin, NULL) -> 80004003 thin=7").
    switch (slot) {
        case 3: {  // SetRate(BOOL fThin, float flRate)
            const bool thin = m.arg32(1) != 0;
            const float rate = m.arg_f32(2);
            float nearest = 0.0f;
            if (const u32 hr = check_rate(thin, rate, nearest)) return hr;
            std::lock_guard<std::mutex> lock(m_rate_mu);
            m_rate_thin = thin;
            m_rate = rate;
            return 0;
        }
        case 4: {  // GetRate(BOOL* pfThin, float* pflRate)
            const GuestAddr pthin = m.arg_ptr(1), prate = m.arg_ptr(2);
            if (pthin == 0 || prate == 0) return 0x80004003u;  // E_POINTER, nothing written
            bool thin = false;
            float rate = 0.0f;
            {
                std::lock_guard<std::mutex> lock(m_rate_mu);
                thin = m_rate_thin;
                rate = m_rate;
            }
            u32 bits = 0;
            std::memcpy(&bits, &rate, 4);
            if (m.write_u32(pthin, thin ? 1u : 0u).is_err() || m.write_u32(prate, bits).is_err()) return 0x80004003u;
            return 0;
        }
        default:
            return kENotImpl;
    }
}

u64 MfVideoDecoderMft::call_companion(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::CodecApi:
            return m_codec_api ? m_codec_api->call(slot, m) : kENotImpl;
        case MfIface::QualityAdvise:
        case MfIface::QualityAdvise2:
            return mft_quality_advise_call(m_profile, slot, m);
        case MfIface::RealTimeClient:
        case MfIface::RealTimeClientEx:
            return mft_realtime_call(m_profile, iface, slot, m);
        case MfIface::GetService:
            return mft_get_service_call(MftServices::RateControlByQuery, m_mgr.table(), slot, m);
        case MfIface::RateSupport:
            return rate_support_call(slot, m);
        case MfIface::RateControl:
            return rate_control_call(slot, m);
        default:
            return kENotImpl;
    }
}

// ---- types ---------------------------------------------------------------------

MfVideoDecoderMft::Geometry MfVideoDecoderMft::geometry_locked() const {
    Geometry g;
    const auto& f = m_change_pending ? m_change_format : m_out_format;
    if (f) {
        g.format = f;
        g.width = f->coded_width;
        g.height = f->coded_height;
        g.has_size = true;
    } else if (m_in) {
        if (auto s = pair_of(*m_in, mfguid::MF_MT_FRAME_SIZE)) {
            g.width = s->first;
            g.height = s->second;
            g.has_size = true;
        }
    }
    if (m_profile.even_frame_size) {
        g.width = (g.width + 1) & ~1u;
        g.height = (g.height + 1) & ~1u;
    }
    return g;
}

const std::vector<MfGuid>& MfVideoDecoderMft::output_list_locked() const {
    const auto& f = m_change_pending ? m_change_format : m_out_format;
    if (!f) return m_profile.outputs;
    return f->bit_depth > 8 ? m_profile.outputs_after_change_10 : m_profile.outputs_after_change_8;
}

namespace {

// mfguid::MF_MT_DEFAULT_STRIDE / mfguid::MF_MT_SAMPLE_SIZE of a subtype ("after input out N" rows).
struct Layout {
    u32 stride{0};
    u64 size{0};
};
Layout layout_of(const MftVideoProfile& p, const MfGuid& st, u32 w, u32 h) {
    if (p.nv12_sized_types) {
        // HEVC: NV12 values for every subtype but P010 ("HEVC 177x145 out 0 ... 38497").
        const bool wide = st == MFVideoFormat_P010;
        return {wide ? 2 * w : w, (u64{w} * h * 3 / 2) * (wide ? 2 : 1)};
    }
    auto t = target_of(st);
    if (!t) return {};
    const u64 stride = vitreo::media::codec::yuv_min_pitch(*t, w);
    return {static_cast<u32>(stride), vitreo::media::codec::yuv_image_bytes(*t, stride, h)};
}

}  // namespace

mfconv::Items MfVideoDecoderMft::output_type_locked(const MfGuid& st) const {
    const Geometry g = geometry_locked();
    mfconv::Items t;
    mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, MFMediaType_Video);
    mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, st);
    if (g.has_size) {
        const Layout l = layout_of(m_profile, st, g.width, g.height);
        mfconv::put_pair(t, mfguid::MF_MT_FRAME_SIZE, g.width, g.height);
        mfconv::put_u32(t, mfguid::MF_MT_DEFAULT_STRIDE, l.stride);
        mfconv::put_u32(t, mfguid::MF_MT_SAMPLE_SIZE, static_cast<u32>(l.size));
    }
    mfconv::put_u32(t, mfguid::MF_MT_FIXED_SIZE_SAMPLES, 1);
    mfconv::put_u32(t, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
    if (m_in) {
        if (auto r = mfconv::get_u64(*m_in, mfguid::MF_MT_FRAME_RATE)) mfconv::put_u64(t, mfguid::MF_MT_FRAME_RATE, *r);
    }
    u32 par_n = 1, par_d = 1;
    if (g.format && g.format->sar_num && g.format->sar_den) {
        par_n = g.format->sar_num;
        par_d = g.format->sar_den;
    }
    mfconv::put_pair(t, mfguid::MF_MT_PIXEL_ASPECT_RATIO, par_n, par_d);
    // Keys the output types take from the input type (mf_m5_fix_probe "== Fix
    // decoder keys", the MPEG-4 source's native types: "H264 current before
    // output MF_MT_AVG_BITRATE -> 00000000 u32=226270", the input's; "HEVC
    // current before output MF_MT_VIDEO_ROTATION -> u32=0", "... INTERLACE_MODE
    // -> u32=2", the input's, and no MF_MT_AVG_BITRATE although the input has
    // one; the M3 probe's input types carry none of them).
    const auto from_input = [&](const MfGuid& key) -> std::optional<u32> {
        return m_in ? mfconv::get_u32(*m_in, key) : std::nullopt;
    };
    if (m_profile.h264_type_items) {
        mfconv::put_u32(t, MF_MT_VIDEO_ROTATION, from_input(MF_MT_VIDEO_ROTATION).value_or(0));
        mfconv::put_u32(t, mfguid::MF_MT_INTERLACE_MODE, kInterlaceMixed);
        if (auto v = from_input(mfguid::MF_MT_AVG_BITRATE)) mfconv::put_u32(t, mfguid::MF_MT_AVG_BITRATE, *v);
    } else {
        mfconv::put_u32(t, mfguid::MF_MT_VIDEO_NOMINAL_RANGE, kNominal16235);
        mfconv::put_u32(t, mfguid::MF_MT_ORIGINAL_4CC, kFourccHevc);
        if (auto v = from_input(MF_MT_VIDEO_ROTATION)) mfconv::put_u32(t, MF_MT_VIDEO_ROTATION, *v);
        if (auto v = from_input(mfguid::MF_MT_INTERLACE_MODE)) mfconv::put_u32(t, mfguid::MF_MT_INTERLACE_MODE, *v);
    }
    if (g.format) {
        const PictureFormat& f = *g.format;
        // "<C> default current mfguid::MF_MT_MINIMUM_DISPLAY_APERTURE -> area x=0 y=0 w=176 h=144" (all three).
        for (const MfGuid* k : {&mfguid::MF_MT_MINIMUM_DISPLAY_APERTURE, &mfguid::MF_MT_GEOMETRIC_APERTURE, &mfguid::MF_MT_PAN_SCAN_APERTURE})
            mfconv::put_blob(t, *k, area_blob(f.crop_left, f.crop_top, f.display_width, f.display_height));
        // "H264 default current mfguid::MF_MT_VIDEO_NOMINAL_RANGE -> u32=2", "H264 vui current ... u32=1".
        mfconv::put_u32(t, mfguid::MF_MT_VIDEO_NOMINAL_RANGE,
                        f.color.signal_type_present && f.color.full_range ? kNominal0255 : kNominal16235);
        if (f.color.description_present) {
            // "H264 vui current mfguid::MF_MT_VIDEO_PRIMARIES -> u32=2 / TRANSFER 5 / YUV_MATRIX 1".
            if (auto v = mft_mf_primaries(f.color.primaries)) mfconv::put_u32(t, mfguid::MF_MT_VIDEO_PRIMARIES, *v);
            if (auto v = mft_mf_transfer(f.color.transfer)) mfconv::put_u32(t, mfguid::MF_MT_TRANSFER_FUNCTION, *v);
            if (auto v = mft_mf_matrix(f.color.matrix)) mfconv::put_u32(t, mfguid::MF_MT_YUV_MATRIX, *v);
        }
        if (m_profile.h264_type_items && !f.progressive) mfconv::put_u32(t, mfguid::MF_MT_INTERLACE_MODE, kInterlaceMixed);
        (void)kInterlaceProgressive;
    }
    return t;
}

u32 MfVideoDecoderMft::publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out) {
    auto obj = std::make_shared<MfMediaTypeObject>(rt());
    obj->attrs.assign(m, items);
    return m_mgr.publish(m, obj, MfIface::MediaType, out);
}

u32 MfVideoDecoderMft::get_available_type(Marshaler& m, bool input, u32 index, GuestAddr out) {
    mfconv::Items t;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (input) {
            // "<C> in N": major + subtype; "input available 2 -> c00d36b9".
            if (index >= m_profile.inputs.size()) return kMfENoMoreTypes;
            mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, MFMediaType_Video);
            mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, m_profile.inputs[index]);
        } else {
            if (!m_in) return kMfETransformTypeNotSet;  // "GetOutputAvailableType(0,0) before input -> c00d6d60"
            const auto list = offered_outputs_locked();
            if (index >= list.size()) return kMfENoMoreTypes;
            t = output_type_locked(list[index]);
        }
    }
    return publish_type(m, t, out);
}

u32 MfVideoDecoderMft::get_current_type(Marshaler& m, bool input, GuestAddr out) {
    mfconv::Items t;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        const auto& cur = input ? m_in : m_out;
        if (!cur) return kMfETransformTypeNotSet;  // "GetInputCurrentType before set -> c00d6d60"
        t = *cur;
    }
    return publish_type(m, t, out);
}

u32 MfVideoDecoderMft::validate_input(const mfconv::Items& t) const {
    const auto major = mfconv::get_guid(t, mfguid::MF_MT_MAJOR_TYPE);
    const auto sub = mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE);
    // "SetInputType bogus subtype -> c00d36b4", "audio major -> c00d36b4".
    if (!major || *major != MFMediaType_Video || !sub) return kMfEInvalidMediaType;
    if (std::find(m_profile.inputs.begin(), m_profile.inputs.end(), *sub) == m_profile.inputs.end())
        return kMfEInvalidMediaType;
    const auto size = pair_of(t, mfguid::MF_MT_FRAME_SIZE);
    // HEVC: a frame rate without a frame size is refused ("HEVC hevc_a input
    // without frame size configure -> c00d36e6") while a type with neither is
    // accepted ("HEVC SetInputType partial (major+subtype) -> 00000000").
    if (!size && m_profile.input_needs_frame_size && mfconv::get_u64(t, mfguid::MF_MT_FRAME_RATE))
        return kMfEAttributeNotFound;
    if (size && m_profile.size_limited) {
        // "SetInputType 8193x16 -> c00d36b4", "8192x8192 -> c00d36b4"; 8192x4320,
        // 4320x8192, 16x4321 accepted: width and height at most 8192 and at most
        // 8192*4320 luma samples.
        const u64 w = size->first, h = size->second;
        if (w > 8192 || h > 8192 || w * h > u64{8192} * 4320) return kMfEInvalidMediaType;
    }
    return kSOk;
}

u32 MfVideoDecoderMft::validate_output_locked(const mfconv::Items& t) const {
    const auto major = mfconv::get_guid(t, mfguid::MF_MT_MAJOR_TYPE);
    const auto sub = mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE);
    if (!major || *major != MFMediaType_Video || !sub) return m_profile.invalid_output_hr;
    // HEVC in D3D mode: "D3D mode MFVideoFormat_YV12 SetOutputType -> c00d36b9";
    // P010 passes even before the stream ("SetOutputType(P010 ...) before the stream -> 00000000").
    if (m_profile.d3d_texture_types_only && m_d3d->active() && !MftD3DOutput::texture_subtype(*sub))
        return kMfENoMoreTypes;
    const auto& list = output_list_locked();
    if (std::find(list.begin(), list.end(), *sub) == list.end()) return m_profile.invalid_output_hr;
    if (auto s = pair_of(t, mfguid::MF_MT_FRAME_SIZE)) {
        const Geometry g = geometry_locked();
        if (g.has_size && (s->first != g.width || s->second != g.height)) return m_profile.invalid_output_hr;
    }
    return kSOk;
}

u32 MfVideoDecoderMft::set_type(Marshaler& m, bool input, GuestAddr type, u32 flags) {
    if ((flags & ~kMftSetTypeTestOnly) != 0) return kEInvalidArg;
    const bool test = (flags & kMftSetTypeTestOnly) != 0;
    std::optional<mfconv::Items> items;
    if (type != 0) {
        u32 hr = kSOk;
        items = m_mgr.types().read_type(m, type, hr);
        if (!items) return hr;
    }
    std::lock_guard<std::mutex> lock(m_mu);
    if (input) {
        if (!items) {
            // SetInputType(NULL) clears the input type; the output type stays
            // ("SetInputType(NULL) after output set -> 00000000",
            //  "GetOutputCurrentType after input cleared -> 00000000").
            if (!test) m_in.reset();
            return kSOk;
        }
        const u32 hr = validate_input(*items);
        if (hr != kSOk || test) return hr;  // "SetInputType TEST_ONLY 176x144" leaves no type
        if (m_dec && m_dec->held() != 0) return kMfETransformCannotChangeMediatypeWhileProcessing;
        if (m_profile.normalise_current_types) {
            // "H264 input current count -> 9".
            mfconv::put_u32(*items, MF_MT_COMPRESSED, 1);
            mfconv::put_u32(*items, mfguid::MF_MT_DEFAULT_STRIDE, 0);
            mfconv::put_u32(*items, mfguid::MF_MT_AVG_BIT_ERROR_RATE, 0);
            mfconv::put_u32(*items, mfguid::MF_MT_FIXED_SIZE_SAMPLES, 0);
            mfconv::put_u32(*items, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 0);
        }
        m_in = std::move(items);
        m_out_format.reset();
        m_change_format.reset();
        m_change_pending = false;
        m_drain_requested = m_draining = false;
        return kSOk;
    }
    if (!m_in) return kMfETransformTypeNotSet;  // "SetOutputType before input -> c00d6d60"
    if (!items) {
        if (!test) m_out.reset();
        return kSOk;
    }
    const u32 hr = validate_output_locked(*items);
    if (hr != kSOk || test) return hr;
    if (m_profile.normalise_current_types) {
        // "H264 output current count -> 13": + MF_MT_COMPRESSED 0, mfguid::MF_MT_AVG_BIT_ERROR_RATE 0.
        mfconv::put_u32(*items, MF_MT_COMPRESSED, 0);
        mfconv::put_u32(*items, mfguid::MF_MT_AVG_BIT_ERROR_RATE, 0);
    }
    m_out = std::move(items);
    if (m_change_pending) {
        m_out_format = m_change_format;
        m_change_format.reset();
        m_change_pending = false;
    }
    return kSOk;
}

// ---- stream info, status, attributes ---------------------------------------------

u32 MfVideoDecoderMft::get_input_stream_info(Marshaler&, MftInputStreamInfo& out) {
    std::lock_guard<std::mutex> lock(m_mu);
    out.flags = m_profile.input_info_flags;
    if (m_profile.input_info_fixed_size) {
        out.size = m_profile.input_info_fixed_size;  // "H264 * GetInputStreamInfo ... size=4096" in every state
        return kSOk;
    }
    // HEVC: faults before SetInputType on Windows (deviation: TYPE_NOT_SET);
    // then the NV12 size of the input frame size ("HEVC 177x145 GetInputStreamInfo ... size=38497").
    if (!m_in) return kMfETransformTypeNotSet;
    const auto s = pair_of(*m_in, mfguid::MF_MT_FRAME_SIZE);
    out.size = s ? static_cast<u32>(u64{s->first} * s->second * 3 / 2) : 0;
    return kSOk;
}

u32 MfVideoDecoderMft::get_output_stream_info(Marshaler&, MftOutputStreamInfo& out) {
    std::lock_guard<std::mutex> lock(m_mu);
    out.flags = kMftOutputStreamWholeSamples | kMftOutputStreamSingleSamplePerBuffer | kMftOutputStreamFixedSampleSize;
    if (d3d_mode_locked()) {
        // mf_m4_d3d_video_probe: PROVIDES_SAMPLES for every subtype ("H264 h264_a
        // with MFVideoFormat_YV12 GetOutputStreamInfo ... |PROVIDES_SAMPLES
        // size=50688"). H.264's size is the YUY2 size of the output type's
        // frame size (configured 176x144: 50688; 1920x1080: 4147200; after
        // the stream change to the coded 192x144: mf_m7_reader_decoder_probe
        // "D3D_MANAGER MFVideoFormat_NV12 after read transform 0 output stream
        // info -> 00000000 flags=0x107 size=55296"), HEVC's the output type's
        // sample size ("HEVC hevc_a ... size=38016").
        out.flags |= kMftOutputStreamProvidesSamples;
        if (m_profile.d3d_info_display_size) {
            u64 w = 0, h = 0;
            if (auto s = pair_of(*m_out, mfguid::MF_MT_FRAME_SIZE)) {
                w = s->first;
                h = s->second;
            }
            out.size = static_cast<u32>(w * h * 2);
        } else {
            out.size = mfconv::get_u32(*m_out, mfguid::MF_MT_SAMPLE_SIZE).value_or(0);
        }
        return kSOk;
    }
    if (m_profile.output_info_yuy2_size) {
        // H.264: the largest of its types (YUY2) at the frame size, 1920x1088
        // unconfigured ("size=4177920", "input-only ... size=50688", after the
        // change "stream info size=55296").
        // The current output type's frame size wins: while a reported change
        // is not renegotiated the stream info still describes the old type
        // ("H264 h264_change change 2: ProcessOutput again ... -> 80004005").
        u64 w = kUnconfiguredW, h = kUnconfiguredH;
        if (auto s = m_out ? pair_of(*m_out, mfguid::MF_MT_FRAME_SIZE) : std::nullopt) {
            w = s->first;
            h = s->second;
        } else if (const Geometry g = geometry_locked(); g.has_size) {
            w = g.width;
            h = g.height;
        }
        out.size = static_cast<u32>(w * h * 2);
        return kSOk;
    }
    // HEVC: faults until the output type is set (deviation: TYPE_NOT_SET);
    // then the output type's sample size ("HEVC hevc_main10 P010 ... stream info size=76032").
    if (!m_out) return kMfETransformTypeNotSet;
    out.size = mfconv::get_u32(*m_out, mfguid::MF_MT_SAMPLE_SIZE).value_or(0);
    return kSOk;
}

u32 MfVideoDecoderMft::get_attributes(Marshaler& m, GuestAddr out) {
    ensure_attributes(m);
    GuestAddr cell = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        cell = m_attrs_cell;
    }
    if (cell == 0) return kEOutOfMemory;
    rt().add_ref(m, cell);  // the same store on every call ("same")
    (void)m.write_ptr(out, cell);
    return kSOk;
}

u32 MfVideoDecoderMft::get_output_stream_attributes(Marshaler& m, GuestAddr out) {
    // "GetOutputStreamAttributes(0) count -> 00000000 0": an empty store,
    // one per output stream so what the client sets there (MF_SA_D3D11_*,
    // Learn "Supporting Direct3D 11 Video Decoding") reaches the decoder.
    GuestAddr cell = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_out_attrs) {
            auto obj = std::make_shared<MfAttributeObject>(rt());
            if (rt().table.create(m, obj, MfIface::Attributes) == 0) return kEOutOfMemory;
            m_out_attrs = obj;
        }
        cell = rt().table.primary_cell(*m_out_attrs);
    }
    if (cell == 0) return kEOutOfMemory;
    (void)rt().table.add_ref(cell);
    (void)m.write_ptr(out, cell);
    return kSOk;
}

u32 MfVideoDecoderMft::get_input_status(Marshaler& m, GuestAddr flags) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_in) return kMfETransformTypeNotSet;  // "unconfigured GetInputStatus -> c00d6d60"
    // ACCEPT_DATA whenever an input type is set, also after a refusal
    // ("after refusal GetInputStatus -> 00000000 MFT_INPUT_STATUS_ACCEPT_DATA").
    (void)m.write_u32(flags, kMftInputStatusAcceptData);
    return kSOk;
}

u32 MfVideoDecoderMft::get_output_status(Marshaler& m, GuestAddr flags) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_in || !m_out) return kMfETransformTypeNotSet;  // "input-only GetOutputStatus -> c00d6d60"
    (void)m.write_u32(flags, m_profile.output_status_always_ready ? kMftOutputStatusSampleReady : 0);
    return kSOk;
}

u32 MfVideoDecoderMft::set_output_bounds(i64, i64) {
    // H.264 accepts and ignores the bounds; HEVC: "SetOutputBounds -> 80004001".
    return m_profile.set_output_bounds_supported ? kSOk : kENotImpl;
}

u32 MfVideoDecoderMft::process_event(Marshaler&, GuestAddr) {
    return kENotImpl;  // "ProcessEvent(0, MEQualityNotify) -> 80004001"
}

// ---- messages ----------------------------------------------------------------------

u32 MfVideoDecoderMft::process_message(Marshaler& m, u32 message, u64 param) {
    switch (message) {
        case kMftMessageCommandFlush: {
            {
                std::lock_guard<std::mutex> lock(m_decode_mu);
                if (m_dec) m_dec->flush();
            }
            std::lock_guard<std::mutex> lock(m_mu);
            m_drain_requested = m_draining = false;
            m_change_pending = false;
            m_change_format.reset();
            m_inputs.clear();
            m_model.clear();
            m_d3d->cancel_waits();
            return kSOk;
        }
        case kMftMessageCommandDrain: {
            std::unique_lock<std::mutex> lock(m_mu);
            if (!m_in) return kSOk;  // "unconfigured ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0) -> 00000000"
            m_drain_requested = true;
            if (m_profile.accept_input_while_draining) return kSOk;  // H.264: the drain starts at ProcessOutput
            m_draining = true;
            lock.unlock();
            std::lock_guard<std::mutex> dl(m_decode_mu);
            if (m_dec) m_dec->drain();
            return kSOk;
        }
        case kMftMessageSetD3DManager: {
            GuestAddr release = 0;
            u32 hr = kSOk;
            (void)check_device_lost(m);  // D7: a replaced device stays lost across a new manager
            if (param == 0) {
                {
                    std::lock_guard<std::mutex> lock(m_mu);
                    release = m_d3d_manager;  // "SET_D3D_MANAGER(0) -> 00000000"
                    m_d3d_manager = 0;
                }
                m_d3d->detach(m);  // leaves D3D mode at once; outstanding samples stay valid
            } else {
                GuestAddr kept = 0;
                {
                    std::lock_guard<std::mutex> lock(m_mu);
                    kept = m_d3d_manager;
                }
                MftD3DAttach attach;
                hr = mft_probe_d3d_manager(m_profile, rt(), m, static_cast<GuestAddr>(param), kept, &attach);
                if (attach.manager != 0) m_d3d->attach(m, attach.manager, attach.handle);
                std::lock_guard<std::mutex> lock(m_mu);
                m_d3d_manager = kept;
            }
            if (release) (void)rt().release(m, release);
            return hr;
        }
        default:
            // NOTIFY_BEGIN/END_STREAMING, START/END_OF_STREAM, resource, event,
            // marker, tick, drop and output-stream messages, and undefined
            // values: S_OK, no state change ("<C> <state> ProcessMessage(...)
            // -> 00000000"; "NOTIFY_END_OF_STREAM without drain ... outputs 0").
            return kSOk;
    }
}

// ---- streaming -------------------------------------------------------------------------

std::optional<i64> MfVideoDecoderMft::frame_duration_locked() const {
    if (!m_in) return std::nullopt;
    auto r = pair_of(*m_in, mfguid::MF_MT_FRAME_RATE);
    if (!r || r->first == 0 || r->second == 0) return std::nullopt;
    return static_cast<i64>(u64{10'000'000} * r->second / r->first);
}

u32 MfVideoDecoderMft::process_input(Marshaler& m, GuestAddr sample, u32 flags) {
    (void)flags;  // dwFlags is reserved (Learn: must be zero; the decoders ignore it)
    u64 index = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_in) return kMfETransformTypeNotSet;  // "unconfigured ProcessInput AU 0 -> c00d6d60"
        if (m_profile.input_needs_output_type && !m_out) return kMfETransformTypeNotSet;
        if (sample == 0) return m_profile.null_input_sample_hr;
        if (m_drain_requested && !m_profile.accept_input_while_draining) return kMfENotAccepting;
        // H.264 holds nine pictures while no output format has been
        // negotiated ("== Queue depth": NOTACCEPTING=9 with nothing pulled)
        // and none once one has ("== Output buffers ... ready: fed=24" after
        // the change was renegotiated); only while a picture can be pulled,
        // as MF_E_NOTACCEPTING tells the client to call ProcessOutput (Learn
        // "Basic MFT Processing Model").
        // In D3D11 mode with texture outputs the decoder runs behind its
        // input and refuses none (mf_m7_hold_probe "AU 29 ... in -> 00000000"
        // with no output yet).
        if (m_profile.max_held_pictures && !m_out_format && !uses_model_locked() && m_dec &&
            m_dec->held() >= m_profile.max_held_pictures && m_dec->output_due())
            return kMfENotAccepting;
        index = m_next_index++;
    }
    MftInputSample in;
    const u32 rhr = mft_read_input_sample(rt(), m, sample, in);  // guest calls, no lock held
    if (rhr != kSOk) return rhr;
    if (in.buffer_count == 0) return m_profile.input_no_buffers_hr;
    vitreo::media::VideoInput vi;
    vi.annexb = in.bytes;
    vi.has_pts = in.time.has_value();
    vi.pts = in.time.value_or(0);
    vi.has_duration = in.duration.has_value();
    vi.duration = in.duration.value_or(0);
    vi.has_dts = in.decode_timestamp.has_value();
    vi.dts = in.decode_timestamp.value_or(0);
    vi.discontinuity = in.discontinuity;
    vi.index = index;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        m_inputs[index] = InputFacts{in.discontinuity};
    }
    vitreo::media::DecodeStatus st;
    std::string why;
    {
        std::lock_guard<std::mutex> lock(m_decode_mu);
        if (!m_dec) return kEUnexpected;
        // MF_LOW_LATENCY / CODECAPI_AVLowLatencyMode is stored and reported
        // but changes neither the output order nor its timing on Windows
        // (M3 "== Streaming": the low-latency pass outputs barcodes 0..23 in
        // display order like the default pass); the decoder already outputs
        // each picture as soon as its place in output order is known.
        st = m_dec->decode(vi);
        if (st == vitreo::media::DecodeStatus::Unsupported) why = m_dec->unsupported_reason();
    }
    if (st == vitreo::media::DecodeStatus::Accepted && m_profile.d3d_array_extra_slices != 0) {
        std::lock_guard<std::mutex> lock(m_mu);
        const bool texture = !m_out || MftD3DOutput::texture_subtype(
                                           mfconv::get_guid(*m_out, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{}));
        if (m_d3d->active() && texture) m_model.input(in.bytes);
    }
    if (st == vitreo::media::DecodeStatus::Unsupported) {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_unsupported_logged) {
            m_unsupported_logged = true;
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat!%s: VTDecompressionSessionCreate %s\n", m_profile.name,
                         why.c_str());
        }
        m_inputs.erase(index);
        return kEFail;
    }
    // Skipped (no random-access point yet), no parameter sets or corrupt
    // data: accepted and dropped ("== Corrupt input ... ProcessInput AU 5 -> 00000000").
    return kSOk;
}

u32 MfVideoDecoderMft::process_output(Marshaler& m, u32 flags, MftOutputBuffer& b, GuestAddr status) {
    bool d3d = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        d3d = d3d_mode_locked();
    }
    if (d3d) return process_output_d3d(m, b, status);
    if (m_profile.null_sample_checked_first && b.sample == 0) return kEInvalidArg;
    if (status == 0 && m_profile.null_status_hr != kSOk) return m_profile.null_status_hr;
    auto finish = [&](u32 buffer_status, u32 hr) {
        b.status = buffer_status;
        b.events = 0;  // "events=NULL"
        write_output_buffer(m, b);
        if (status) (void)m.write_u32(status, 0);
        return hr;
    };
    bool lost = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_in || !m_out) return kMfETransformTypeNotSet;
        lost = m_device_lost;
    }
    // D7: out of D3D mode after the device was lost, still nothing ("after
    // clear ProcessOutput(NULL sample) -> 80070102").
    if (lost) return process_output_lost(m, b, status);
    bool start_drain = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_drain_requested && !m_draining) start_drain = m_draining = true;
    }
    if (start_drain) {
        std::lock_guard<std::mutex> lock(m_decode_mu);
        if (m_dec) m_dec->drain();
    }
    std::optional<DecodedPicture> pic;
    if (m_dec) pic = m_dec->next_output(true);
    if (!pic) {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_draining) m_drain_requested = m_draining = false;  // "drain end -> c00d6d72"
        return kMfETransformNeedMoreInput;
    }
    {
        std::unique_lock<std::mutex> lock(m_mu);
        if (needs_change_locked(pic->format)) {
            m_change_format = pic->format;
            m_change_pending = true;
            lock.unlock();
            m_dec->push_front(std::move(*pic));
            return finish(kMftOutputDataBufferFormatChange, kMfETransformStreamChange);
        }
    }
    // A picture is due: a NULL sample (with or without
    // DISCARD_WHEN_NO_BUFFER) is refused and the picture kept ("NULL sample,
    // no flag -> 80070057", "after DISCARD next output -> barcode=6").
    if (b.sample == 0 || ((flags & kMftProcessOutputRegenerateLastOutput) && m_profile.regenerate_refused)) {
        m_dec->push_front(std::move(*pic));
        return kEInvalidArg;
    }
    bool consumed = false;
    const u32 hr = deliver(m, *pic, b.sample, consumed);
    if (!consumed) m_dec->push_front(std::move(*pic));
    return finish(0, hr);
}

bool MfVideoDecoderMft::needs_change_locked(const PictureFormat& f) {
    if (m_change_pending) {
        // The change was reported once; a client that calls ProcessOutput
        // again without a new output type gets the picture in its current
        // output type ("== Stream change details ... ProcessOutput again
        // before renegotiation -> 00000000", or the buffer-too-small result
        // when the new size does not fit: "HEVC hevc_1080 change 1 ... -> c00d36b1").
        if (m_change_format && *m_change_format == f) {
            m_out_format = f;
            m_change_format.reset();
            m_change_pending = false;
            return false;
        }
        m_change_format = f;
        return true;
    }
    if (m_out_format) return !(*m_out_format == f);
    if (m_profile.change_on_first_picture) return true;
    // H.264: the first picture changes the type only when it does not fit it
    // ("H264 h264_b: ... changes=0" at 320x240; "h264_a input 192x144:
    // stream changes=1" for the cropped 176x144 picture).
    if (m_out) {
        const auto s = pair_of(*m_out, mfguid::MF_MT_FRAME_SIZE);
        const bool fits = s && s->first == f.coded_width && s->second == f.coded_height && f.crop_left == 0 &&
                          f.crop_top == 0 && f.display_width == f.coded_width && f.display_height == f.coded_height;
        if (fits) {
            m_out_format = f;
            return false;
        }
    }
    return true;
}

u32 MfVideoDecoderMft::deliver(Marshaler& m, const DecodedPicture& pic, GuestAddr sample, bool& consumed) {
    consumed = true;
    MfGuid subtype{};
    u32 w = 0, h = 0, stride = 0, sample_size = 0;
    u64 needed_plain = 0;
    bool disc = false;
    std::optional<i64> time, duration;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        subtype = mfconv::get_guid(*m_out, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{});
        if (auto s = pair_of(*m_out, mfguid::MF_MT_FRAME_SIZE)) {
            w = s->first;
            h = s->second;
        } else {
            w = pic.format.coded_width;
            h = pic.format.coded_height;
        }
        // An output type left from before a format change: a subtype the new
        // format does not offer fails, the picture kept ("HEVC hevc_a P010
        // after failed renegotiation ProcessOutput -> 8000ffff").
        const auto& list = output_list_locked();
        if (std::find(list.begin(), list.end(), subtype) == list.end()) {
            consumed = false;
            return kEUnexpected;
        }
        const Layout l = layout_of(m_profile, subtype, w, h);
        stride = mfconv::get_u32(*m_out, mfguid::MF_MT_DEFAULT_STRIDE).value_or(l.stride);
        sample_size = mfconv::get_u32(*m_out, mfguid::MF_MT_SAMPLE_SIZE).value_or(static_cast<u32>(l.size));
        // The buffer must hold the picture at its coded size even when the
        // output type is older (implicit adoption after a reported change);
        // what is written is the type's frame, clipped to the picture.
        needed_plain = std::max<u64>(sample_size, layout_of(m_profile, subtype, pic.format.coded_width,
                                                            pic.format.coded_height).size);
        w = std::min(w, pic.format.coded_width ? pic.format.coded_width : w);
        h = std::min(h, pic.format.coded_height ? pic.format.coded_height : h);
        output_timing_locked(pic, time, duration, disc);
    }
    const auto target = target_of(subtype);
    if (!target) return kEFail;

    MftOutputTarget out;
    u32 hr = MftOutputTarget::open(rt(), m, sample, out);
    if (hr != kSOk) return hr;
    if (!out.has_buffer()) {
        consumed = m_profile.no_buffer_drops_picture;
        out.close(m);
        return m_profile.no_buffer_hr;
    }
    if (m_profile.multi_buffer_refused && out.buffer_count() > 1) {
        out.close(m);
        return kEFail;  // "H264 sample with two buffers -> 80004005"
    }
    GuestAddr data = 0;
    i32 pitch = 0;
    hr = out.lock(m, data, pitch);
    if (hr != kSOk) {
        out.close(m);
        // "buffer lock fails once": H.264 returns the failure, HEVC S_OK; the
        // picture is gone either way ("same buffer again -> barcode=5").
        return m_profile.lock_failure_reported ? hr : kSOk;
    }
    if (pitch < 0) {
        // "2D pitch=-stride": refused, picture dropped, the buffer left locked
        // as Windows leaves it ("Lock2D=1 Unlock2D=0").
        out.close(m);
        return m_profile.buffer_too_small_hr;
    }
    // A 2D buffer or a Direct3D 9 surface: the locked pitch.
    const bool pitched = out.is_2d() || out.is_surface();
    const i64 row_pitch = pitched ? pitch : static_cast<i64>(stride);
    const u64 image_bytes = vitreo::media::codec::yuv_image_bytes(*target, static_cast<u64>(row_pitch), h);
    const u64 required = pitched ? image_bytes : sample_size;
    const u64 needed = pitched ? image_bytes : needed_plain;
    if (out.max_length() < needed || static_cast<u64>(row_pitch) < vitreo::media::codec::yuv_min_pitch(*target, w)) {
        out.close(m);  // "plain buffer one byte short": refused, picture dropped, buffer left locked
        return m_profile.buffer_too_small_hr;
    }
    g_cpu_plane_copies.fetch_add(1);
    hr = write_picture(m.memory(), pic.image.get(), w, h, *target, data, row_pitch, image_bytes, out.max_length());
    if (hr != kSOk) {
        (void)out.unlock(m, 0);
        out.close(m);
        return hr;
    }
    hr = out.unlock(m, static_cast<u32>(required));
    if (hr == kSOk) hr = out.set_time(m, time, duration);
    if (hr == kSOk && m_profile.h264_sample_attributes) {
        // "H264 default out N ... clean=1 disc=0 interlaced=0 corrupt=0".
        (void)out.set_u32_attribute(m, MFSampleExtension_CleanPoint, 1);
        (void)out.set_u32_attribute(m, MFSampleExtension_Discontinuity, disc ? 1 : 0);
        (void)out.set_u32_attribute(m, MFSampleExtension_Interlaced, 0);
        (void)out.set_u32_attribute(m, MFSampleExtension_FrameCorruption, 0);
    } else if (hr == kSOk) {
        (void)out.set_u32_attribute(m, MFSampleExtension_Interlaced, 0);  // "HEVC ... clean=- disc=- interlaced=0"
    }
    out.close(m);
    return hr;
}

void MfVideoDecoderMft::output_timing_locked(const DecodedPicture& pic, std::optional<i64>& time,
                                             std::optional<i64>& duration, bool& disc) {
    auto it = m_inputs.find(pic.input_index);
    if (it != m_inputs.end()) {
        disc = it->second.discontinuity;
        m_inputs.erase(it);
    }
    const auto fd = frame_duration_locked();
    duration = pic.has_duration ? std::optional<i64>(pic.duration) : fd;
    if (pic.has_pts) {
        time = pic.pts;
    } else if (m_profile.untimed_time_zero) {
        time = 0;  // "H264 no sample time out N ... time=0 dur=unset"
        duration.reset();
    } else {
        time = m_last_time + duration.value_or(0);  // "HEVC no sample time out 0 ... time=333333"
    }
    m_last_time = *time;
}

// ---- D3D11 mode (M7 takes winoracle-gpu's values) -------------------------------------
// Rows: mf_m4_d3d_video_probe{64,32} "== D3D video" and mf_m7_gpu_probe{64,32}
// "== M7 D3D video more" (RTX 4080 SUPER).

bool MfVideoDecoderMft::d3d_mode_locked() const { return m_out.has_value() && m_d3d->active(); }

bool MfVideoDecoderMft::d3d_textures_locked() const {
    if (!d3d_mode_locked()) return false;
    return MftD3DOutput::texture_subtype(mfconv::get_guid(*m_out, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{}));
}

bool MfVideoDecoderMft::d3d_outputs_nothing_locked() const {
    if (!d3d_mode_locked()) return false;
    // "H264 h264_a D3D mode MFVideoFormat_YV12 first provided sample: none"
    // (8 AUs and a drain: no stream change, no output).
    if (!d3d_textures_locked()) return true;
    // "HEVC hevc_a [stream SHARED=1] outputs=0 distinct_textures=0".
    return m_profile.d3d_keyed_mutex_outputs_nothing && d3d_stream_attr_locked(mfdxgi::MF_SA_D3D11_SHARED).value_or(0) != 0;
}

std::vector<MfGuid> MfVideoDecoderMft::offered_outputs_locked() const {
    const auto& list = output_list_locked();
    if (!m_profile.d3d_texture_types_only || !m_d3d->active()) return list;
    // "HEVC hevc_a output types -> c00d36b9 count=1 [NV12]", Main10 alike before the stream.
    const auto& f = m_change_pending ? m_change_format : m_out_format;
    if (!f) return {MFVideoFormat_NV12};
    std::vector<MfGuid> out;
    for (const MfGuid& g : list)
        if (MftD3DOutput::texture_subtype(g)) out.push_back(g);
    return out;
}

std::optional<u32> MfVideoDecoderMft::d3d_stream_attr_locked(const MfGuid& key) const {
    if (!m_out_attrs) return std::nullopt;
    return m_out_attrs->attrs.get_u32(key);
}

MfTextureDesc MfVideoDecoderMft::d3d_desc_locked(const DecodedPicture& pic) const {
    MfTextureDesc d{};
    if (auto s = pair_of(*m_out, mfguid::MF_MT_FRAME_SIZE)) {
        d.width = s->first;
        d.height = s->second;
    } else {
        d.width = pic.format.coded_width;
        d.height = pic.format.coded_height;
    }
    d.format = mfconv::get_guid(*m_out, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{}) == MFVideoFormat_P010
                   ? mfdxgi::kDxgiFormatP010
                   : mfdxgi::kDxgiFormatNV12;
    // "[stream BINDFLAGS=SHADER_RESOURCE] ... bind=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_DECODER":
    // the stream's flags OR'd with DECODER; "[stream USAGE=STAGING] ...
    // usage=D3D11_USAGE_DEFAULT": the usage is always DEFAULT, no CPU access.
    d.bind_flags = d3d_stream_attr_locked(mfdxgi::MF_SA_D3D11_BINDFLAGS).value_or(0) | mfdxgi::kBindDecoder;
    d.usage = mfdxgi::kUsageDefault;
    // "[stream SHARED=1] ... misc=D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX",
    // "[stream SHARED_WITHOUT_MUTEX=1] ... misc=D3D11_RESOURCE_MISC_SHARED".
    if (d3d_stream_attr_locked(mfdxgi::MF_SA_D3D11_SHARED).value_or(0) != 0) d.misc_flags = mfdxgi::kMiscSharedKeyedMutex;
    else if (d3d_stream_attr_locked(mfdxgi::MF_SA_D3D11_SHARED_WITHOUT_MUTEX).value_or(0) != 0) d.misc_flags = mfdxgi::kMiscShared;
    return d;
}

bool MfVideoDecoderMft::uses_model_locked() const {
    return m_profile.d3d_array_extra_slices != 0 && d3d_textures_locked() && !m_device_lost;
}

bool MfVideoDecoderMft::check_device_lost(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_device_lost) return true;
    }
    if (!m_d3d->device_replaced(m)) return false;
    std::lock_guard<std::mutex> lock(m_mu);
    m_device_lost = true;
    m_model.clear();
    return true;
}

u32 MfVideoDecoderMft::process_output_lost(Marshaler& m, MftOutputBuffer& b, GuestAddr status) {
    // mf_m7_gpu_probe "H264 h264_a reset: after stream change at AU 10;
    // SetOutputType -> 00000000", "outputs after 20 AUs=0", "re-set
    // ProcessOutput after AU 20: blocks"; "HEVC hevc_a reset: after
    // ProcessOutput after AU 5: blocks"; mf_m4_d3d_video_probe "after clear
    // ProcessOutput(NULL sample) -> 80070102" (blocked). Each block is this
    // return (D7).
    bool start_drain = false;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_drain_requested && !m_draining) start_drain = m_draining = true;
    }
    if (start_drain) {
        std::lock_guard<std::mutex> lock(m_decode_mu);
        if (m_dec) m_dec->drain();
    }
    std::optional<DecodedPicture> pic;
    if (m_dec) pic = m_dec->next_output(true);
    if (pic) {
        std::unique_lock<std::mutex> lock(m_mu);
        if (needs_change_locked(pic->format)) {
            m_change_format = pic->format;
            m_change_pending = true;
            lock.unlock();
            m_dec->push_front(std::move(*pic));
            b.status = kMftOutputDataBufferFormatChange;
            b.events = 0;
            write_output_buffer(m, b);
            if (status) (void)m.write_u32(status, 0);
            return kMfETransformStreamChange;
        }
    }
    while (m_dec && m_dec->next_output(true)) {
    }
    std::lock_guard<std::mutex> lock(m_mu);
    if (m_draining) m_drain_requested = m_draining = false;
    return kMfETransformNeedMoreInput;
}

bool MfVideoDecoderMft::model_decode_until_output() {
    for (;;) {
        std::set<u64> occupied;
        u32 slices = 0;
        u64 generation;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            generation = m_d3d->wait_generation();
            if (!d3d_mode_locked()) return false;
            if (!m_model.needs_decode(m_draining)) return true;
            if (m_model_slices != 0) {
                occupied = m_model.occupied();
                slices = m_model_slices;
            }
        }
        // "hold ProcessOutput after 8 outputs: blocks": no free slice -> wait,
        // with no MF lock held, for a release, a flush or SET_D3D_MANAGER(0).
        if (slices != 0 && !m_d3d->wait_for_slice(occupied, slices, generation))
            continue;  // woken by a flush or a detach: the state decides again
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_d3d->wait_generation() != generation) continue;
        if (!m_model.needs_decode(m_draining)) return true;
        m_model.decode_next();
        if (m_model_slices == 0 || m_model.max_dpb_frames() != m_model_dpb_frames) {
            // The array is made for this sequence: "min array h264_m7_720
            // min=6 ... array=13" (MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT read now;
            // set after the array exists it changes nothing: "H264 h264_a hold
            // min=16 drain texture: ... array=23").
            std::optional<u32> min;
            if (m_attrs) min = m_attrs->attrs.get_u32(mfdxgi::MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT);
            m_model_dpb_frames = m_model.max_dpb_frames();
            m_model_slices = vitreo::media::codec::h264_d3d_array_slices(m_model_dpb_frames, min);
        }
    }
}

u32 MfVideoDecoderMft::d3d_cap_locked() const {
    return m_d3d_slices != 0 ? std::min(m_profile.d3d_max_held, m_d3d_slices) : m_profile.d3d_max_held;
}

u32 MfVideoDecoderMft::process_output_d3d(Marshaler& m, MftOutputBuffer& b, GuestAddr status) {
    if (status == 0 && m_profile.null_status_hr != kSOk) return m_profile.null_status_hr;
    // HEVC: "ProcessOutput with a client sample -> 80070057 sample=client".
    // H.264 ignores it: "client sample after drain 1 -> 00000000 sample=other",
    // with nothing due "-> c00d6d72 sample=client".
    if (b.sample != 0 && m_profile.d3d_client_sample_refused) return kEInvalidArg;
    if (check_device_lost(m)) return process_output_lost(m, b, status);
    auto finish = [&](u32 buffer_status, u32 hr) {
        b.status = buffer_status;
        b.events = 0;
        write_output_buffer(m, b);
        if (status) (void)m.write_u32(status, 0);
        return hr;
    };
    bool start_drain = false, nothing = false, model = false;
    u32 cap = 0;
    u64 generation;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        generation = m_d3d->wait_generation();
        if (!d3d_mode_locked()) return kEInvalidArg;
        if (m_drain_requested && !m_draining) start_drain = m_draining = true;
        cap = d3d_cap_locked();
        nothing = d3d_outputs_nothing_locked();
        model = uses_model_locked();
        if (!model) m_model.clear();
    }
    if (start_drain) {
        std::lock_guard<std::mutex> lock(m_decode_mu);
        if (m_dec) m_dec->drain();
    }
    if (nothing) {
        // The decoded pictures are dropped; no stream change, no sample.
        while (m_dec && m_dec->next_output(true)) {
        }
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_draining) m_drain_requested = m_draining = false;
        return kMfETransformNeedMoreInput;
    }
    std::optional<DecodedPicture> pic;
    u64 tag = 0;
    if (model) {
        // H.264 (mf_m7_hold_probe): decode while the model has to, each
        // picture into a free slice, waiting while none is.
        if (!model_decode_until_output()) return kEInvalidArg;  // back to client samples (pSample was NULL)
        std::optional<u64> id;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            id = m_model.take_output(m_draining);
        }
        if (id) {
            tag = *id;
            if (m_dec) pic = m_dec->next_output(true);
        } else {
            // Nothing due by the model. At the end of a drain a picture the
            // model did not see (the host decoder kept one it skipped) still
            // comes out; then the drain ends.
            bool draining = false;
            {
                std::lock_guard<std::mutex> lock(m_mu);
                draining = m_draining;
            }
            if (draining && m_dec) pic = m_dec->next_output(true);
        }
        if (!pic) {
            std::lock_guard<std::mutex> lock(m_mu);
            if (m_draining && m_model.empty()) {
                m_drain_requested = m_draining = false;
                m_model.end_drain();
            }
            return kMfETransformNeedMoreInput;
        }
    } else {
        // Back-pressure: a picture is due but every sample is out -> wait, with
        // no MF lock held, for a release, a flush, SET_D3D_MANAGER(0) or the end.
        if (m_dec && m_dec->output_due() && !m_d3d->wait_for_slot(cap, generation)) {
            // Woken by a flush or a detach: the state decides again.
            std::lock_guard<std::mutex> lock(m_mu);
            if (!d3d_mode_locked()) return kEInvalidArg;  // back to client samples (pSample was NULL)
        }
        if (m_dec) pic = m_dec->next_output(true);
        if (!pic) {
            std::lock_guard<std::mutex> lock(m_mu);
            if (m_draining) m_drain_requested = m_draining = false;
            return kMfETransformNeedMoreInput;
        }
    }
    MftD3DOutput::Picture p;
    {
        std::unique_lock<std::mutex> lock(m_mu);
        if (needs_change_locked(pic->format)) {
            m_change_format = pic->format;
            m_change_pending = true;
            if (tag != 0) m_model.push_front_output(tag);
            lock.unlock();
            m_dec->push_front(std::move(*pic));
            return finish(kMftOutputDataBufferFormatChange, kMfETransformStreamChange);
        }
        p.desc = d3d_desc_locked(*pic);
        if (model && m_model_slices != 0) {
            p.array_slices = m_model_slices;
            m_d3d_slices = p.array_slices;
        } else if (m_profile.d3d_array_extra_slices != 0 && pic->max_dpb_frames != 0) {
            p.array_slices = vitreo::media::codec::h264_d3d_array_slices(pic->max_dpb_frames, std::nullopt);
            m_d3d_slices = p.array_slices;
        }
        p.tag = tag;
        bool disc = false;
        output_timing_locked(*pic, p.time, p.duration, disc);
        if (m_profile.h264_sample_attributes) {
            p.attributes = {{MFSampleExtension_CleanPoint, 1}, {MFSampleExtension_Discontinuity, disc ? 1u : 0u},
                            {MFSampleExtension_Interlaced, 0}, {MFSampleExtension_FrameCorruption, 0}};
        } else {
            p.attributes = {{MFSampleExtension_Interlaced, 0}};
        }
    }
    p.pic = &*pic;
    const vitreo::media::DecodedImage* img = pic->image.get();
    const u32 w = p.desc.width, h = p.desc.height;
    const auto target = p.desc.format == mfdxgi::kDxgiFormatP010 ? vitreo::media::codec::YuvTarget::P010
                                                                 : vitreo::media::codec::YuvTarget::Nv12;
    p.render_cpu = [img, w, h, target](Marshaler& wm, GuestAddr dst, u32 pitch) {
        g_cpu_plane_copies.fetch_add(1);
        const u64 bytes = vitreo::media::codec::yuv_image_bytes(target, pitch, h);
        return write_picture(wm.memory(), img, w, h, target, dst, pitch, bytes, bytes);
    };
    GuestAddr sample = 0;
    const u32 hr = m_d3d->make_sample(m, p, sample);
    if (hr != kSOk) {
        if (tag != 0) {
            std::lock_guard<std::mutex> lock(m_mu);
            m_model.push_front_output(tag);
        }
        m_dec->push_front(std::move(*pic));
        return hr;
    }
    b.sample = sample;
    // MFT_OUTPUT_DATA_BUFFER::pSample (x64 +8, x86 +4): the provided sample.
    (void)m.write_ptr(b.at + (m.cpu_is_64bit() ? 8 : 4), sample);
    return finish(0, kSOk);
}

}  // namespace vitreo::winapi::mft
