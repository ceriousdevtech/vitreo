// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/evr/evr_media_sink.hpp"

#include "winapi/media/evr/dxva2_device_manager.hpp"
#include "winapi/media/evr/evr_compose.hpp"
#include "winapi/media/evr/evr_event_sink.hpp"
#include "winapi/media/evr/evr_mixer_transform.hpp"
#include "winapi/media/evr/evr_plugin_host.hpp"
#include "winapi/media/evr/evr_present_engine.hpp"
#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_stream_sink_base.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mf_export_args.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_video_sample_allocator.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"
#include "winapi/media/mft/mft_video_frame.hpp"
#include "vitreo/graphics_iids.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace vitreo::winapi::inline evr {

namespace {

using namespace mfsession;
using mfguid::MF_MT_MAJOR_TYPE;
using mfguid::MF_MT_SUBTYPE;

constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;

// MEDIASINK_CANNOT_MATCH_CLOCK 0x8 | MEDIASINK_CAN_PREROLL 0x10 (mfidl.h);
// recorded "EVR GetCharacteristics -> 00000000 24".
constexpr u32 kEvrCharacteristics = 0x18;
// Stream ids 0..15 (Learn "Enhanced Video Renderer": a reference stream and
// up to 15 substreams; recorded "AddStreamSink(16) -> 80070057").
constexpr u32 kMaxStreams = 16;
// Requests a typed stream keeps outstanding (Learn "How to Write an EVR
// Presenter": the presenter's sample pool; the SDK's presenter keeps 3).
constexpr u32 kRequestDepth = 3;
// MFVideoMixPrefs (evr9.h): mask 0x1f; the default
// MFVideoMixPrefs_EnableRotation (recorded "GetMixingPrefs -> 16").
constexpr u32 kMixPrefsMask = 0x1f, kMixPrefsDefault = 0x10;
// MFVideoRenderPrefs (evr.h): DoNotRenderBorder 0x1 ... DoNotRepaintOnStop
// 0x100, mask 0x1ff.
constexpr u32 kRenderPrefsMask = 0x1ff, kDoNotRenderBorder = 0x1, kDoNotRepaintOnStop = 0x100;
// MFVideoAlphaBitmapFlags (evr9.h).
constexpr u32 kAbEntireDDS = 0x1, kAbSrcColorKey = 0x2, kAbSrcRect = 0x4, kAbDestRect = 0x8, kAbFilterMode = 0x10,
              kAbAlpha = 0x20, kAbMask = 0x3f;
// D3DTEXTUREFILTERTYPE (d3d9types.h): POINT 1 .. GAUSSIANQUAD 7.
constexpr u32 kD3DTEXF_POINT = 1, kD3DTEXF_LAST = 7;
// MFVP_MESSAGE_TYPE (evr.h).
enum : u32 { kVpFlush = 0, kVpInvalidateType, kVpProcessInput, kVpBeginStreaming, kVpEndStreaming, kVpEndOfStream,
             kVpStep, kVpCancelStep };
// IMFPresentationClock AddClockStateSink 11, RemoveClockStateSink 12.
constexpr u32 kAddClockStateSink = 11, kRemoveClockStateSink = 12;
// BITMAPINFOHEADER (wingdi.h): 40 bytes; BI_RGB 0.
constexpr u32 kBihSize = 40;
// The EVR activate's class id (IPersist::GetClassID), recorded "ids EVR
// activate GetClassID -> 00000000 {d23e6477-b104-4707-81cb-e1ca19a07016}".
constexpr MfGuid kEvrActivateClassId =
    mf_guid(0xd23e6477, 0xb104, 0x4707, 0x81, 0xcb, 0xe1, 0xca, 0x19, 0xa0, 0x70, 0x16);
const MfGuid kIID_IUnknown = MfObjectTable::iid(MfIface::Unknown);

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

struct Tmp {
    MfRuntime& rt;
    GuestAddr at;
    Tmp(MfRuntime& r, u32 n) : rt(r), at(r.task_alloc(n)) {}
    ~Tmp() { rt.task_free(at); }
};

u32 vcall(MfRuntime& rt, Marshaler& m, GuestAddr obj, u32 slot, std::vector<u64> rest) {
    rest.insert(rest.begin(), obj);
    return rt.call(m, obj, slot, rest.data(), rest.size());
}

void log_once(std::atomic<bool>& flag, const char* api, const char* text) {
    if (!flag.exchange(true)) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED %s: %s\n", api, text);
}

u32 float_bits(float f) {
    u32 b = 0;
    std::memcpy(&b, &f, 4);
    return b;
}
float bits_float(u32 b) {
    float f = 0;
    std::memcpy(&f, &b, 4);
    return f;
}

bool read_rect(Marshaler& m, GuestAddr p, EvrRect& r) {
    u8 b[16];
    if (m.memory().read_bytes(p, b, 16).is_err()) return false;
    std::memcpy(&r.l, b, 4);
    std::memcpy(&r.t, b + 4, 4);
    std::memcpy(&r.r, b + 8, 4);
    std::memcpy(&r.b, b + 12, 4);
    return true;
}
bool write_rect(Marshaler& m, GuestAddr p, const EvrRect& r) {
    u8 b[16];
    std::memcpy(b, &r.l, 4);
    std::memcpy(b + 4, &r.t, 4);
    std::memcpy(b + 8, &r.r, 4);
    std::memcpy(b + 12, &r.b, 4);
    return m.memory().write_bytes(p, b, 16).is_ok();
}
bool read_nrect(Marshaler& m, GuestAddr p, EvrNormRect& r) {
    float f[4];
    if (m.memory().read_bytes(p, reinterpret_cast<u8*>(f), 16).is_err()) return false;
    r = EvrNormRect{f[0], f[1], f[2], f[3]};
    return true;
}
bool write_nrect(Marshaler& m, GuestAddr p, const EvrNormRect& r) {
    const float f[4] = {r.l, r.t, r.r, r.b};
    return m.memory().write_bytes(p, reinterpret_cast<const u8*>(f), 16).is_ok();
}
bool write_size(Marshaler& m, GuestAddr p, i32 cx, i32 cy) {
    return m.write_u32(p, static_cast<u32>(cx)).is_ok() && m.write_u32(p + 4, static_cast<u32>(cy)).is_ok();
}
/// An MFVideoNormalizedRect in 0..1 with left < right and top < bottom.
bool valid_nrect(const EvrNormRect& r) {
    return r.l >= 0.0f && r.t >= 0.0f && r.r <= 1.0f && r.b <= 1.0f && r.l < r.r && r.t < r.b;
}

const MfAttributeStore::Item* find(const mfconv::Items& items, const MfGuid& key) {
    for (const auto& it : items)
        if (it.key == key) return &it;
    return nullptr;
}

u32 gcd(u32 a, u32 b) {
    while (b) {
        const u32 t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/// One converted picture of a stream: B, G, R, A bytes, top-down.
struct EvrPicture {
    std::vector<u8> px;
    i32 w{0}, h{0};
    i64 time{0};
    /// The mixer already applied the source rectangle (VIDEO_ZOOM_RECT):
    /// the pixels are that rectangle, the layout still follows it.
    bool zoomed{false};
    /// A woven interlaced frame (mft_sample_fields), bottom field first.
    bool interlaced{false}, bottom_first{false};
    bool valid() const { return w > 0 && h > 0 && px.size() >= static_cast<usize>(w) * static_cast<usize>(h) * 4; }
};

/// MFVideoAlphaBitmapParams (evr9.h): dwFlags 0, clrSrcKey 4, rcSrc 8,
/// nrcDest 24, fAlpha 40, dwFilterMode 44; 48 bytes.
struct AlphaParams {
    u32 flags{0}, key{0};
    EvrRect src;
    EvrNormRect dst;
    float alpha{1.0f};
    u32 filter{kD3DTEXF_POINT};
};
bool read_alpha_params(Marshaler& m, GuestAddr p, AlphaParams& a) {
    u8 b[48];
    if (m.memory().read_bytes(p, b, 48).is_err()) return false;
    std::memcpy(&a.flags, b, 4);
    std::memcpy(&a.key, b + 4, 4);
    std::memcpy(&a.src.l, b + 8, 4);
    std::memcpy(&a.src.t, b + 12, 4);
    std::memcpy(&a.src.r, b + 16, 4);
    std::memcpy(&a.src.b, b + 20, 4);
    std::memcpy(&a.dst.l, b + 24, 4);
    std::memcpy(&a.dst.t, b + 28, 4);
    std::memcpy(&a.dst.r, b + 32, 4);
    std::memcpy(&a.dst.b, b + 36, 4);
    std::memcpy(&a.alpha, b + 40, 4);
    std::memcpy(&a.filter, b + 44, 4);
    return true;
}
bool write_alpha_params(Marshaler& m, GuestAddr p, const AlphaParams& a) {
    u8 b[48];
    std::memcpy(b, &a.flags, 4);
    std::memcpy(b + 4, &a.key, 4);
    std::memcpy(b + 8, &a.src.l, 4);
    std::memcpy(b + 12, &a.src.t, 4);
    std::memcpy(b + 16, &a.src.r, 4);
    std::memcpy(b + 20, &a.src.b, 4);
    std::memcpy(b + 24, &a.dst.l, 4);
    std::memcpy(b + 28, &a.dst.t, 4);
    std::memcpy(b + 32, &a.dst.r, 4);
    std::memcpy(b + 36, &a.dst.b, 4);
    std::memcpy(b + 40, &a.alpha, 4);
    std::memcpy(b + 44, &a.filter, 4);
    return m.memory().write_bytes(p, b, 48).is_ok();
}

/// Blends @p over (B, G, R, A, @p ow x @p oh) into @p dst (B, G, R, X,
/// @p dw x @p dh) over the destination pixels of @p rect (nearest
/// sampling), each pixel weighted by its alpha times @p global;
/// @p key_on: source pixels equal to COLORREF @p key are transparent.
void blend_into(std::vector<u8>& dst, i32 dw, i32 dh, const u8* over, i32 ow, i32 oh, const EvrRect& src,
                const EvrNormRect& rect, float global, bool use_alpha, bool key_on, u32 key) {
    const i32 x0 = static_cast<i32>(std::lround(rect.l * static_cast<float>(dw)));
    const i32 y0 = static_cast<i32>(std::lround(rect.t * static_cast<float>(dh)));
    const i32 x1 = static_cast<i32>(std::lround(rect.r * static_cast<float>(dw)));
    const i32 y1 = static_cast<i32>(std::lround(rect.b * static_cast<float>(dh)));
    const i32 sw = src.width(), sh = src.height();
    if (x1 <= x0 || y1 <= y0 || sw <= 0 || sh <= 0) return;
    const u8 kr = static_cast<u8>(key & 0xff), kg = static_cast<u8>((key >> 8) & 0xff), kb = static_cast<u8>((key >> 16) & 0xff);
    for (i32 y = std::max(y0, 0); y < std::min(y1, dh); ++y) {
        const i32 sy = src.t + static_cast<i32>((static_cast<i64>(y - y0) * sh) / (y1 - y0));
        if (sy < 0 || sy >= oh) continue;
        for (i32 x = std::max(x0, 0); x < std::min(x1, dw); ++x) {
            const i32 sx = src.l + static_cast<i32>((static_cast<i64>(x - x0) * sw) / (x1 - x0));
            if (sx < 0 || sx >= ow) continue;
            const u8* s = over + (static_cast<usize>(sy) * static_cast<usize>(ow) + static_cast<usize>(sx)) * 4;
            if (key_on && s[0] == kb && s[1] == kg && s[2] == kr) continue;
            const float a = std::clamp((use_alpha ? static_cast<float>(s[3]) / 255.0f : 1.0f) * global, 0.0f, 1.0f);
            u8* d = dst.data() + (static_cast<usize>(y) * static_cast<usize>(dw) + static_cast<usize>(x)) * 4;
            for (int c = 0; c < 3; ++c)
                d[c] = static_cast<u8>(std::lround(static_cast<float>(s[c]) * a + static_cast<float>(d[c]) * (1.0f - a)));
        }
    }
}

/// DXVA2 ProcAmp on a B, G, R, A picture (Learn, DirectX VA "Processing in
/// the 8-Bit YUV Color Space"): Y' = (Y - 16) C + B + 16, U'' = ((U - 128)
/// cos H + (V - 128) sin H) C S + 128, V'' = ((V - 128) cos H - (U - 128)
/// sin H) C S + 128, H in degrees. @p v is dxva2api.h DXVA2_ProcAmpValues
/// (Brightness, Contrast, Hue, Saturation as DXVA2_Fixed32). The picture is
/// already RGB, so it goes to studio-swing BT.601 Y'CbCr and back; the
/// defaults (0, 1, 0, 1) are the null transform and change nothing.
void apply_procamp(std::vector<u8>& px, i32 w, i32 h, const std::array<u32, 4>& v) {
    auto fx = [](u32 raw) { return static_cast<double>(static_cast<i32>(raw)) / 65536.0; };
    const double B = fx(v[0]), C = fx(v[1]), H = fx(v[2]) * 3.14159265358979323846 / 180.0, S = fx(v[3]);
    if (B == 0.0 && C == 1.0 && H == 0.0 && S == 1.0) return;
    const double ch = std::cos(H), sh = std::sin(H);
    const usize n = static_cast<usize>(std::max(w, 0)) * static_cast<usize>(std::max(h, 0));
    auto clamp8 = [](double x) { return static_cast<u8>(std::clamp(std::lround(x), 0l, 255l)); };
    for (usize i = 0; i < n && i * 4 + 3 < px.size(); ++i) {
        u8* q = px.data() + i * 4;
        const double r = q[2], g = q[1], b = q[0];
        const double y = 16.0 + (65.481 * r + 128.553 * g + 24.966 * b) / 255.0;
        const double u = 128.0 + (-37.797 * r - 74.203 * g + 112.0 * b) / 255.0;
        const double vv = 128.0 + (112.0 * r - 93.786 * g - 18.214 * b) / 255.0;
        const double y2 = (y - 16.0) * C + B + 16.0;
        const double u2 = ((u - 128.0) * ch + (vv - 128.0) * sh) * C * S;
        const double v2 = ((vv - 128.0) * ch - (u - 128.0) * sh) * C * S;
        const double yl = 255.0 / 219.0 * (y2 - 16.0);
        q[2] = clamp8(yl + 255.0 / 224.0 * 1.402 * v2);
        q[1] = clamp8(yl - 255.0 / 224.0 * (1.772 * 0.114 / 0.587) * u2 - 255.0 / 224.0 * (1.402 * 0.299 / 0.587) * v2);
        q[0] = clamp8(yl + 255.0 / 224.0 * 1.772 * u2);
    }
}

// Recorded == EVR quality and processor / == EVR processor modes
// (winoracle-gpu: IMFVideoProcessor answers as recorded): four
// modes, the same caps but for the deinterlacing, the same ranges for every
// mode. The mixer performs what each mode's caps promise (evr_deinterlace,
// evr_noise_filter, apply_procamp).
struct VpMode {
    MfGuid mode;
    u32 deinterlace;  ///< DXVA2_DeinterlaceTech_*
};
inline const std::array<VpMode, 4> kVpModes = {{
    {mf_guid(0x6cb69578, 0x7617, 0x4637, 0x91, 0xe5, 0x1c, 0x02, 0xdb, 0x81, 0x02, 0x85), kDXVA2_DeinterlaceTech_PixelAdaptive},
    {mf_guid(0xf9f19da5, 0x3b09, 0x4b2f, 0x9d, 0x89, 0xc6, 0x47, 0x53, 0xe3, 0xea, 0xab), 0x0},
    {mf_guid(0x5a54a0c9, 0xc7ec, 0x4bd9, 0x8e, 0xde, 0xf3, 0xc7, 0x5d, 0xc4, 0x39, 0x3b), 0x0},  // DXVA2_VideoProcProgressiveDevice
    {mf_guid(0x335aa36e, 0x7884, 0x43a4, 0x9c, 0x91, 0x7f, 0x87, 0xfa, 0xf3, 0xe3, 0x7e), kDXVA2_DeinterlaceTech_BOBVerticalStretch},  // DXVA2_VideoProcBobDevice
}};

class EvrStreamSink;

/// The EVR's shared state: the display control's settings, the default
/// mixer's per-stream settings and pictures, the presenter's frame.
struct EvrCore {
    explicit EvrCore(MfPlatManager& mgr) : mgr(mgr), rt(mgr.runtime()) {}
    MfPlatManager& mgr;
    MfRuntime& rt;
    mutable std::mutex mu;
    bool shutdown{false};
    bool plugins{false};  ///< the default mixer and presenter exist (a display device)
    /// The host of a presenter the application gave InitializeRenderer: while
    /// it hosts one, samples go to the mixer by COM.
    std::shared_ptr<EvrPluginHost> host;
    /// The host runs the default mixer and presenter (a Direct3D 9 device
    /// for the presenter): the stream sinks hand each sample to the mixer
    /// at once and keep one the mixer does not accept yet; the default
    /// presenter schedules the mixed frames on the clock
    /// (EvrPresentEngine).
    bool default_pair{false};
    /// The default presenter runs hosted (with the default or a guest
    /// mixer): the stream sinks deliver as described for default_pair.
    std::atomic<bool> paired{false};
    /// The default presenter took a frame out of the mixer (its input is
    /// free): the media sink's stream sinks hand on what they kept.
    std::function<void(Marshaler&)> mixer_output;
    /// MFVP_MESSAGE_STEP / CANCELSTEP sent to the default presenter while it
    /// presents the EVR's own feed: the reference stream sink steps
    /// (MfStreamSinkBase::frame_step).
    std::function<void(Marshaler&, u32)> own_step;
    std::function<void()> own_cancel_step;
    [[nodiscard]] bool hosts_default_pair() const {
        std::lock_guard<std::mutex> lock(mu);
        return default_pair && host && host->active();
    }
    /// The EVR's IMediaEventSink: the own presenting path sends it the
    /// default presenter's latencies (EvrStreamSink::on_sample).
    std::shared_ptr<EvrEventSink> events;
    [[nodiscard]] std::shared_ptr<EvrPluginHost> hosted() const {
        std::lock_guard<std::mutex> lock(mu);
        return host && host->active() ? host : nullptr;
    }
    // ---- display control (IMFVideoDisplayControl) ----
    u64 hwnd{0};
    i32 win_w{0}, win_h{0};  ///< the client size when the window was set
    bool resized{false};     ///< the window's client size changed since
    bool dest_set{false};
    EvrRect dest;
    EvrNormRect src;
    u32 ar_mode{mfsession::kMFVideoARMode_PreservePicture | mfsession::kMFVideoARMode_PreservePixel};
    u32 border{0}, prefs{0};
    u32 fullscreen{0};
    // ---- reference stream ----
    bool typed{false};
    i32 native_w{0}, native_h{0};
    u32 par_n{1}, par_d{1};
    u32 fps_n{0}, fps_d{0};  ///< MF_MT_FRAME_RATE of the reference stream (0: none)
    // ---- mixer ----
    struct Stream {
        u32 z{0};
        EvrNormRect out;
        EvrPicture pic;  ///< substreams: the latest picture
    };
    std::map<u32, Stream> streams;
    u32 mix_prefs{kMixPrefsDefault};
    u32 background{0};
    // ---- IMFVideoProcessor (dxva2api.h DXVA2_Fixed32 as its raw LONG) ----
    std::optional<usize> vp_mode;  ///< index into kVpModes once chosen
    bool vp_values_set{false};     ///< ProcAmp / filter values take their defaults at the first mode
    std::array<u32, 4> procamp{};  ///< brightness, contrast, hue, saturation
    std::array<u32, 13> filters{}; ///< by DXVA2_Filter_* setting (1..12)
    bool bitmap_set{false};
    bool bitmap_per_pixel{false};  ///< an A8R8G8B8 surface bitmap: blend with its own alpha
    bool bitmap_surface{false};    ///< the bitmap came from an IDirect3DSurface9 (EntireDDS applies)
    AlphaParams bitmap_params;
    EvrPicture bitmap;
    // ---- presenter ----
    EvrPicture frame;       ///< the last mixed reference picture (B, G, R, X)
    bool image{false};      ///< GetCurrentImage has a frame (cleared at the end of the stream)
    bool ended{false};      ///< the reference stream's end of segment came since the last Start
    bool presented{false};  ///< a frame was presented
    bool shown{false};      ///< the overlay shows something (hide_video at shutdown)
    enum class Clock : u8 { Stopped, Running, Paused } clock{Clock::Stopped};
    float presenter_rate{1.0f};  ///< the default presenter's IMFClockStateSink::OnClockSetRate
    /// IMFQualityAdvise::DropTime: reference-stream samples before this
    /// presentation time are not shown (Learn: the amount is absolute,
    /// calls do not add up).
    i64 drop_until{INT64_MIN};

    [[nodiscard]] EvrRect dest_locked() const {
        if (dest_set) return dest;
        i32 w = 0, h = 0;
        if (hwnd && rt.services.client_size && rt.services.client_size(hwnd, w, h)) return EvrRect{0, 0, w, h};
        return EvrRect{};
    }
    /// Notes a client-size change of the video window.
    void poll_window_locked() {
        if (!hwnd || resized || !rt.services.client_size) return;
        i32 w = 0, h = 0;
        if (rt.services.client_size(hwnd, w, h) && (w != win_w || h != win_h)) resized = true;
    }
    /// The client-area image of the last frame at the destination (RGBA
    /// top-down), its layout; false when there is nothing to show.
    bool compose_locked(std::vector<u8>& out, i32& ow, i32& oh, EvrRect& d) const {
        if (!frame.valid()) return false;
        d = dest_locked();
        if (d.empty()) return false;
        const EvrLayout lay = evr_layout(frame.w, frame.h, par_n, par_d, src, d, ar_mode);
        evr_compose(frame.px.data(), frame.w, frame.h, frame.w * 4, frame.zoomed ? EvrNormRect{} : src, lay, border,
                    out, ow, oh);
        if ((prefs & kDoNotRenderBorder) != 0 && !lay.video.empty()) {
            // Only the video rectangle (the border area is the application's).
            const i32 vx = lay.video.l - d.l, vy = lay.video.t - d.t, vw = lay.video.width(), vh = lay.video.height();
            std::vector<u8> crop(static_cast<usize>(vw) * static_cast<usize>(vh) * 4);
            for (i32 y = 0; y < vh; ++y)
                std::memcpy(crop.data() + static_cast<usize>(y) * static_cast<usize>(vw) * 4,
                            out.data() + (static_cast<usize>(vy + y) * static_cast<usize>(ow) + static_cast<usize>(vx)) * 4,
                            static_cast<usize>(vw) * 4);
            out.swap(crop);
            ow = vw;
            oh = vh;
            d = lay.video;
        }
        return ow > 0 && oh > 0;
    }
    /// Presents the last frame into the window (no lock held on entry).
    void present() {
        std::vector<u8> out;
        i32 ow = 0, oh = 0;
        EvrRect d;
        u64 h = 0;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (shutdown || !hwnd || !rt.services.present_video) return;
            if (!compose_locked(out, ow, oh, d)) return;
            h = hwnd;
            presented = true;
            shown = true;
        }
        rt.services.present_video(h, out.data(), ow, oh, d.l, d.t, d.width(), d.height());
    }
    /// The stream's z-order / rectangle entry exists.
    [[nodiscard]] bool has_stream_locked(u32 id) const { return streams.count(id) != 0; }
};

/// IMFVideoProcessor's processing of the reference picture, in DXVA order
/// (deinterlace, noise filter, ProcAmp). No mode chosen: the first listed
/// mode (the mixer chooses one; unrecorded which, the list's first is the
/// preferred per Learn IDirectXVideoProcessorService::
/// GetVideoProcessorDeviceGuids). The filter levels and ProcAmp values
/// exist from the first SetVideoProcessorMode on. Caller holds c.mu.
void apply_video_processing(const EvrCore& c, std::vector<u8>& px, i32 w, i32 h, bool interlaced, bool bottom_first) {
    if (interlaced) evr_deinterlace(px, w, h, kVpModes[c.vp_mode.value_or(0)].deinterlace, bottom_first);
    if (!c.vp_values_set) return;
    auto level = [](u32 raw) { return static_cast<double>(static_cast<i32>(raw)) / 65536.0; };
    // DXVA2_NoiseFilterLumaLevel 1, DXVA2_NoiseFilterChromaLevel 4 (the
    // threshold and radius ranges are recorded as zero: fixed).
    evr_noise_filter(px, w, h, level(c.filters[1]), level(c.filters[4]));
    apply_procamp(px, w, h, c.procamp);
}

// ---------------------------------------------------------------------------
// Stream sink
// ---------------------------------------------------------------------------

class EvrStreamSink final : public MfStreamSinkBase {
public:
    static constexpr MfKind kKind = MfKind::EvrStreamSink;
    /// The media sink's IMFGetService::GetService (service, iid, the guest
    /// riid, out).
    using SinkService = std::function<u32(Marshaler&, const MfGuid&, const MfGuid&, GuestAddr, GuestAddr)>;
    EvrStreamSink(MfPlatManager& mgr, u32 id, Policy p, std::shared_ptr<EvrCore> core, SinkService service)
        : MfStreamSinkBase(mgr, id, p), m_core(std::move(core)), m_service(std::move(service)) {}

    /// Shuts the stream down; its sample allocator is detached (recorded
    /// "ssa allocator InitializeSampleAllocator after sink Shutdown ->
    /// c00d36b4", GetService then MF_E_STREAMSINK_REMOVED).
    void close(Marshaler& m) {
        std::shared_ptr<MfVideoSampleAllocator> a;
        GuestAddr cell = 0;
        {
            std::lock_guard<std::mutex> lock(m_vt_mu);
            a = std::move(m_alloc);
            cell = std::exchange(m_alloc_cell, 0);
        }
        if (a) a->detach(m);
        if (cell) (void)m_rt.table.release(m, cell);
        drop_kept(m);
        shutdown(m);
    }
    /// The default presenter took a frame out of the mixer: the samples
    /// this stream kept go to the mixer now, in order, while it accepts
    /// them; each one handed on asks for the next (deliver_paired).
    void hand_on_kept(Marshaler& m) {
        {
            std::lock_guard<std::mutex> lock(m_kept_mu);
            ++m_taken;
            if (m_kept.empty() || m_handing) return;
            m_handing = true;
        }
        for (;;) {
            GuestAddr s = 0;
            u64 seen = 0;
            {
                std::lock_guard<std::mutex> lock(m_kept_mu);
                if (m_kept.empty()) {
                    m_handing = false;
                    return;
                }
                s = m_kept.front();
                seen = m_taken;
            }
            auto host = m_core->hosted();
            const u32 hr = host ? host->sample(m, id(), s, true) : kMF_E_NOTACCEPTING;
            if (hr == kMF_E_NOTACCEPTING && host) {
                std::lock_guard<std::mutex> lock(m_kept_mu);
                if (m_taken != seen) continue;  // a frame was taken meanwhile: try again
                m_handing = false;
                return;
            }
            {
                std::lock_guard<std::mutex> lock(m_kept_mu);
                if (!m_kept.empty() && m_kept.front() == s) m_kept.pop_front();
                else s = 0;  // dropped by a flush meanwhile
            }
            if (s) (void)m_rt.release(m, s);
            if (!host) {
                drop_kept(m);
                std::lock_guard<std::mutex> lock(m_kept_mu);
                m_handing = false;
                return;
            }
            if (!failed(hr)) {
                if (m_preroll.exchange(false)) post(m, kMEStreamSinkPrerolled, S_OK_HR);
                (void)post_requests(m, 1);
            }
        }
    }
    void on_final_release(Marshaler& m) override {
        close(m);
        MfStreamSinkBase::on_final_release(m);
    }
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfStreamSinkBase::is_kind(k); }

    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        if (iface == MfIface::GetService && slot == 3) return stream_service(m);
        if (iface == MfIface::MediaTypeHandler) {
            switch (slot) {
                case 4: {  // GetMediaTypeCount: none listed (recorded "... -> 00000000 0", after Shutdown too)
                    const GuestAddr p = m.arg_ptr(1);
                    if (p == 0) return E_POINTER_HR;
                    return m.write_u32(p, 0).is_ok() ? S_OK_HR : E_POINTER_HR;
                }
                case 5: {  // GetMediaTypeByIndex: recorded "types: [0]c00d36b9"
                    if (m.arg_ptr(2) == 0) return E_POINTER_HR;
                    return kMF_E_NO_MORE_TYPES;
                }
                case 7: {  // GetCurrentMediaType: the mixer's input type
                    if (m.arg_ptr(1) == 0) return E_POINTER_HR;
                    if (is_shut_down()) return kMF_E_STREAMSINK_REMOVED;
                    GuestAddr t = 0;
                    // Recorded "GetCurrentMediaType before -> c00d6d60 unchanged".
                    if (failed(current_type(m, t))) return kMF_E_TRANSFORM_TYPE_NOT_SET;
                    if (m.write_ptr(m.arg_ptr(1), t).is_err()) {
                        (void)m_rt.release(m, t);
                        return E_POINTER_HR;
                    }
                    return S_OK_HR;
                }
                case 8: {  // GetMajorType: recorded "GetMajorType -> 00000000 MFMediaType_Video" untyped
                    const GuestAddr p = m.arg_ptr(1);
                    if (p == 0) return E_POINTER_HR;
                    if (is_shut_down()) return kMF_E_STREAMSINK_REMOVED;
                    return MfAttributeStore::write_guid(m, p, mfguid::MFMediaType_Video) ? S_OK_HR : E_POINTER_HR;
                }
                default: break;
            }
        }
        return MfStreamSinkBase::call(iface, slot, m);
    }

    /// IMFMediaSinkPreroll::NotifyPreroll: the requests, then
    /// MEStreamSinkPrerolled with the first sample (Learn).
    void preroll(Marshaler& m) {
        GuestAddr t = 0;
        if (failed(current_type(m, t))) return;
        (void)m_rt.release(m, t);
        m_preroll = true;
        (void)post_requests(m, kRequestDepth);
    }
    [[nodiscard]] bool typed() const {
        std::lock_guard<std::mutex> lock(m_vt_mu);
        return m_vt.has_value() || m_host_typed;
    }
    /// An event the EVR's IMediaEventSink raises on this stream.
    void raise(Marshaler& m, const EvrEventSink::Event& e) {
        if (auto* q = events()) {
            const GuestAddr ev = m_mgr.events().new_event(m, e.type, e.ext, e.status, e.value);
            if (ev == 0) return;
            if (e.attr)
                if (auto obj = m_rt.table.find_as<MfMediaEventObject>(ev)) obj->attrs.set(m, *e.attr);
            (void)q->queue_event(m, ev);
            (void)m_rt.table.release(m, ev);
        }
    }

protected:
    /// With the default pair one sample is requested at a time: the next
    /// once the last went to the mixer (recorded == EVR stream sink
    /// allocator "ssa session paused GetFreeSampleCount -> 2" of 4: the
    /// mixer's input and one kept sample hold the decoder's surfaces).
    [[nodiscard]] u32 request_depth() const override {
        return m_core->paired.load(std::memory_order_acquire) ? 1u : MfStreamSinkBase::request_depth();
    }
    [[nodiscard]] u32 supports(Marshaler& m, GuestAddr type) override {
        // Hosted plug-ins: the mixer decides (recorded "type steps call:
        // GetInputStreamInfo(0), SetInputType(0,...,1)").
        if (auto host = m_core->hosted()) return host->type_supported(m, id(), type);
        MftVideoType vt;
        return parse(m, type, vt);
    }
    [[nodiscard]] u32 accepts_current(Marshaler& m, GuestAddr type) override {
        MftVideoType vt;
        vitreo::media::PixelRect area;
        auto host = m_core->hosted();
        const u32 parsed = parse(m, type, vt, &area);
        if (!host && failed(parsed)) return parsed;
        if (host && failed(parsed)) {
            // A type only the hosted mixer knows: it takes it (recorded "set
            // type call: SetInputType(0,...,0)"); the EVR's own feed and size
            // follow the mixer's output type through the presenter.
            if (const u32 hr = host->stream_typed(m, id(), type); failed(hr)) return hr;
            std::lock_guard<std::mutex> lock(m_vt_mu);
            m_vt.reset();
            m_host_typed = true;
            return S_OK_HR;
        }
        {
            std::lock_guard<std::mutex> lock(m_core->mu);
            if (id() == 0) {
                // Learn "EVR Media Type Negotiation": the reference stream's
                // type sets the mixer's output (the native size, its PAR).
                m_core->typed = true;
                // The native size is the picture's display area (recorded
                // == EVR session: the decoder's 192x144 frame with a
                // 176x144 display aperture after its stream change,
                // "resized GetNativeVideoSize -> 176x144 ar 11x9").
                m_core->native_w = area.width();
                m_core->native_h = area.height();
                const auto par = vt.pixel_aspect.value_or(std::make_pair(1u, 1u));
                m_core->par_n = par.first ? par.first : 1;
                m_core->par_d = par.second ? par.second : 1;
                m_core->fps_n = vt.frame_rate ? vt.frame_rate->first : 0;
                m_core->fps_d = vt.frame_rate ? vt.frame_rate->second : 0;
                m_core->frame = EvrPicture{};
                m_core->image = false;
            } else {
                m_core->streams[id()].pic = EvrPicture{};
            }
        }
        // A hosted presenter: the mixer takes the type, then the presenter
        // renegotiates (recorded "set type call:
        // ProcessMessage(MFVP_MESSAGE_INVALIDATEMEDIATYPE)").
        if (host)
            if (const u32 hr = host->stream_typed(m, id(), type); failed(hr)) return hr;
        std::lock_guard<std::mutex> lock(m_vt_mu);
        m_vt = vt;
        m_area = area;
        m_host_typed = host != nullptr;
        return S_OK_HR;
    }
    void on_sample(Marshaler& m, GuestAddr sample, i64 time) override {
        if (m_core->hosts_default_pair()) {
            // The default plug-ins by COM: the mixer takes the sample, the
            // presenter mixes and presents it and sends the latencies
            // (EvrPresentEngine::output_loop).
            if (auto host = m_core->hosted()) {
                const u32 hr = host->sample(m, id(), sample);
                if (!failed(hr) && m_preroll.exchange(false)) post(m, kMEStreamSinkPrerolled, S_OK_HR);
                (void)time;
                return;
            }
        }
        // The default presenter's quality reports (Learn "How to Write an
        // EVR Presenter", Processing Output: the clock time T1 before the
        // mixer's ProcessOutput and T2 after, EC_PROCESSING_LATENCY = T2 -
        // T1; EC_SAMPLE_LATENCY: the lag, positive late, negative early;
        // none without a clock). Recorded == EVR quality values decoder
        // session: one latency per frame, 0 for the preroll frame (the
        // clock not running), one lag per frame presented while running.
        i64 t1 = 0;
        const bool clocked = id() == 0 && clock_time(m, t1);
        const bool rendered = render_frame(m, sample, time);
        // NotifyPreroll's answer once the first frame is mixed (the base
        // renders it while the clock is stopped: render_first_while_stopped).
        if (m_preroll.exchange(false)) post(m, kMEStreamSinkPrerolled, S_OK_HR);
        if (!rendered || !clocked) return;
        std::shared_ptr<EvrEventSink> ev;
        bool running = false;
        {
            std::lock_guard<std::mutex> lock(m_core->mu);
            ev = m_core->events;
            running = m_core->clock == EvrCore::Clock::Running;
        }
        i64 t2 = t1;
        if (!ev || !clock_time(m, t2)) return;
        ev->notify_latency(m, EvrEventSink::kEC_PROCESSING_LATENCY, t2 > t1 ? t2 - t1 : 0);
        if (running) ev->notify_latency(m, EvrEventSink::kEC_SAMPLE_LATENCY, t2 - time);
    }
    /// Converts and presents one sample; true when a reference-stream frame
    /// was presented.
    bool render_frame(Marshaler& m, GuestAddr sample, i64 time) {
        std::optional<MftVideoType> vt;
        vitreo::media::PixelRect area;
        {
            std::lock_guard<std::mutex> lock(m_vt_mu);
            vt = m_vt;
            area = m_area;
        }
        if (!vt) return false;  // an untyped stream drops what it is given (recorded "after one sample: none")
        EvrPicture pic;
        const MftSampleFields fields = mft_sample_fields(m_rt, m, sample, vt->interlaced, vt->interlace_mode);
        bool read = false;
        {
            // A Direct3D 9 surface sample (the stream sink's own allocator's,
            // recorded == EVR software decoder session): read through the
            // surface (Learn "Uncompressed Video Buffers": MR_BUFFER_SERVICE).
            MftOutputTarget t;
            if (!failed(MftOutputTarget::open(m_rt, m, sample, t)) && t.is_surface()) {
                read = true;
                GuestAddr data = 0;
                i32 pitch = 0;
                bool ok = false;
                if (!failed(t.lock(m, data, pitch))) {
                    vitreo::media::PixelImage src;
                    u64 total = 0;
                    std::vector<u8> bytes;
                    if (pitch > 0 && t.max_length() != 0 &&
                        vitreo::media::pixel_layout(vt->format, vt->width, vt->height, pitch, nullptr, src, &total) &&
                        total <= t.max_length()) {
                        bytes.resize(total);
                        ok = m.memory().read_bytes(data, bytes.data(), total).is_ok() &&
                             vitreo::media::pixel_layout(vt->format, vt->width, vt->height, pitch, bytes.data(), src, &total);
                    }
                    (void)t.unlock(m, 0);
                    if (ok) ok = convert_view(*vt, area, src, pic);
                }
                t.close(m);
                if (!ok) return false;
            } else {
                t.close(m);
            }
        }
        if (!read) {
            MftInputSample in;
            if (failed(mft_read_input_sample(m_rt, m, sample, in))) return false;
            if (!convert(*vt, area, in.bytes, pic)) return false;
        }
        pic.time = time;
        pic.interlaced = fields.interlaced;
        pic.bottom_first = fields.bottom_first;
        if (id() != 0) {
            std::lock_guard<std::mutex> lock(m_core->mu);
            m_core->streams[id()].pic = std::move(pic);
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(m_core->mu);
            if (m_core->shutdown) return false;
            if (time < m_core->drop_until) return false;  // DropTime's interval
            apply_video_processing(*m_core, pic.px, pic.w, pic.h, pic.interlaced, pic.bottom_first);
            mix_locked(pic);
            m_core->frame = std::move(pic);
            m_core->image = true;
        }
        m_core->present();
        return true;
    }
    void on_clock(Marshaler& m, ClockNote note, i64 system, i64 offset, float rate) override {
        (void)system; (void)offset; (void)rate;
        if (note == ClockNote::Stop) drop_kept(m);
        if (id() != 0) return;
        bool repaint = false;
        {
            std::lock_guard<std::mutex> lock(m_core->mu);
            switch (note) {
                case ClockNote::Start:
                case ClockNote::Restart:
                    m_core->clock = EvrCore::Clock::Running;
                    m_core->ended = false;
                    break;
                case ClockNote::Pause: m_core->clock = EvrCore::Clock::Paused; break;
                case ClockNote::Stop:
                    m_core->clock = EvrCore::Clock::Stopped;
                    // A Stop before the end releases the presented sample
                    // (recorded == EVRF frame step "stopped GetCurrentImage
                    // -> c00d36b2", a Stop while scrubbing); after the end
                    // the frame RepaintVideo restored stays (recorded
                    // == EVR session "stopped GetCurrentImage -> 00000000
                    // 480x360").
                    if (!m_core->ended) m_core->image = false;
                    // MFVideoRenderPrefs_DoNotRepaintOnStop: without it the
                    // last frame stays on screen (Learn).
                    repaint = false;
                    break;
                case ClockNote::Rate: break;
            }
        }
        if (repaint) m_core->present();
    }
    /// ProcessSample with a hosted presenter: straight to the mixer (the
    /// vtable slot and the session's fast path alike).
    [[nodiscard]] u32 process_sample(Marshaler& m, GuestAddr sample) override {
        const bool own_presenter = m_core->paired.load(std::memory_order_acquire);
        if (typed() && own_presenter)
            if (auto host = m_core->hosted()) return deliver_now(m, sample, [&](i64) { return deliver_paired(m, *host, sample); });
        if (typed() && !own_presenter)
            if (auto host = m_core->hosted()) {
                const u32 hr = deliver_now(m, sample, [&](i64) { return host->sample(m, id(), sample); });
                // The hosted mixer holds the sample: prerolled (Learn
                // NotifyPreroll: MEStreamSinkPrerolled once it has enough).
                if (!failed(hr) && m_preroll.exchange(false)) post(m, kMEStreamSinkPrerolled, S_OK_HR);
                return hr;
            }
        return MfStreamSinkBase::process_sample(m, sample);
    }
    /// The default pair: the sample goes to the mixer when it accepts data
    /// (GetInputStatus), else it is kept (kDeliverKept) until the
    /// presenter takes a frame out of the mixer (hand_on_kept). Samples
    /// behind a kept one are kept after it.
    [[nodiscard]] u32 deliver_paired(Marshaler& m, EvrPluginHost& host, GuestAddr sample) {
        u64 seen = 0;
        {
            std::lock_guard<std::mutex> lock(m_kept_mu);
            if (!m_kept.empty()) {
                m_rt.add_ref(m, sample);
                m_kept.push_back(sample);
                return kDeliverKept;
            }
            seen = m_taken;
        }
        for (;;) {
            const u32 hr = host.sample(m, id(), sample, true);
            if (hr != kMF_E_NOTACCEPTING) {
                if (!failed(hr) && m_preroll.exchange(false)) post(m, kMEStreamSinkPrerolled, S_OK_HR);
                return hr;
            }
            std::lock_guard<std::mutex> lock(m_kept_mu);
            if (m_taken != seen) {  // a frame was taken meanwhile: the mixer may accept now
                seen = m_taken;
                continue;
            }
            m_rt.add_ref(m, sample);
            m_kept.push_back(sample);
            return kDeliverKept;
        }
    }
    /// Releases the kept samples (flush, the clock stopping, shutdown).
    void drop_kept(Marshaler& m) {
        std::deque<GuestAddr> drop;
        {
            std::lock_guard<std::mutex> lock(m_kept_mu);
            drop.swap(m_kept);
        }
        for (GuestAddr s : drop) (void)m_rt.release(m, s);
    }
    /// Flush: the queue, then a hosted presenter's FLUSH and the mixer's
    /// COMMAND_FLUSH (recorded == EVR scrub session "scrub 0.5 s call:
    /// ProcessMessage(MFVP_MESSAGE_FLUSH)" at a seek while running).
    [[nodiscard]] u32 flush(Marshaler& m) override {
        drop_kept(m);
        const u32 hr = MfStreamSinkBase::flush(m);
        if (!failed(hr))
            if (auto host = m_core->hosted()) host->flush(m);
        return hr;
    }
    /// A hosted presenter steps the frames itself (MFVP_MESSAGE_STEP;
    /// recorded == EVR scrub session "scrub probe presenter": every frame
    /// to the end goes to the mixer, no MEStreamSinkScrubSampleComplete
    /// without the presenter's EC_SCRUB_TIME).
    [[nodiscard]] bool scrubs_itself() const override { return !m_core->hosted(); }
    void on_scrubbed(Marshaler& m, i64 time) override {
        // Learn "Scrubbing": the frame shown at rate 0 is reported with
        // MEStreamSinkScrubSampleComplete, MF_EVENT_SCRUBSAMPLE_TIME = its
        // presentation time (the default presenter's EC_SCRUB_TIME,
        // EvrEventSink), only on the reference stream.
        if (id() != 0) return;
        EvrEventSink::Event e;
        e.type = kMEStreamSinkScrubSampleComplete;
        MfAttributeStore::Item t;
        t.key = MF_EVENT_SCRUBSAMPLE_TIME;
        t.vt = kVtUi8;
        t.u64v = static_cast<u64>(time);
        e.attr = t;
        raise(m, e);
    }
    void on_marker(Marshaler& m, u32 kind) override {
        // Learn "How to Write an EVR Presenter": MFVP_MESSAGE_ENDOFSTREAM
        // after the end-of-segment marker; recorded == EVR session "ended
        // GetCurrentImage -> c00d36b2" (the presenter holds no current
        // sample at the end of the stream; RepaintVideo shows the last one
        // again: "RepaintVideo ended -> 0", then "stopped GetCurrentImage
        // -> 00000000 480x360").
        if (kind != kMFSTREAMSINK_MARKER_ENDOFSEGMENT) return;
        if (auto host = m_core->hosted()) {
            // Recorded "plugins mixer end of segment call:
            // ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM)", "plugins
            // presenter end of segment calls: none".
            host->end_of_segment(m, id());
            return;
        }
        if (id() != 0) return;
        std::lock_guard<std::mutex> lock(m_core->mu);
        m_core->image = false;
        m_core->ended = true;
    }

private:
    /// IMFGetService::GetService on the stream sink (Learn
    /// IMFVideoSampleAllocator: the EVR's stream sinks give it for
    /// MR_VIDEO_ACCELERATION_SERVICE; rows of == EVR stream sink allocator):
    /// MR_VIDEO_ACCELERATION_SERVICE + IID_IMFVideoSampleAllocator is the
    /// stream's own allocator (the same object every time, typed or not,
    /// over the presenter's IDirect3DDeviceManager9); everything else is the
    /// media sink's answer ("MFGetService(MR_VIDEO_RENDER_SERVICE,
    /// IDirect3DDeviceManager9) -> 00000000 other", "(MR_VIDEO_MIXER_SERVICE,
    /// IUnknown) -> 00000000 other", "(..., IMFVideoSampleAllocatorCallback)
    /// -> 80004002"); after Shutdown MF_E_STREAMSINK_REMOVED.
    u64 stream_service(Marshaler& m) {
        const GuestAddr riid = m.arg_ptr(2), out = m.arg_ptr(3);
        MfGuid svc{}, iid{};
        if (!MfAttributeStore::read_guid(m, m.arg_ptr(1), svc) || !MfAttributeStore::read_guid(m, riid, iid))
            return E_POINTER_HR;
        if (out == 0) return E_POINTER_HR;
        (void)m.write_ptr(out, 0);
        if (is_shut_down()) return kMF_E_STREAMSINK_REMOVED;
        if (svc == MR_VIDEO_ACCELERATION_SERVICE && iid == IID_IMFVideoSampleAllocator) {
            const GuestAddr cell = allocator(m);
            if (cell == 0) return E_OUTOFMEMORY_HR;
            m_rt.add_ref(m, cell);
            return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        if (!m_service) return kMF_E_UNSUPPORTED_SERVICE;
        return m_service(m, svc, iid, riid, out);
    }
    /// The stream's allocator cell (made on first use), 0 when out of memory.
    GuestAddr allocator(Marshaler& m) {
        {
            std::lock_guard<std::mutex> lock(m_vt_mu);
            if (m_alloc_cell) return m_alloc_cell;
        }
        auto a = std::make_shared<MfVideoSampleAllocator>(m_mgr, true);
        a->set_stream_sink_mode();
        const GuestAddr cell = m_rt.table.create(m, a, MfIface::VideoSampleAllocator);
        if (cell == 0) return 0;
        // The presenter's device manager (recorded samples on the "presenter
        // device"); none (a presenter without one) leaves the allocator in
        // its manager-less state.
        if (m_service) {
            const GuestAddr scratch = m_rt.task_alloc(24);
            if (scratch != 0 && MfAttributeStore::write_guid(m, scratch, IID_IDirect3DDeviceManager9)) {
                (void)m.write_ptr(scratch + 16, 0);
                if (!failed(m_service(m, MR_VIDEO_ACCELERATION_SERVICE, IID_IDirect3DDeviceManager9, scratch, scratch + 16))) {
                    const GuestAddr dm = static_cast<GuestAddr>(m.read_ptr(scratch + 16).value_or(0));
                    if (dm) {
                        (void)a->set_directx_manager(m, dm);
                        (void)m_rt.release(m, dm);
                    }
                }
            }
            if (scratch) m_rt.task_free(scratch);
        }
        std::lock_guard<std::mutex> lock(m_vt_mu);
        if (m_alloc_cell) {  // another thread made one first
            (void)m_rt.table.release(m, cell);
            return m_alloc_cell;
        }
        m_alloc = std::move(a);
        m_alloc_cell = cell;
        return cell;
    }

    /// The default mixer's input type check (Learn "EVR Media Type
    /// Negotiation"; recorded == EVR plugins "type steps": the base NV12
    /// type c00d36b4, + MF_MT_ALL_SAMPLES_INDEPENDENT S_OK).
    u32 parse(Marshaler& m, GuestAddr type, MftVideoType& vt, vitreo::media::PixelRect* area = nullptr) {
        u32 hr = S_OK_HR;
        auto items = m_mgr.types().read_type(m, type, hr);
        if (!items) return failed(hr) ? hr : kMF_E_INVALIDMEDIATYPE;
        const auto* major = find(*items, MF_MT_MAJOR_TYPE);
        if (!major || major->vt != kVtClsid || major->guid != mfguid::MFMediaType_Video) return kMF_E_INVALIDMEDIATYPE;
        const auto* ind = find(*items, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT);
        if (!ind || ind->vt != kVtUi4 || ind->u32v == 0) return kMF_E_INVALIDMEDIATYPE;
        if (failed(mft_parse_video_type(*items, vt))) return kMF_E_INVALIDMEDIATYPE;
        const auto& info = vitreo::media::pixel_format_info(vt.format);
        // A surface of a subsampled format has whole chroma samples
        // (recorded "IsMediaTypeSupported NV12 175x143 -> c00d36b4").
        if (vt.width % info.chroma_div_x != 0 || vt.height % info.chroma_div_y != 0) return kMF_E_INVALIDMEDIATYPE;
        if (area) *area = display_area(*items, vt);
        if (id() != 0) {
            // A substream mixes onto the reference stream: it needs its type
            // first (Learn "Enhanced Video Renderer").
            std::lock_guard<std::mutex> lock(m_core->mu);
            if (!m_core->typed) return kMF_E_INVALIDMEDIATYPE;
        }
        return S_OK_HR;
    }
    /// The area of the frame that is shown (Learn "Video Media Types:
    /// Picture Aspect Ratio", GetVideoDisplayArea): the pan-and-scan
    /// aperture when MF_MT_PAN_SCAN_ENABLED, else the minimum display
    /// aperture, else the geometric aperture, else the whole frame; an
    /// aperture outside the frame or empty is ignored.
    static vitreo::media::PixelRect display_area(const mfconv::Items& items, const MftVideoType& vt) {
        const vitreo::media::PixelRect whole{0, 0, static_cast<i32>(vt.width), static_cast<i32>(vt.height)};
        auto usable = [&](const std::optional<vitreo::media::PixelRect>& r) {
            return r && r->left >= 0 && r->top >= 0 && r->width() > 0 && r->height() > 0 && r->right <= whole.right &&
                   r->bottom <= whole.bottom;
        };
        const auto* pse = find(items, mfguid::MF_MT_PAN_SCAN_ENABLED);
        if (pse && pse->vt == kVtUi4 && pse->u32v != 0 && usable(vt.pan_scan)) return *vt.pan_scan;
        if (usable(vt.min_aperture)) return *vt.min_aperture;
        if (usable(vt.geo_aperture)) return *vt.geo_aperture;
        return whole;
    }
    /// The display @p area of @p bytes (type @p vt) as B, G, R, A at its size.
    static bool convert(const MftVideoType& vt, const vitreo::media::PixelRect& area, std::vector<u8>& bytes, EvrPicture& out) {
        vitreo::media::PixelImage src;
        if (!mft_picture_view(vt, bytes.data(), bytes.size(), src)) return false;
        return convert_view(vt, area, src, out);
    }
    /// The display @p area of the picture @p src (type @p vt) as B, G, R, A.
    static bool convert_view(const MftVideoType& vt, const vitreo::media::PixelRect& area, const vitreo::media::PixelImage& src,
                             EvrPicture& out) {
        vitreo::media::PixelImage dst;
        out.w = area.width();
        out.h = area.height();
        out.px.assign(static_cast<usize>(out.w) * static_cast<usize>(out.h) * 4, 0);
        u64 total = 0;
        if (!vitreo::media::pixel_layout(vitreo::media::PixelFormat::ARGB32, static_cast<u32>(out.w), static_cast<u32>(out.h),
                                 static_cast<i64>(out.w) * 4, out.px.data(), dst, &total))
            return false;
        vitreo::media::ConvertParams p;
        p.src_rect = area;
        p.in = vt.color;
        p.interlaced = vt.interlaced;
        p.palette_in = vt.has_palette ? &vt.palette : nullptr;
        if (!vitreo::media::convert_image(src, dst, p)) return false;
        if (!vitreo::media::pixel_format_info(vt.format).alpha)
            for (usize i = 3; i < out.px.size(); i += 4) out.px[i] = 0xff;
        return true;
    }
    /// The substreams by z-order and the alpha bitmap over @p ref.
    void mix_locked(EvrPicture& ref) const {
        std::vector<std::pair<u32, const EvrCore::Stream*>> subs;
        for (const auto& [sid, st] : m_core->streams)
            if (sid != 0 && st.pic.valid()) subs.emplace_back(st.z, &st);
        std::sort(subs.begin(), subs.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [z, st] : subs) {
            (void)z;
            blend_into(ref.px, ref.w, ref.h, st->pic.px.data(), st->pic.w, st->pic.h,
                       EvrRect{0, 0, st->pic.w, st->pic.h}, st->out, 1.0f, true, false, 0);
        }
        if (m_core->bitmap_set && m_core->bitmap.valid()) {
            const AlphaParams& a = m_core->bitmap_params;
            blend_into(ref.px, ref.w, ref.h, m_core->bitmap.px.data(), m_core->bitmap.w, m_core->bitmap.h, a.src, a.dst,
                       a.alpha, m_core->bitmap_per_pixel, (a.flags & kAbSrcColorKey) != 0, a.key);
        }
    }

    std::shared_ptr<EvrCore> m_core;
    mutable std::mutex m_vt_mu;
    std::optional<MftVideoType> m_vt;
    vitreo::media::PixelRect m_area;  ///< the shown area of m_vt's frame (display_area)
    bool m_host_typed{false};  ///< the hosted mixer took the current type
    std::atomic<bool> m_preroll{false};
    SinkService m_service;
    std::shared_ptr<MfVideoSampleAllocator> m_alloc;  ///< MR_VIDEO_ACCELERATION_SERVICE's allocator
    std::mutex m_kept_mu;
    std::deque<GuestAddr> m_kept;  ///< default pair: samples the mixer did not accept yet, one reference each
    u64 m_taken{0};                ///< frames the presenter took out of the mixer
    bool m_handing{false};         ///< hand_on_kept is running
    GuestAddr m_alloc_cell{0};                        ///< its cell, one reference
};

// ---------------------------------------------------------------------------
// Default mixer (the controls; IMFTransform and the plug-in protocol are
// in evr_mixer_transform.cpp)
// ---------------------------------------------------------------------------

/// IEVRTrustedVideoPlugin (evr.h) of a default plug-in: IsInTrustedVideoMode
/// 3 answers @p trusted, CanConstrict 4 answers @p can_hr (TRUE on S_OK; a
/// failure leaves the out value alone, recorded "trusted default mixer
/// CanConstrict -> c00d6d60 7" and "CanConstrict(NULL) -> c00d6d60"),
/// SetConstriction 5 and DisableImageExport 6 S_OK (recorded with 0, 100 and
/// TRUE / FALSE). NULL out values E_POINTER (recorded 80004003).
u64 evr_trusted_plugin(u32 slot, Marshaler& m, bool trusted, u32 can_hr) {
    switch (slot) {
        case 3: {
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            return m.write_u32(p, trusted ? 1u : 0u).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 4: {
            if (failed(can_hr)) return can_hr;
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            return m.write_u32(p, 1u).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 5:
        case 6: return S_OK_HR;
        default: return E_NOTIMPL_HR;
    }
}

/// IMFVideoPositionMapper over the core (the sink's and the mixer's).
/// IMFQualityAdvise on the default mixer and presenter: the EVR's rules (==
/// EVR quality and processor): MF_DROP_MODE_NONE / MF_QUALITY_NORMAL only,
/// NULL outs E_POINTER; DropTime S_OK (the EVR gives the mixer no IMFClock,
/// recorded "LookupService(...IID_IMFClock) 80004002", and the presenter
/// presents frames as they come out of the mixer, so there is nothing
/// queued to drop).
u64 evr_plugin_quality(u32 slot, Marshaler& m) {
    constexpr u32 kNoMoreDropModes = 0xc00da028u, kNoMoreQualityLevels = 0xc00da029u;
    switch (slot) {
        case 3: return static_cast<u32>(m.arg(1)) == 0 ? S_OK_HR : kNoMoreDropModes;
        case 4: return static_cast<u32>(m.arg(1)) == 0 ? S_OK_HR : kNoMoreQualityLevels;
        case 5:
        case 6: {
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            return m.write_u32(p, 0).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 7: return S_OK_HR;
        default: return E_NOTIMPL_HR;
    }
}

/// IMFRateSupport of the EVR (the sink answers its presenter's limits).
/// Learn "How to Write an EVR Presenter", IMFRateSupport: unthinned, the
/// rate does not exceed refresh rate (Hz) / video frame rate (fps) of the
/// presenter's media type, MulDiv(refresh, fps denominator, fps numerator),
/// FLT_MAX when either is unknown; thinned FLT_MAX; reverse the negative;
/// IsRateSupported MF_E_UNSUPPORTED_RATE above it. Recorded == EVR quality
/// values decoder session on winoracle-gpu (240 Hz, v.mp4 30 fps, x64 ==
/// x86): "evr GetFastestRate(forward) -> 8.000", "(forward, thin) ->
/// 3.40282e+38", "IsRateSupported(2.0) / (3.0) -> 00000000", ready and
/// running alike.
u64 evr_rate_support(EvrCore& c, u32 slot, Marshaler& m, bool presenter_own) {
    constexpr float kUnbounded = std::numeric_limits<float>::max();
    auto fastest = [&](bool thin) {
        if (thin) return kUnbounded;
        u32 hz = 0, n = 0, d = 0;
        if (c.mgr.runtime().services.display_refresh_hz) hz = c.mgr.runtime().services.display_refresh_hz();
        {
            std::lock_guard<std::mutex> lock(c.mu);
            n = c.fps_n;
            d = c.fps_d;
        }
        if (!hz || !n || !d) return kUnbounded;
        // MulDiv: the 64-bit product divided, rounded half away from zero.
        const u64 prod = static_cast<u64>(hz) * d;
        return static_cast<float>((prod + n / 2) / n);
    };
    // A hosted presenter's own IMFRateSupport sets the rates; the default
    // presenter's own interface (@p presenter_own), hosted or not, is that
    // answer, into the caller's cell.
    if (slot >= 3 && slot <= 5 && !presenter_own && !c.hosts_default_pair())
        if (auto host = c.hosted()) {
            const u64 a2 = slot == 5 ? float_bits(m.arg_f32(2)) : m.arg(2);
            u32 hr = 0;
            if (host->rate_support(m, slot, m.arg(1), a2, m.arg_ptr(3), hr)) return hr;
        }
    switch (slot) {
        case 3:
        case 4: {  // GetSlowestRate / GetFastestRate(MFRATE_DIRECTION, BOOL, float*)
            const GuestAddr out = m.arg_ptr(3);
            if (out == 0) return E_POINTER_HR;
            const bool reverse = static_cast<u32>(m.arg(1)) == 1;  // MFRATE_REVERSE
            const bool thin = static_cast<u32>(m.arg(2)) != 0;
            float v = slot == 3 ? 0.0f : fastest(thin);
            if (reverse) v = -v;
            return m.write_u32(out, float_bits(v)).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 5: {  // IsRateSupported(BOOL, float, float*)
            const bool thin = static_cast<u32>(m.arg(1)) != 0;
            const float rate = m.arg_f32(2);
            const GuestAddr out = m.arg_ptr(3);
            if (out) (void)m.write_u32(out, float_bits(rate));
            return std::fabs(rate) <= fastest(thin) ? S_OK_HR : kMF_E_UNSUPPORTED_RATE;
        }
        default: return E_NOTIMPL_HR;
    }
}

u32 map_position(EvrCore& c, Marshaler& m) {
    const float x = m.arg_f32(1), y = m.arg_f32(2);
    const u32 out_index = static_cast<u32>(m.arg(3)), in_index = static_cast<u32>(m.arg(4));
    const GuestAddr px = m.arg_ptr(5), py = m.arg_ptr(6);
    if (px == 0 || py == 0) return E_POINTER_HR;
    // Recorded "map stream 1 -> 80070057" (dwOutputStreamIndex 1: the mixer
    // has one output), "map (0.5,0.5) -> c00d6d60" untyped (outputs untouched).
    if (out_index != 0) return E_INVALIDARG_HR;
    EvrLayout lay;
    EvrNormRect src, sub{0, 0, 1, 1};
    {
        std::lock_guard<std::mutex> lock(c.mu);
        if (!c.typed) return kMF_E_TRANSFORM_TYPE_NOT_SET;
        auto it = c.streams.find(in_index);
        if (it == c.streams.end()) return kMF_E_INVALIDSTREAMNUMBER;
        if (in_index != 0) sub = it->second.out;
        src = c.src;
        EvrRect d = c.dest_locked();
        if (d.empty()) d = EvrRect{0, 0, c.native_w, c.native_h};
        lay = evr_layout(c.native_w, c.native_h, c.par_n, c.par_d, src, d, c.ar_mode);
    }
    float xi = 0, yi = 0;
    if (!evr_map_position(lay, src, x, y, xi, yi)) return kMF_E_TRANSFORM_TYPE_NOT_SET;
    if (in_index != 0) {
        // The substream covers its output rectangle of the composited frame.
        xi = (xi - sub.l) / (sub.r - sub.l);
        yi = (yi - sub.t) / (sub.b - sub.t);
    }
    if (m.write_u32(px, float_bits(xi)).is_err() || m.write_u32(py, float_bits(yi)).is_err()) return E_POINTER_HR;
    return S_OK_HR;
}

class EvrMixerObject final : public MfAttributeObject, public std::enable_shared_from_this<EvrMixerObject> {
public:
    static constexpr MfKind kKind = MfKind::EvrMixer;
    EvrMixerObject(MfPlatManager& mgr, std::shared_ptr<EvrCore> core)
        : MfAttributeObject(mgr.runtime()), m_mgr(mgr), m_core(std::move(core)),
          m_xform(mgr, make_hooks(m_core, this)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfAttributeObject::is_kind(k); }
    /// Recorded "default mixer interfaces: IID_IMFTransform IID_IMFVideoDeviceID
    /// IID_IMFTopologyServiceLookupClient IID_IMFGetService
    /// IID_IMFVideoMixerControl IID_IMFVideoMixerControl2 IID_IMFVideoProcessor
    /// IID_IMFVideoMixerBitmap IID_IMFVideoPositionMapper IID_IMFAttributes
    /// IID_IMFQualityAdvise IID_IMFClockStateSink IID_IDirect3DDeviceManager9"
    /// (no IMarshal, no IMFShutdown).
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        if (iid == IID_IMFTransform) return MfIface::Transform;
        if (iid == IID_IMFTopologyServiceLookupClient) return MfIface::TopologyServiceLookupClient;
        if (iid == IID_IMFQualityAdvise) return MfIface::QualityAdvise;
        if (iid == IID_IMFClockStateSink) return MfIface::ClockStateSink;
        if (iid == IID_IMFVideoMixerControl || iid == IID_IMFVideoMixerControl2) return MfIface::VideoMixerControl2;
        if (iid == IID_IMFVideoProcessor) return MfIface::VideoProcessor;
        if (iid == IID_IMFVideoMixerBitmap) return MfIface::VideoMixerBitmap;
        if (iid == IID_IMFVideoPositionMapper) return MfIface::VideoPositionMapper;
        if (iid == IID_IMFVideoDeviceID) return MfIface::VideoDeviceID;
        if (iid == IID_IMFGetService) return MfIface::GetService;
        // Recorded "trusted default mixer QI IEVRTrustedVideoPlugin -> 00000000".
        if (iid == kIidEvrTrustedVideoPlugin) return MfIface::EvrTrustedVideoPlugin;
        return MfAttributeObject::query(iid);
    }
    /// IDirect3DDeviceManager9: the mixer's own device manager (a separate
    /// object, as the recorded QI answers it before any
    /// MFT_MESSAGE_SET_D3D_MANAGER).
    [[nodiscard]] std::optional<u32> query_forward(Marshaler& m, const MfGuid& iid, GuestAddr riid,
                                                   GuestAddr out) override {
        if (iid != IID_IDirect3DDeviceManager9) return std::nullopt;
        if (out == 0) return E_POINTER_HR;
        const GuestAddr cell = own_manager(m);
        if (cell == 0) {
            (void)m.write_ptr(out, 0);
            return E_OUTOFMEMORY_HR;
        }
        return m_rt.query(m, cell, riid, out);
    }
    void on_final_release(Marshaler& m) override {
        release_services(m);
        m_xform.release_all(m);
        GuestAddr own = 0;
        {
            std::lock_guard<std::mutex> lock(m_plug_mu);
            own = m_own_manager;
            m_own_manager = 0;
        }
        (void)m_rt.release(m, own);
        MfAttributeObject::on_final_release(m);
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        switch (iface) {
            case MfIface::Transform: return m_xform.call(slot, m);
            case MfIface::TopologyServiceLookupClient:
                if (slot == 3) return init_services(m, m.arg_ptr(1));
                if (slot == 4) {
                    release_services(m);
                    return S_OK_HR;
                }
                return E_NOTIMPL_HR;
            case MfIface::QualityAdvise: return evr_plugin_quality(slot, m);
            case MfIface::ClockStateSink:
                // IMFClockStateSink (OnClockStart 3 .. OnClockSetRate 7): the
                // mixer keeps no clock state; the EVR does not call it
                // (recorded "pause calls: none").
                return slot >= 3 && slot <= 7 ? S_OK_HR : E_NOTIMPL_HR;
            case MfIface::VideoMixerControl2: return call_control(slot, m);
            case MfIface::VideoProcessor: return call_processor(slot, m);
            case MfIface::VideoMixerBitmap: return call_bitmap(slot, m);
            case MfIface::VideoPositionMapper: return slot == 3 ? map_position(*m_core, m) : E_NOTIMPL_HR;
            case MfIface::EvrTrustedVideoPlugin:
                // Recorded (== EVR rate probe "trusted default mixer"): in
                // trusted video mode; CanConstrict MF_E_TRANSFORM_TYPE_NOT_SET
                // until the output type is set, the out value untouched and
                // checked after (NULL also gives c00d6d60), then S_OK TRUE
                // ("typed mixer CanConstrict 00000000 1").
                return evr_trusted_plugin(slot, m, true, m_xform.output_typed() ? S_OK_HR : kMF_E_TRANSFORM_TYPE_NOT_SET);
            case MfIface::VideoDeviceID: {
                if (slot != 3) return E_NOTIMPL_HR;
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_HR;  // recorded "default mixer GetDeviceID(NULL) -> 80004003"
                return MfAttributeStore::write_guid(m, p, kIID_IDirect3DDevice9) ? S_OK_HR : E_POINTER_HR;
            }
            case MfIface::GetService: {
                if (slot != 3) return E_NOTIMPL_HR;
                MfGuid svc{}, iid{};
                if (!MfAttributeStore::read_guid(m, m.arg_ptr(1), svc) || !MfAttributeStore::read_guid(m, m.arg_ptr(2), iid))
                    return E_POINTER_HR;
                return get_service(m, svc, iid, m.arg_ptr(3));
            }
            default: return MfAttributeObject::call(iface, slot, m);
        }
    }
    [[nodiscard]] EvrMixerTransform& transform() { return m_xform; }
    /// IMFGetService on the mixer: recorded "EVR mixer MFGetService(
    /// MR_VIDEO_MIXER_SERVICE): 00000000=[IUnknown,IMFVideoPositionMapper,
    /// IMFVideoMixerControl,IMFVideoMixerControl2,IMFVideoProcessor,
    /// IMFVideoMixerBitmap] 80004002=[...]", every other service c00d36ba.
    u32 get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out) {
        if (out != 0) (void)m.write_ptr(out, 0);
        if (svc != MR_VIDEO_MIXER_SERVICE) return kMF_E_UNSUPPORTED_SERVICE;
        MfIface want{};
        if (iid == kIID_IUnknown || iid == IID_IMFVideoMixerControl || iid == IID_IMFVideoMixerControl2) {
            want = MfIface::VideoMixerControl2;
        } else if (iid == IID_IMFVideoPositionMapper) {
            want = MfIface::VideoPositionMapper;
        } else if (iid == IID_IMFVideoProcessor) {
            want = MfIface::VideoProcessor;
        } else if (iid == IID_IMFVideoMixerBitmap) {
            want = MfIface::VideoMixerBitmap;
        } else {
            return E_NOINTERFACE_HR;
        }
        if (out == 0) return E_POINTER_HR;
        GuestAddr cell = 0;
        if (iid == kIID_IUnknown) {
            cell = m_rt.table.primary_cell(*this);
        } else {
            cell = m_rt.table.cell_for(m, shared_from_this(), want);
        }
        if (cell == 0) return E_OUTOFMEMORY_HR;
        m_rt.add_ref(m, cell);
        return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
    }

private:
    u64 call_control(u32 slot, Marshaler& m) {
        EvrCore& c = *m_core;
        switch (slot) {
            case 3: {  // SetStreamZOrder(DWORD, DWORD)
                const u32 id = static_cast<u32>(m.arg(1)), z = static_cast<u32>(m.arg(2));
                std::lock_guard<std::mutex> lock(c.mu);
                // Learn: the z-order is below the stream count, the reference
                // stream's is 0, a substream's above it (recorded
                // "SetStreamZOrder(0, 1) / (1, 1) -> 80070057" with one stream).
                if (z >= c.streams.size()) return E_INVALIDARG_HR;
                auto it = c.streams.find(id);
                if (it == c.streams.end()) return kMF_E_INVALIDSTREAMNUMBER;
                if ((id == 0) != (z == 0)) return E_INVALIDARG_HR;
                it->second.z = z;
                return S_OK_HR;
            }
            case 4: {  // GetStreamZOrder(DWORD, DWORD*)
                const u32 id = static_cast<u32>(m.arg(1));
                const GuestAddr p = m.arg_ptr(2);
                if (p == 0) return E_POINTER_HR;
                std::lock_guard<std::mutex> lock(c.mu);
                auto it = c.streams.find(id);
                if (it == c.streams.end()) return kMF_E_INVALIDSTREAMNUMBER;  // recorded "GetStreamZOrder(1) -> c00d36b3 unchanged"
                return m.write_u32(p, it->second.z).is_ok() ? S_OK_HR : E_POINTER_HR;
            }
            case 5: {  // SetStreamOutputRect(DWORD, const MFVideoNormalizedRect*)
                const u32 id = static_cast<u32>(m.arg(1));
                const GuestAddr p = m.arg_ptr(2);
                if (p == 0) return E_POINTER_HR;  // recorded "SetStreamOutputRect(0, NULL) -> 80004003"
                EvrNormRect r;
                if (!read_nrect(m, p, r)) return E_POINTER_HR;
                std::lock_guard<std::mutex> lock(c.mu);
                auto it = c.streams.find(id);
                if (it == c.streams.end()) return kMF_E_INVALIDSTREAMNUMBER;  // recorded "(5, half) -> c00d36b3"
                if (!valid_nrect(r)) return E_INVALIDARG_HR;                  // recorded "(0, inverted) -> 80070057"
                it->second.out = r;
                return S_OK_HR;
            }
            case 6: {  // GetStreamOutputRect(DWORD, MFVideoNormalizedRect*)
                const u32 id = static_cast<u32>(m.arg(1));
                const GuestAddr p = m.arg_ptr(2);
                if (p == 0) return E_POINTER_HR;
                std::lock_guard<std::mutex> lock(c.mu);
                auto it = c.streams.find(id);
                if (it == c.streams.end()) return kMF_E_INVALIDSTREAMNUMBER;
                return write_nrect(m, p, it->second.out) ? S_OK_HR : E_POINTER_HR;
            }
            case 7: {  // SetMixingPrefs(DWORD); recorded "0x20 -> 80070057", "0 -> 0"
                const u32 v = static_cast<u32>(m.arg(1));
                if ((v & ~kMixPrefsMask) != 0) return E_INVALIDARG_HR;
                std::lock_guard<std::mutex> lock(c.mu);
                c.mix_prefs = v;
                return S_OK_HR;
            }
            case 8: {  // GetMixingPrefs(DWORD*)
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_HR;
                std::lock_guard<std::mutex> lock(c.mu);
                return m.write_u32(p, c.mix_prefs).is_ok() ? S_OK_HR : E_POINTER_HR;
            }
            default: return E_NOTIMPL_HR;
        }
    }

    u64 call_processor(u32 slot, Marshaler& m) {
        EvrCore& c = *m_core;
        if (slot == 13 || slot == 14) {  // Get / SetBackgroundColor (recorded "GetBackgroundColor after -> 1056816")
            std::lock_guard<std::mutex> lock(c.mu);
            if (slot == 14) {
                c.background = static_cast<u32>(m.arg(1));
                return S_OK_HR;
            }
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            return m.write_u32(p, c.background).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        if (slot < 3 || slot > 12) return E_NOTIMPL_HR;
        // Recorded == EVR quality and processor (winoracle-gpu): the pointer
        // and flag checks come before the type check ("untyped
        // GetAvailableVideoProcessorModes(NULL) -> 80004003",
        // "GetProcAmpRange(Brightness, NULL) -> 80004003", "SetProcAmpValues(0,
        // values) -> 80070057"), then MF_E_TRANSFORM_TYPE_NOT_SET before a
        // type (outputs untouched).
        constexpr u32 kProcAmpAll = 0xF;  // DXVA2_ProcAmp_Brightness..Saturation (dxva2api.h)
        const u32 flags = static_cast<u32>(m.arg(1));
        switch (slot) {
            case 3:  // GetAvailableVideoProcessorModes(UINT*, GUID**): the count is required, the list
                     // is not ("pm GetAvailableVideoProcessorModes(count, NULL) -> 0", count 4)
                if (m.arg_ptr(1) == 0) return E_POINTER_HR;
                break;
            case 7:   // GetProcAmpRange(DWORD, DXVA2_ValueRange*)
            case 10:  // GetFilteringRange(DWORD, DXVA2_ValueRange*)
            case 11:  // GetFilteringValue(DWORD, DXVA2_Fixed32*)
            case 5:   // GetVideoProcessorMode(LPGUID)
                if (m.arg_ptr(slot == 5 ? 1 : 2) == 0) return E_POINTER_HR;
                break;
            case 8:  // GetProcAmpValues(DWORD, DXVA2_ProcAmpValues*)
            case 9:  // SetProcAmpValues(DWORD, DXVA2_ProcAmpValues*)
                if (flags == 0 || (flags & ~kProcAmpAll) != 0) return E_INVALIDARG_HR;
                if (m.arg_ptr(2) == 0) return E_POINTER_HR;
                break;
            default: break;
        }
        bool typed = false;
        {
            std::lock_guard<std::mutex> lock(c.mu);
            typed = c.typed;
        }
        if (!typed) return kMF_E_TRANSFORM_TYPE_NOT_SET;
        std::lock_guard<std::mutex> lock(c.mu);
        switch (slot) {
            case 3: {  // GetAvailableVideoProcessorModes: the recorded four, CoTaskMemAlloc'd
                if (m.arg_ptr(2) == 0)
                    return m.write_u32(m.arg_ptr(1), static_cast<u32>(kVpModes.size())).is_ok() ? S_OK_HR : E_POINTER_HR;
                const GuestAddr list = m_rt.task_alloc(16 * kVpModes.size());
                if (list == 0) return E_OUTOFMEMORY_HR;
                for (usize i = 0; i < kVpModes.size(); ++i) (void)MfAttributeStore::write_guid(m, list + 16 * i, kVpModes[i].mode);
                // Both outputs or neither; the list is freed when one is not
                // writable, so a refused call leaks nothing.
                if (m.write_ptr(m.arg_ptr(2), list).is_err()) {
                    m_rt.task_free(list);
                    return E_POINTER_HR;
                }
                if (m.write_u32(m.arg_ptr(1), static_cast<u32>(kVpModes.size())).is_err()) {
                    (void)m.write_ptr(m.arg_ptr(2), 0);
                    m_rt.task_free(list);
                    return E_POINTER_HR;
                }
                return S_OK_HR;
            }
            case 4: {  // GetVideoProcessorCaps(LPGUID, DXVA2_VideoProcessorCaps*)
                const GuestAddr g = m.arg_ptr(1), out = m.arg_ptr(2);
                if (g == 0 || out == 0) return E_POINTER_HR;
                MfGuid want{};
                if (!MfAttributeStore::read_guid(m, g, want)) return E_POINTER_HR;
                for (const auto& v : kVpModes) {
                    if (!(v.mode == want)) continue;
                    // DeviceCaps, InputPool, NumForward/BackwardRefSamples,
                    // Reserved, DeinterlaceTechnology, ProcAmpControlCaps,
                    // VideoProcessorOperations, NoiseFilterTechnology,
                    // DetailFilterTechnology.
                    const u32 caps[10] = {kVpDeviceCaps, 0, 0, 0, 0, v.deinterlace, kVpProcAmpCaps, kVpOperations, kVpNoiseFilter, kVpDetailFilter};
                    for (u32 i = 0; i < 10; ++i)
                        if (m.write_u32(out + 4 * i, caps[i]).is_err()) return E_POINTER_HR;
                    return S_OK_HR;
                }
                return E_INVALIDARG_HR;
            }
            case 5: {  // GetVideoProcessorMode
                MfGuid cur{};
                if (c.vp_mode) cur = kVpModes[*c.vp_mode].mode;
                if (!MfAttributeStore::write_guid(m, m.arg_ptr(1), cur)) return E_POINTER_HR;
                return c.vp_mode ? S_OK_HR : 1;  // no mode chosen: S_FALSE, GUID_NULL ("typed GetVideoProcessorMode -> 00000001 GUID_NULL")
            }
            case 6: {  // SetVideoProcessorMode(LPGUID): one of the listed modes ("pm SetVideoProcessorMode(bogus) / (GUID_NULL) -> 80070057")
                const GuestAddr g = m.arg_ptr(1);
                if (g == 0) return E_POINTER_HR;
                MfGuid want{};
                if (!MfAttributeStore::read_guid(m, g, want)) return E_POINTER_HR;
                for (usize i = 0; i < kVpModes.size(); ++i) {
                    if (!(kVpModes[i].mode == want)) continue;
                    c.vp_mode = i;
                    if (!c.vp_values_set) {
                        // The defaults at the first mode; later modes keep the
                        // values ("pm mode 1 GetProcAmpValues(all) -> b 10 ..."
                        // after mode 0's sets).
                        for (usize k = 0; k < 4; ++k) c.procamp[k] = kVpProcAmpRanges[k].def;
                        for (usize k = 1; k < c.filters.size(); ++k) c.filters[k] = kVpFilterRanges[k].def;
                        c.vp_values_set = true;
                    }
                    return S_OK_HR;
                }
                return E_INVALIDARG_HR;
            }
            case 7: {  // GetProcAmpRange(DWORD, DXVA2_ValueRange*): one flag; recorded "typed ... -> c00d36b2" before a mode
                if (!c.vp_mode) return kMF_E_INVALIDREQUEST;
                const int k = vp_procamp_index(flags);
                if (k < 0) return E_INVALIDARG_HR;
                return write_vp_range(m, m.arg_ptr(2), kVpProcAmpRanges[static_cast<usize>(k)]);
            }
            case 8: {  // GetProcAmpValues: the requested members ("typed GetProcAmpValues(all) -> 0 b 0 c 0 h 0 s 0" before a mode)
                const GuestAddr v = m.arg_ptr(2);
                for (u32 i = 0; i < 4; ++i)
                    if ((flags >> i) & 1u)
                        if (m.write_u32(v + 4 * i, c.vp_values_set ? c.procamp[i] : 0).is_err()) return E_POINTER_HR;
                return S_OK_HR;
            }
            case 9: {  // SetProcAmpValues: every requested member in its range, or nothing changes ("Brightness, 1000 -> 80070057")
                const GuestAddr v = m.arg_ptr(2);
                std::array<u32, 4> next = c.procamp;
                for (u32 i = 0; i < 4; ++i) {
                    if (!((flags >> i) & 1u)) continue;
                    const auto rx = m.read_u32(v + 4 * i);
                    if (rx.is_err()) return E_POINTER_HR;  // unreadable values: nothing changes
                    const u32 x = rx.value();
                    if (!vp_in_range(x, c.vp_mode ? kVpProcAmpRanges[i] : kVpNoModeRange)) return E_INVALIDARG_HR;
                    next[i] = x;
                }
                // Before a mode every range is zero (recorded "pm before mode
                // SetProcAmpValues(Brightness, 0) -> 0", "(Brightness, 10)" and
                // "(Contrast, 1) -> 80070057"); the values stay those the first
                // mode resets to its defaults.
                if (c.vp_mode) c.procamp = next;
                return S_OK_HR;
            }
            case 10: {  // GetFilteringRange(DWORD, DXVA2_ValueRange*): settings 1..12 ("GetFilteringRange(13) -> 80070057")
                if (!c.vp_mode) return kMF_E_INVALIDREQUEST;  // also for setting 99 (recorded)
                if (flags < 1 || flags > 12) return E_INVALIDARG_HR;
                return write_vp_range(m, m.arg_ptr(2), kVpFilterRanges[flags]);
            }
            case 11: {  // GetFilteringValue ("typed GetFilteringValue(NoiseFilterLumaLevel) -> 0 0")
                if (flags < 1 || flags > 12) return E_INVALIDARG_HR;
                return m.write_u32(m.arg_ptr(2), c.vp_values_set ? c.filters[flags] : 0).is_ok() ? S_OK_HR : E_POINTER_HR;
            }
            case 12: {  // SetFilteringValue(DWORD, DXVA2_Fixed32*)
                const GuestAddr v = m.arg_ptr(2);
                if (v == 0) return E_POINTER_HR;
                if (flags < 1 || flags > 12) return E_INVALIDARG_HR;
                const auto rx = m.read_u32(v);
                if (rx.is_err()) return E_POINTER_HR;
                const u32 x = rx.value();
                // Before a mode every range is zero: only 0 is taken, and not
                // kept (recorded "pm before mode SetFilteringValue(1, 0) -> 0",
                // "(1, 0.5)", "(1, -1)", "(7, 1) -> 80070057").
                if (!c.vp_mode) return x == 0 ? S_OK_HR : E_INVALIDARG_HR;
                const VpRange& r = kVpFilterRanges[flags];
                // The detail filters (settings 7..12) take only their default:
                // the modes report DetailFilterTechnology Unknown (recorded "pm
                // again mode n caps -> detail 1"; "SetFilteringValue(7, 1)",
                // "(7, 0.5)" and "(7, max) -> 80070057" with the range [0, 2],
                // "(7, 0) -> 0"; 8..12, ranges of zero, accept their 0).
                if (!vp_in_range(x, r) || (flags >= 7 && x != r.def)) return E_INVALIDARG_HR;
                c.filters[flags] = x;
                return S_OK_HR;
            }
            default: break;
        }
        return E_NOTIMPL_HR;
    }

    struct VpRange {
        u32 min, max, def, step;  ///< DXVA2_Fixed32 raw (Fraction | Value << 16)
    };
    static u32 vp_fx(i32 value, u32 fraction) { return (static_cast<u32>(static_cast<u16>(value)) << 16) | (fraction & 0xFFFF); }
    static i64 vp_signed(u32 raw) { return static_cast<i64>(static_cast<i32>(raw)); }
    static bool vp_in_range(u32 x, const VpRange& r) {
        return vp_signed(x) >= vp_signed(r.min) && vp_signed(x) <= vp_signed(r.max);
    }
    static int vp_procamp_index(u32 flag) {
        switch (flag) {
            case 1: return 0;  // DXVA2_ProcAmp_Brightness
            case 2: return 1;  // DXVA2_ProcAmp_Contrast
            case 4: return 2;  // DXVA2_ProcAmp_Hue
            case 8: return 3;  // DXVA2_ProcAmp_Saturation
            default: return -1;
        }
    }
    static u32 write_vp_range(Marshaler& m, GuestAddr out, const VpRange& r) {
        const u32 v[4] = {r.min, r.max, r.def, r.step};
        for (u32 i = 0; i < 4; ++i)
            if (m.write_u32(out + 4 * i, v[i]).is_err()) return E_POINTER_HR;
        return S_OK_HR;
    }
    static constexpr u32 kVpDeviceCaps = 0x1, kVpOperations = 0x6f7, kVpProcAmpCaps = 0xF,
                         kVpNoiseFilter = kDXVA2_NoiseFilterTech_MosquitoNoise;
    static constexpr u32 kVpDetailFilter = 0x1;  // DXVA2_DetailFilterTech_Unknown (recorded "detail 1")
    static constexpr VpRange kVpNoModeRange{0, 0, 0, 0};  // every range before a mode (recorded)
    // "GetProcAmpRange(1) min -100 max 100 def 0 step 1", "(2) min 0.1 max 2
    // def 1 step 0.01", "(4) min -180 max 180 def 0 step 1", "(8) min 0 max 2
    // def 1 step 0.01" (Fixed32 fractions as recorded).
    static inline const std::array<VpRange, 4> kVpProcAmpRanges = {{
        {vp_fx(-100, 0), vp_fx(100, 0), vp_fx(0, 0), vp_fx(1, 0)},
        {vp_fx(0, 6553), vp_fx(2, 0), vp_fx(1, 0), vp_fx(0, 655)},
        {vp_fx(-180, 0), vp_fx(180, 0), vp_fx(0, 0), vp_fx(1, 0)},
        {vp_fx(0, 0), vp_fx(2, 0), vp_fx(1, 0), vp_fx(0, 655)},
    }};
    // By setting (index 0 unused): noise luma / chroma level [0, 0.87] step
    // 0.01, detail luma level [0, 2] step 0.01, every other range zero.
    static inline const std::array<VpRange, 13> kVpFilterRanges = {{
        {0, 0, 0, 0},
        {0, vp_fx(0, 57016), 0, vp_fx(0, 655)},
        {0, 0, 0, 0}, {0, 0, 0, 0},
        {0, vp_fx(0, 57016), 0, vp_fx(0, 655)},
        {0, 0, 0, 0}, {0, 0, 0, 0},
        {0, vp_fx(2, 0), 0, vp_fx(0, 655)},
        {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0},
    }};

    u64 call_bitmap(u32 slot, Marshaler& m) {
        EvrCore& c = *m_core;
        switch (slot) {
            case 3: {  // SetAlphaBitmap(const MFVideoAlphaBitmap*)
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_HR;
                const bool is64 = m.cpu_is_64bit();
                const u32 from_dc = m.read_u32(p).value_or(0);
                const u64 handle = static_cast<u64>(m.read_ptr(p + (is64 ? 8 : 4)).value_or(0));
                AlphaParams a;
                if (!read_alpha_params(m, p + (is64 ? 16 : 8), a)) return E_POINTER_HR;
                if ((a.flags & ~kAbMask) != 0) return E_INVALIDARG_HR;
                EvrPicture bmp;
                bool per_pixel = false;
                if (from_dc == 0) {
                    // MFVideoAlphaBitmap.pDDS: an IDirect3DSurface9, read
                    // through its LockRect (the D3D9 bridge's surfaces).
                    if (const u32 hr = read_surface_bitmap(m, static_cast<GuestAddr>(handle), bmp, per_pixel); failed(hr)) return hr;
                } else {
                    // Learn MFVideoAlphaBitmapFlags: EntireDDS applies to a
                    // surface only.
                    if ((a.flags & kAbEntireDDS) != 0) return E_INVALIDARG_HR;
                    const auto& read = m_rt.services.read_dc_bitmap;
                    if (!read || !read(handle, bmp.w, bmp.h, bmp.px) || !bmp.valid()) return E_INVALIDARG_HR;
                }
                AlphaParams full;
                full.src = EvrRect{0, 0, bmp.w, bmp.h};
                // EntireDDS: the whole surface, rcSrc ignored (Learn).
                AlphaParams given = a;
                if ((given.flags & kAbEntireDDS) != 0) given.flags &= ~kAbSrcRect;
                if (const u32 hr = merge(full, given, bmp.w, bmp.h); failed(hr)) return hr;
                std::lock_guard<std::mutex> lock(c.mu);
                c.bitmap = std::move(bmp);
                c.bitmap_params = full;
                c.bitmap_per_pixel = per_pixel;
                c.bitmap_surface = from_dc == 0;
                c.bitmap_set = true;
                return S_OK_HR;
            }
            case 4: {  // ClearAlphaBitmap; recorded "before -> c00d36b6"
                std::lock_guard<std::mutex> lock(c.mu);
                if (!c.bitmap_set) return kMF_E_NOT_INITIALIZED;
                c.bitmap_set = false;
                c.bitmap = EvrPicture{};
                return S_OK_HR;
            }
            case 5: {  // UpdateAlphaBitmapParameters(const MFVideoAlphaBitmapParams*)
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_HR;
                AlphaParams a;
                if (!read_alpha_params(m, p, a)) return E_POINTER_HR;
                std::lock_guard<std::mutex> lock(c.mu);
                if (!c.bitmap_set) return kMF_E_NOT_INITIALIZED;
                if ((a.flags & ~kAbMask) != 0 || ((a.flags & kAbEntireDDS) != 0 && !c.bitmap_surface)) return E_INVALIDARG_HR;
                AlphaParams next = c.bitmap_params;
                if ((a.flags & kAbEntireDDS) != 0) {  // the whole surface, rcSrc ignored
                    a.flags &= ~kAbSrcRect;
                    next.src = EvrRect{0, 0, c.bitmap.w, c.bitmap.h};
                }
                // Recorded "UpdateAlphaBitmapParameters(alpha 2) -> 0" with the
                // flags GetAlphaBitmapParameters reported (0): only flagged
                // members change, so an unflagged alpha is not checked.
                if (const u32 hr = merge(next, a, c.bitmap.w, c.bitmap.h); failed(hr)) return hr;
                c.bitmap_params = next;
                return S_OK_HR;
            }
            case 6: {  // GetAlphaBitmapParameters(MFVideoAlphaBitmapParams*)
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_HR;
                std::lock_guard<std::mutex> lock(c.mu);
                if (!c.bitmap_set) return kMF_E_NOT_INITIALIZED;  // recorded "before -> c00d36b6 flags cccccccc"
                AlphaParams out = c.bitmap_params;
                out.flags = 0;  // recorded "after -> 00000000 flags 00000000 src 0,0,32,16 ..."
                return write_alpha_params(m, p, out) ? S_OK_HR : E_POINTER_HR;
            }
            default: return E_NOTIMPL_HR;
        }
    }
    /// MFVideoAlphaBitmap.pDDS: the surface's pixels (B, G, R, A), read once
    /// at SetAlphaBitmap. IDirect3DSurface9 GetDesc 12, LockRect 13,
    /// UnlockRect 14 (d3d9.h). Recorded == EVRA alpha bitmap surfaces
    /// (winoracle-gpu, x64 == x86): only a D3DPOOL_SYSTEMMEM surface of
    /// D3DFMT_A8R8G8B8 (blended with its per-pixel alpha) or D3DFMT_X8R8G8B8
    /// (opaque) is taken; every other format (R5G6B5, X1R5G5B5, A1R5G5B5,
    /// A4R4G4B4) and every D3DPOOL_DEFAULT surface is E_INVALIDARG.
    u32 read_surface_bitmap(Marshaler& m, GuestAddr surface, EvrPicture& bmp, bool& per_pixel) {
        constexpr u32 kGetDesc = 12, kLock = 13, kUnlock = 14, kReadOnly = 0x10;
        constexpr u32 kA8R8G8B8 = 21, kX8R8G8B8 = 22, kPoolSystemMem = 2;
        if (surface == 0) return E_POINTER_HR;
        Tmp t(m_rt, 48);
        if (!t.at) return E_OUTOFMEMORY_HR;
        for (u32 i = 0; i < 48; i += 4) (void)m.write_u32(t.at + i, 0);
        if (const u32 hr = vcall(m_rt, m, surface, kGetDesc, {t.at}); failed(hr)) return hr;
        // D3DSURFACE_DESC: Format 0, Type 4, Usage 8, Pool 12, ..., Width 24, Height 28.
        const u32 format = m.read_u32(t.at).value_or(0);
        const u32 pool = m.read_u32(t.at + 12).value_or(0);
        const i32 w = static_cast<i32>(m.read_u32(t.at + 24).value_or(0));
        const i32 h = static_cast<i32>(m.read_u32(t.at + 28).value_or(0));
        if ((format != kA8R8G8B8 && format != kX8R8G8B8) || pool != kPoolSystemMem || w <= 0 || h <= 0)
            return E_INVALIDARG_HR;
        const GuestAddr lr = t.at + 32;  // D3DLOCKED_RECT {INT Pitch; void* pBits}
        if (const u32 hr = vcall(m_rt, m, surface, kLock, {lr, 0, kReadOnly}); failed(hr)) return hr;
        const i32 pitch = static_cast<i32>(m.read_u32(lr).value_or(0));
        const GuestAddr bits = static_cast<GuestAddr>(m.read_ptr(lr + (m.cpu_is_64bit() ? 8 : 4)).value_or(0));
        u32 hr = S_OK_HR;
        if (bits == 0 || pitch < w * 4) {
            hr = E_POINTER_HR;
        } else {
            bmp.w = w;
            bmp.h = h;
            bmp.px.assign(static_cast<usize>(w) * static_cast<usize>(h) * 4, 0);
            for (i32 y = 0; y < h && hr == S_OK_HR; ++y)
                if (m.memory()
                        .read_bytes(bits + static_cast<GuestAddr>(y) * static_cast<GuestAddr>(pitch),
                                    reinterpret_cast<Byte*>(bmp.px.data() + static_cast<usize>(y) * static_cast<usize>(w) * 4),
                                    static_cast<usize>(w) * 4)
                        .is_err())
                    hr = E_POINTER_HR;
        }
        (void)vcall(m_rt, m, surface, kUnlock, {});
        per_pixel = format == kA8R8G8B8;
        return hr;
    }
    /// Applies the flagged members of @p a to @p to (Learn
    /// MFVideoAlphaBitmapParams: rcSrc inside the bitmap, nrcDest a valid
    /// normalized rectangle, fAlpha 0..1, dwFilterMode a D3DTEXTUREFILTERTYPE).
    static u32 merge(AlphaParams& to, const AlphaParams& a, i32 bw, i32 bh) {
        if ((a.flags & kAbSrcRect) != 0) {
            if (a.src.l < 0 || a.src.t < 0 || a.src.r > bw || a.src.b > bh || a.src.empty()) return E_INVALIDARG_HR;
            to.src = a.src;
        }
        if ((a.flags & kAbDestRect) != 0) {
            if (!valid_nrect(a.dst)) return E_INVALIDARG_HR;
            to.dst = a.dst;
        }
        if ((a.flags & kAbAlpha) != 0) {
            if (!(a.alpha >= 0.0f && a.alpha <= 1.0f)) return E_INVALIDARG_HR;
            to.alpha = a.alpha;
        }
        if ((a.flags & kAbFilterMode) != 0) {
            if (a.filter < kD3DTEXF_POINT || a.filter > kD3DTEXF_LAST) return E_INVALIDARG_HR;
            to.filter = a.filter;
        }
        if ((a.flags & kAbSrcColorKey) != 0) {
            to.key = a.key;
            to.flags |= kAbSrcColorKey;
        }
        return S_OK_HR;
    }

    static EvrMixerTransform::Hooks make_hooks(const std::shared_ptr<EvrCore>& core, EvrMixerObject* self) {
        EvrMixerTransform::Hooks h;
        std::weak_ptr<EvrCore> wc = core;
        h.stream = [wc](u32 id, bool added) {
            auto c = wc.lock();
            if (!c) return;
            std::lock_guard<std::mutex> lock(c->mu);
            if (added) c->streams[id] = EvrCore::Stream{};
            else c->streams.erase(id);
        };
        h.compose = [wc](EvrMixPicture& ref, const std::map<u32, EvrMixPicture>& subs) {
            auto c = wc.lock();
            if (!c) return;
            std::lock_guard<std::mutex> lock(c->mu);
            apply_video_processing(*c, ref.px, ref.w, ref.h, ref.interlaced, ref.bottom_first);  // the reference stream
            std::vector<std::pair<u32, u32>> order;  // z, id
            for (const auto& [id, pic] : subs)
                if (auto it = c->streams.find(id); it != c->streams.end()) order.emplace_back(it->second.z, id);
            std::sort(order.begin(), order.end());
            for (const auto& [z, id] : order) {
                (void)z;
                const EvrMixPicture& p = subs.at(id);
                blend_into(ref.px, ref.w, ref.h, p.px.data(), p.w, p.h, EvrRect{0, 0, p.w, p.h}, c->streams[id].out,
                           1.0f, true, false, 0);
            }
            if (c->bitmap_set && c->bitmap.valid()) {
                const AlphaParams& a = c->bitmap_params;
                blend_into(ref.px, ref.w, ref.h, c->bitmap.px.data(), c->bitmap.w, c->bitmap.h, a.src, a.dst, a.alpha,
                           c->bitmap_per_pixel, (a.flags & kAbSrcColorKey) != 0, a.key);
            }
        };
        // VIDEO_ZOOM_RECT on the mixer's store (Learn: the presenter's source
        // rectangle, MFVideoNormalizedRect).
        h.zoom = [self](float (&r)[4]) -> bool {
            const auto items = self->attrs.items();
            const auto* z = find(items, VIDEO_ZOOM_RECT);
            if (!z || z->vt != kVtBlob || z->blob.size() != 16) return false;
            std::memcpy(r, z->blob.data(), 16);
            return true;
        };
        // GetAttributes: the mixer's own IMFAttributes (unrecorded choice:
        // the store the mixer answers QueryInterface(IID_IMFAttributes) with).
        h.attributes = [self](Marshaler& m, GuestAddr out) -> u32 {
            const GuestAddr cell = self->m_rt.table.cell_for(m, self->shared_from_this(), MfIface::Attributes);
            if (cell == 0) return E_OUTOFMEMORY_HR;
            self->m_rt.add_ref(m, cell);
            return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        return h;
    }
    GuestAddr own_manager(Marshaler& m) {
        std::lock_guard<std::mutex> lock(m_plug_mu);
        if (m_own_manager == 0) m_own_manager = mf_dxva2_new_manager_cell(m_mgr, m);
        return m_own_manager;
    }
    /// IMFTopologyServiceLookupClient::InitServicePointers: the default
    /// mixer looks up (GLOBAL, 0) MR_VIDEO_RENDER_SERVICE IMediaEventSink,
    /// one object, a failure kept as "not available" ("inner
    /// InitServicePointers 00000000"). Recorded == EVR rate probe "trusted
    /// pair": the EVR asks the presenter for each render-service lookup a
    /// mixer makes, and the default mixer's InitServicePointers (wrapped by
    /// a probe mixer) makes exactly one, for IMediaEventSink (the four
    /// LookupService rows of "plugins mixer" are the probe mixer's own).
    u32 init_services(Marshaler& m, GuestAddr lookup) {
        if (lookup == 0) return E_POINTER_HR;
        release_services(m);
        struct Want {
            MfGuid svc, iid;
            GuestAddr* slot;
        };
        GuestAddr sink = 0, pres = 0, dm = 0, clock = 0;
        const Want wants[1] = {{MR_VIDEO_RENDER_SERVICE, IID_IMediaEventSink, &sink}};
        Tmp t(m_rt, 48);
        if (!t.at) return E_OUTOFMEMORY_HR;
        for (const Want& w : wants) {
            (void)MfAttributeStore::write_guid(m, t.at, w.svc);
            (void)MfAttributeStore::write_guid(m, t.at + 16, w.iid);
            (void)m.write_ptr(t.at + 32, 0);
            (void)m.write_u32(t.at + 40, 1);
            // LookupService(Type, dwIndex, guidService, riid, ppvObjects, pnObjects)
            const u32 hr = vcall(m_rt, m, lookup, 3, {kMF_SERVICE_LOOKUP_GLOBAL, 0, t.at, t.at + 16, t.at + 32, t.at + 40});
            if (!failed(hr)) *w.slot = static_cast<GuestAddr>(m.read_ptr(t.at + 32).value_or(0));
        }
        std::lock_guard<std::mutex> lock(m_plug_mu);
        m_event_sink = sink;
        m_presenter = pres;
        m_lookup_manager = dm;
        m_clock = clock;
        return S_OK_HR;
    }
    void release_services(Marshaler& m) {
        GuestAddr drop[4];
        {
            std::lock_guard<std::mutex> lock(m_plug_mu);
            drop[0] = m_event_sink;
            drop[1] = m_presenter;
            drop[2] = m_lookup_manager;
            drop[3] = m_clock;
            m_event_sink = m_presenter = m_lookup_manager = m_clock = 0;
        }
        for (GuestAddr p : drop) (void)m_rt.release(m, p);
    }
    MfPlatManager& m_mgr;
    std::shared_ptr<EvrCore> m_core;
    EvrMixerTransform m_xform;
    std::mutex m_plug_mu;
    GuestAddr m_own_manager{0};     ///< one reference
    GuestAddr m_event_sink{0}, m_presenter{0}, m_lookup_manager{0}, m_clock{0};  ///< InitServicePointers, one reference each
};

// ---------------------------------------------------------------------------
// Default presenter
// ---------------------------------------------------------------------------

class EvrPresenterObject final : public MfObject, public std::enable_shared_from_this<EvrPresenterObject> {
public:
    static constexpr MfKind kKind = MfKind::EvrPresenter;
    EvrPresenterObject(MfPlatManager& mgr, std::shared_ptr<EvrCore> core)
        : m_mgr(mgr), m_rt(mgr.runtime()), m_core(std::move(core)), m_engine(mgr, make_hooks(m_core)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    /// Recorded "default presenter interfaces: IID_IMFVideoDeviceID
    /// IID_IMFTopologyServiceLookupClient IID_IMFGetService
    /// IID_IMFVideoPositionMapper IID_IMFQualityAdvise IID_IMFVideoPresenter
    /// IID_IMFClockStateSink IID_IMFVideoDisplayControl IID_IMFRateSupport
    /// IID_IDirect3DDeviceManager9" (no IMFAttributes, IMarshal, IMFShutdown).
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        if (iid == IID_IMFVideoPresenter || iid == IID_IMFClockStateSink) return MfIface::VideoPresenter;
        if (iid == IID_IMFVideoDisplayControl) return MfIface::VideoDisplayControl;
        if (iid == IID_IMFVideoDeviceID) return MfIface::VideoDeviceID;
        if (iid == IID_IMFGetService) return MfIface::GetService;
        if (iid == IID_IMFTopologyServiceLookupClient) return MfIface::TopologyServiceLookupClient;
        if (iid == IID_IMFVideoPositionMapper) return MfIface::VideoPositionMapper;
        if (iid == IID_IMFQualityAdvise) return MfIface::QualityAdvise;
        if (iid == IID_IMFRateSupport) return MfIface::RateSupport;
        // Recorded "trusted default presenter QI IEVRTrustedVideoPlugin -> 00000000".
        if (iid == kIidEvrTrustedVideoPlugin) return MfIface::EvrTrustedVideoPlugin;
        return std::nullopt;
    }
    /// IDirect3DDeviceManager9: the presenter IS its device manager (one
    /// COM identity: the value the topology loader stores, recorded "ids
    /// full node 5 {b8aa3129-...} value interfaces: IID_IMFVideoDeviceID ...
    /// IID_IDirect3DDeviceManager9"); the manager (and with it the device)
    /// is made on this first request and its calls go to the engine's
    /// manager object.
    [[nodiscard]] std::optional<u32> query_forward(Marshaler& m, const MfGuid& iid, GuestAddr riid,
                                                   GuestAddr out) override {
        (void)riid;
        if (iid != IID_IDirect3DDeviceManager9) return std::nullopt;
        if (out == 0) return E_POINTER_HR;
        (void)m.write_ptr(out, 0);
        if (m_engine.manager_cell(m) == 0) return E_OUTOFMEMORY_HR;
        const GuestAddr cell = m_rt.table.cell_for(m, shared_from_this(), MfIface::D3D9DeviceManager);
        if (cell == 0) return E_OUTOFMEMORY_HR;
        m_rt.add_ref(m, cell);
        return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
    }
    void on_final_release(Marshaler& m) override { m_engine.release_all(m); }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        switch (iface) {
            case MfIface::VideoDisplayControl: return call_display(slot, m);
            case MfIface::VideoPresenter: return call_presenter(slot, m);
            case MfIface::VideoDeviceID: {
                if (slot != 3) return E_NOTIMPL_HR;
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_HR;
                // Recorded "presenter GetDeviceID -> 00000000 IID_IDirect3DDevice9".
                return MfAttributeStore::write_guid(m, p, kIID_IDirect3DDevice9) ? S_OK_HR : E_POINTER_HR;
            }
            case MfIface::GetService: {
                if (slot != 3) return E_NOTIMPL_HR;
                MfGuid svc{}, iid{};
                if (!MfAttributeStore::read_guid(m, m.arg_ptr(1), svc) || !MfAttributeStore::read_guid(m, m.arg_ptr(2), iid))
                    return E_POINTER_HR;
                return get_service(m, svc, iid, m.arg_ptr(3));
            }
            case MfIface::TopologyServiceLookupClient:
                if (slot == 3) {
                    m_engine.set_owner(weak_from_this());
                    return m_engine.init_services(m, m.arg_ptr(1));
                }
                if (slot == 4) {
                    m_engine.release_services(m);
                    return S_OK_HR;
                }
                return E_NOTIMPL_HR;
            case MfIface::VideoPositionMapper: return slot == 3 ? map_position(*m_core, m) : E_NOTIMPL_HR;
            case MfIface::D3D9DeviceManager: {
                auto mgr = m_rt.table.find_as<MfD3D9DeviceManagerObject>(m_engine.manager_cell(m));
                return mgr ? mgr->call(iface, slot, m) : E_OUTOFMEMORY_HR;
            }
            case MfIface::QualityAdvise: return evr_plugin_quality(slot, m);
            case MfIface::RateSupport: return evr_rate_support(*m_core, slot, m, true);
            // Recorded "trusted default presenter": not in trusted video
            // mode, can constrict (S_OK TRUE), NULL out E_POINTER.
            case MfIface::EvrTrustedVideoPlugin: return evr_trusted_plugin(slot, m, false, S_OK_HR);
            default: return E_NOTIMPL_HR;
        }
    }
    /// IMFGetService on the presenter (Learn "How to Write an EVR
    /// Presenter", GetService): MR_VIDEO_RENDER_SERVICE answers the
    /// presenter's interfaces and its device manager (recorded: the EVR asks
    /// "GetService(MR_VIDEO_RENDER_SERVICE,IID_IDirect3DDeviceManager9)" at
    /// InitializeRenderer); MR_VIDEO_ACCELERATION_SERVICE answers the device
    /// manager (recorded "default presenter MR_VIDEO_ACCELERATION_SERVICE
    /// IDirect3DDeviceManager9 -> 00000000").
    u32 get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out) {
        if (out != 0) (void)m.write_ptr(out, 0);
        if (svc != MR_VIDEO_RENDER_SERVICE && svc != MR_VIDEO_ACCELERATION_SERVICE) return kMF_E_UNSUPPORTED_SERVICE;
        if (iid == IID_IDirect3DDeviceManager9) {
            if (out == 0) return E_POINTER_HR;
            if (m_engine.manager_cell(m) == 0) return E_OUTOFMEMORY_HR;
            const GuestAddr cell = m_rt.table.cell_for(m, shared_from_this(), MfIface::D3D9DeviceManager);
            if (cell == 0) return E_OUTOFMEMORY_HR;
            m_rt.add_ref(m, cell);
            return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        if (svc == MR_VIDEO_ACCELERATION_SERVICE) return E_NOINTERFACE_HR;
        const auto want = query(iid);
        if (!want) return E_NOINTERFACE_HR;
        if (out == 0) return E_POINTER_HR;
        const GuestAddr cell = m_rt.table.cell_for(m, shared_from_this(), *want);
        if (cell == 0) return E_OUTOFMEMORY_HR;
        m_rt.add_ref(m, cell);
        return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
    }

private:
    static EvrPresentEngine::Hooks make_hooks(const std::shared_ptr<EvrCore>& core) {
        EvrPresentEngine::Hooks h;
        std::weak_ptr<EvrCore> wc = core;
        h.frame = [wc](EvrMixPicture&& pic, i64 time, bool zoomed) {
            auto c = wc.lock();
            if (!c) return;
            {
                std::lock_guard<std::mutex> lock(c->mu);
                if (c->shutdown) return;
                c->frame = EvrPicture{std::move(pic.px), pic.w, pic.h, time, zoomed};
                c->image = true;
            }
            c->present();
        };
        h.typed = [wc](i32 w, i32 h, u32 par_n, u32 par_d) {
            auto c = wc.lock();
            if (!c) return;
            std::lock_guard<std::mutex> lock(c->mu);
            c->typed = w > 0 && h > 0;
            c->native_w = w;
            c->native_h = h;
            c->par_n = par_n ? par_n : 1;
            c->par_d = par_d ? par_d : 1;
        };
        h.running = [wc]() {
            auto c = wc.lock();
            if (!c) return false;
            std::lock_guard<std::mutex> lock(c->mu);
            return c->clock == EvrCore::Clock::Running;
        };
        h.scrubbing = [wc]() {
            auto c = wc.lock();
            if (!c) return false;
            std::lock_guard<std::mutex> lock(c->mu);
            return c->presenter_rate == 0.0f;
        };
        h.taken = [wc](Marshaler& m) {
            auto c = wc.lock();
            if (!c) return;
            std::function<void(Marshaler&)> f;
            {
                std::lock_guard<std::mutex> lock(c->mu);
                f = c->mixer_output;
            }
            if (f) f(m);
        };
        return h;
    }

    u64 call_presenter(u32 slot, Marshaler& m) {
        EvrCore& c = *m_core;
        switch (slot) {
            case 3: case 4: case 5: case 6: case 7: {
                // IMFClockStateSink: recorded "default presenter OnClockStart
                // uninitialized -> 00000000".
                {
                    std::lock_guard<std::mutex> lock(c.mu);
                    if (slot == 3 || slot == 6) c.clock = EvrCore::Clock::Running;
                    else if (slot == 4) c.clock = EvrCore::Clock::Stopped;
                    else if (slot == 5) c.clock = EvrCore::Clock::Paused;
                    else if (slot == 7) c.presenter_rate = m.arg_f32(m.cpu_is_64bit() ? 2 : 3);
                }
                // Learn "Frame Stepping": the clock stopping cancels a step;
                // the scheduled frames are dropped.
                if (slot == 4) m_engine.clock_stopped(m);
                // Learn: on start the presenter processes what the mixer holds.
                if (slot == 3 || slot == 6) m_engine.clock_started(m);
                return S_OK_HR;
            }
            case 8: {  // ProcessMessage(MFVP_MESSAGE_TYPE, ULONG_PTR)
                const u32 type = static_cast<u32>(m.arg(1));
                std::function<void(Marshaler&, u32)> own_step;
                std::function<void()> own_cancel_step;
                {
                    std::lock_guard<std::mutex> lock(c.mu);
                    // Recorded == EVRF frame step "ProcessMessage(STEP(1))
                    // after session Shutdown -> c00d3e85".
                    if (c.shutdown) return kMF_E_SHUTDOWN;
                    own_step = c.own_step;
                    own_cancel_step = c.own_cancel_step;
                }
                switch (type) {
                    case kVpFlush: {
                        m_engine.flush(m);
                        std::lock_guard<std::mutex> lock(c.mu);
                        c.image = false;
                        return S_OK_HR;
                    }
                    case kVpEndOfStream: {
                        {
                            std::lock_guard<std::mutex> lock(c.mu);
                            c.image = false;
                        }
                        return m_engine.end_of_stream(m);
                    }
                    case kVpInvalidateType:
                        // Learn "Negotiating Formats" (a mixer from
                        // InitServicePointers; the EVR sink's own feed until
                        // it hosts plug-ins by COM, step 1c).
                        if (m_engine.has_mixer()) return m_engine.renegotiate(m);
                        return S_OK_HR;
                    case kVpProcessInput:
                        if (m_engine.has_mixer()) return m_engine.process_input_notify(m);
                        return S_OK_HR;
                    case kVpBeginStreaming:
                    case kVpEndStreaming:
                        // Recorded "default presenter ProcessMessage(BEGINSTREAMING)
                        // uninitialized -> 00000000"; the EVR's own mixer
                        // feeds this presenter directly.
                        return S_OK_HR;
                    case kVpStep:
                        // Learn: the lower DWORD of ulParam is the number of
                        // frames to step. On the EVR's own feed (no mixer
                        // given by InitServicePointers) the reference stream
                        // sink steps.
                        if (!m_engine.has_mixer() && own_step) {
                            own_step(m, static_cast<u32>(m.arg(2) & 0xFFFFFFFFull));
                            return S_OK_HR;
                        }
                        return m_engine.step(m, static_cast<u32>(m.arg(2) & 0xFFFFFFFFull));
                    case kVpCancelStep:
                        if (!m_engine.has_mixer() && own_cancel_step) {
                            own_cancel_step();
                            return S_OK_HR;
                        }
                        m_engine.cancel_step(m);
                        return S_OK_HR;
                    default: return E_INVALIDARG_HR;
                }
            }
            case 9: {  // GetCurrentMediaType(IMFVideoMediaType**)
                const GuestAddr out = m.arg_ptr(1);
                if (out == 0) return E_POINTER_HR;
                i32 w = 0, h = 0;
                {
                    std::lock_guard<std::mutex> lock(c.mu);
                    // Recorded "default presenter GetCurrentMediaType before -> c00d36b6".
                    if (!c.typed) return kMF_E_NOT_INITIALIZED;
                    w = c.native_w;
                    h = c.native_h;
                }
                // The mixer's output: RGB32 at the reference stream's size
                // (recorded == EVR plugins "mixer output types
                // MFVideoFormat_RGB32(176x144),...").
                auto t = std::make_shared<MfVideoMediaTypeObject>(m_rt);
                const GuestAddr cell = m_rt.table.create(m, t, MfIface::VideoMediaType);
                if (cell == 0) return E_OUTOFMEMORY_HR;
                t->attrs.set_guid(m, MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
                t->attrs.set_guid(m, MF_MT_SUBTYPE, mfguid::MFVideoFormat_RGB32);
                t->attrs.set_u64(m, mfguid::MF_MT_FRAME_SIZE, (static_cast<u64>(w) << 32) | static_cast<u32>(h));
                t->attrs.set_u32(m, mfguid::MF_MT_DEFAULT_STRIDE, static_cast<u32>(w * 4));
                t->attrs.set_u32(m, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
                t->attrs.set_u32(m, mfguid::MF_MT_INTERLACE_MODE, 2);  // MFVideoInterlace_Progressive
                if (m.write_ptr(out, cell).is_err()) {
                    (void)m_rt.table.release(m, cell);
                    return E_POINTER_HR;
                }
                return S_OK_HR;
            }
            default: return E_NOTIMPL_HR;
        }
    }

    u64 call_display(u32 slot, Marshaler& m) {
        EvrCore& c = *m_core;
        switch (slot) {
            case 3: {  // GetNativeVideoSize(SIZE*, SIZE*)
                const GuestAddr ps = m.arg_ptr(1), pa = m.arg_ptr(2);
                std::lock_guard<std::mutex> lock(c.mu);
                if (c.shutdown) return kMF_E_SHUTDOWN;  // recorded "after Shutdown -> c00d3e85 -1x-1 ar -1x-1"
                if (ps == 0 && pa == 0) return E_POINTER_HR;
                i32 w = 0, h = 0, ax = 0, ay = 0;
                if (c.typed) {
                    w = c.native_w;
                    h = c.native_h;
                    // The picture aspect ratio reduced (recorded "176x144 ar 11x9").
                    const u64 pw = static_cast<u64>(w) * c.par_n, ph = static_cast<u64>(h) * c.par_d;
                    const u32 g = gcd(static_cast<u32>(pw), static_cast<u32>(ph));
                    ax = g ? static_cast<i32>(pw / g) : 0;
                    ay = g ? static_cast<i32>(ph / g) : 0;
                }
                if (ps && !write_size(m, ps, w, h)) return E_POINTER_HR;
                if (pa && !write_size(m, pa, ax, ay)) return E_POINTER_HR;
                return S_OK_HR;
            }
            case 4: {  // GetIdealVideoSize(SIZE*, SIZE*); recorded "min 1x1 max 1978x1018" (the display)
                const GuestAddr pmin = m.arg_ptr(1), pmax = m.arg_ptr(2);
                if (pmin == 0 && pmax == 0) return E_POINTER_HR;
                i32 dw = 0, dh = 0;
                if (!m_rt.services.display_size || !m_rt.services.display_size(dw, dh)) dw = dh = 0;
                if (pmin && !write_size(m, pmin, 1, 1)) return E_POINTER_HR;
                if (pmax && !write_size(m, pmax, dw, dh)) return E_POINTER_HR;
                return S_OK_HR;
            }
            case 5: {  // SetVideoPosition(const MFVideoNormalizedRect*, const LPRECT)
                const GuestAddr ps = m.arg_ptr(1), pd = m.arg_ptr(2);
                if (ps == 0 && pd == 0) return E_POINTER_HR;  // recorded "(NULL, NULL) -> 80004003"
                EvrNormRect s;
                EvrRect d;
                if (ps && !read_nrect(m, ps, s)) return E_POINTER_HR;
                if (pd && !read_rect(m, pd, d)) return E_POINTER_HR;
                // Recorded "inverted src / src beyond 1 / inverted dst -> 80070057".
                if (ps && !valid_nrect(s)) return E_INVALIDARG_HR;
                if (pd && (d.r < d.l || d.b < d.t)) return E_INVALIDARG_HR;
                {
                    std::lock_guard<std::mutex> lock(c.mu);
                    if (ps) c.src = s;  // recorded "NULL src keeps the old one"
                    if (pd) {
                        c.dest = d;
                        c.dest_set = true;
                    }
                }
                // Learn VIDEO_ZOOM_RECT: the source rectangle goes to the mixer.
                if (ps) {
                    const float z[4] = {s.l, s.t, s.r, s.b};
                    m_engine.set_zoom(m, z);
                }
                c.present();
                return S_OK_HR;
            }
            case 6: {  // GetVideoPosition(MFVideoNormalizedRect*, LPRECT)
                const GuestAddr ps = m.arg_ptr(1), pd = m.arg_ptr(2);
                if (ps == 0 || pd == 0) return E_POINTER_HR;
                std::lock_guard<std::mutex> lock(c.mu);
                // Recorded "evr session ready GetVideoPosition dst
                // 0,0,320,249": the client rectangle until one is set.
                if (!write_nrect(m, ps, c.src) || !write_rect(m, pd, c.dest_locked())) return E_POINTER_HR;
                return S_OK_HR;
            }
            case 7: {  // SetAspectRatioMode(DWORD); recorded "8 / 0x20 -> 80070057"
                const u32 v = static_cast<u32>(m.arg(1));
                if ((v & ~mfsession::kMFVideoARMode_Mask) != 0) return E_INVALIDARG_HR;
                {
                    std::lock_guard<std::mutex> lock(c.mu);
                    c.ar_mode = v;
                }
                c.present();
                return S_OK_HR;
            }
            case 8: {  // GetAspectRatioMode(DWORD*)
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_HR;
                std::lock_guard<std::mutex> lock(c.mu);
                return m.write_u32(p, c.ar_mode).is_ok() ? S_OK_HR : E_POINTER_HR;
            }
            case 9: return set_window(m, static_cast<u64>(m.arg(1)));
            case 10: {  // GetVideoWindow(HWND*); recorded "window gone ... other": the handle as set
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_HR;
                std::lock_guard<std::mutex> lock(c.mu);
                return m.write_ptr(p, static_cast<GuestAddr>(c.hwnd)).is_ok() ? S_OK_HR : E_POINTER_HR;
            }
            case 11: {  // RepaintVideo
                {
                    std::lock_guard<std::mutex> lock(c.mu);
                    if (c.shutdown) return kMF_E_SHUTDOWN;  // recorded "RepaintVideo after Shutdown -> c00d3e85"
                    c.poll_window_locked();
                    // Recorded MF_E_INVALIDREQUEST until a frame was presented
                    // ("RepaintVideo -> c00d36b2", also with the clock
                    // running and no frame mixed: "after a frame RepaintVideo
                    // -> c00d36b2"), S_OK once the window's size changed
                    // ("RepaintVideo after resize / paused / after
                    // DestroyWindow -> 00000000") or a frame was shown.
                    if (!c.presented && !c.resized) return kMF_E_INVALIDREQUEST;
                    if (c.frame.valid()) c.image = true;  // recorded "RepaintVideo ended" then a current image
                }
                c.present();
                return S_OK_HR;
            }
            case 12: return current_image(m);
            case 13: {  // SetBorderColor(COLORREF): stored as given (recorded "0xff000000 -> 0")
                {
                    std::lock_guard<std::mutex> lock(c.mu);
                    c.border = static_cast<u32>(m.arg(1));
                }
                c.present();
                return S_OK_HR;
            }
            case 14: {  // GetBorderColor(COLORREF*)
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_HR;
                std::lock_guard<std::mutex> lock(c.mu);
                return m.write_u32(p, c.border).is_ok() ? S_OK_HR : E_POINTER_HR;
            }
            case 15: {  // SetRenderingPrefs(DWORD); recorded DoNotRenderBorder / 0x80 / 0 -> 0
                const u32 v = static_cast<u32>(m.arg(1));
                if ((v & ~kRenderPrefsMask) != 0) return E_INVALIDARG_HR;  // Learn MFVideoRenderPrefs
                {
                    std::lock_guard<std::mutex> lock(c.mu);
                    c.prefs = v;
                }
                c.present();
                return S_OK_HR;
            }
            case 16: {  // GetRenderingPrefs(DWORD*)
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_HR;
                std::lock_guard<std::mutex> lock(c.mu);
                return m.write_u32(p, c.prefs).is_ok() ? S_OK_HR : E_POINTER_HR;
            }
            case 17: {  // SetFullscreen(BOOL): recorded TRUE / FALSE -> 0
                // Learn: full-screen rendering is deprecated for the EVR; the
                // flag is kept and reported, the video stays in its window.
                std::lock_guard<std::mutex> lock(c.mu);
                c.fullscreen = static_cast<u32>(m.arg(1));
                return S_OK_HR;
            }
            case 18: {  // GetFullscreen(BOOL*)
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_HR;
                std::lock_guard<std::mutex> lock(c.mu);
                return m.write_u32(p, c.fullscreen ? 1u : 0u).is_ok() ? S_OK_HR : E_POINTER_HR;
            }
            default: return E_NOTIMPL_HR;
        }
    }

public:
    /// IMFVideoDisplayControl::SetVideoWindow: recorded "(not a window) ->
    /// 80070057", "(probe) again -> 0".
    u32 set_window(Marshaler& m, u64 hwnd) {
        (void)m;
        EvrCore& c = *m_core;
        i32 w = 0, h = 0;
        if (!hwnd || !m_rt.services.client_size || !m_rt.services.client_size(hwnd, w, h)) return E_INVALIDARG_HR;
        u64 old = 0;
        {
            std::lock_guard<std::mutex> lock(c.mu);
            if (c.hwnd != hwnd) {
                old = c.shown ? c.hwnd : 0;
                c.shown = false;
                c.resized = false;
            }
            c.hwnd = hwnd;
            c.win_w = w;
            c.win_h = h;
        }
        if (old && m_rt.services.hide_video) m_rt.services.hide_video(old);
        c.present();
        return S_OK_HR;
    }

private:
    /// GetCurrentImage(BITMAPINFOHEADER*, BYTE**, DWORD*, LONGLONG*).
    u32 current_image(Marshaler& m) {
        const GuestAddr pbih = m.arg_ptr(1), pdib = m.arg_ptr(2), pcb = m.arg_ptr(3), pts = m.arg_ptr(4);
        if (pbih == 0 || pdib == 0 || pcb == 0) return E_POINTER_HR;
        // Recorded "GetCurrentImage(biSize 0) -> 80070057" before the frame check.
        if (m.read_u32(pbih).value_or(0) < kBihSize) return E_INVALIDARG_HR;
        EvrCore& c = *m_core;
        std::vector<u8> rgba;
        i32 w = 0, h = 0;
        i64 ts = 0;
        {
            std::lock_guard<std::mutex> lock(c.mu);
            if (c.shutdown) return kMF_E_SHUTDOWN;
            // Recorded "GetCurrentImage -> c00d36b2 ... cb 3435973836 ts -7":
            // nothing written without a frame.
            if (!c.image || !c.frame.valid()) return kMF_E_INVALIDREQUEST;
            EvrRect d;
            if (!c.compose_locked(rgba, w, h, d)) {
                // No destination: the picture at its own size.
                const EvrRect own{0, 0, c.frame.w, c.frame.h};
                const EvrLayout lay = evr_layout(c.frame.w, c.frame.h, 1, 1, c.src, own, mfsession::kMFVideoARMode_None);
                evr_compose(c.frame.px.data(), c.frame.w, c.frame.h, c.frame.w * 4, c.frame.zoomed ? EvrNormRect{} : c.src,
                            lay, c.border, rgba, w, h);
            }
            ts = c.frame.time;
        }
        // A bottom-up 32 bpp BI_RGB DIB of the destination (recorded "paused
        // GetCurrentImage -> 00000000 320x249 bits 32 comp 0 image 318720 cb
        // 318720 ts set").
        const u32 bytes = static_cast<u32>(w) * static_cast<u32>(h) * 4;
        std::vector<u8> dib(bytes);
        for (i32 y = 0; y < h; ++y) {
            const u8* s = rgba.data() + static_cast<usize>(h - 1 - y) * static_cast<usize>(w) * 4;
            u8* d = dib.data() + static_cast<usize>(y) * static_cast<usize>(w) * 4;
            for (i32 x = 0; x < w; ++x) {
                d[x * 4 + 0] = s[x * 4 + 2];
                d[x * 4 + 1] = s[x * 4 + 1];
                d[x * 4 + 2] = s[x * 4 + 0];
                d[x * 4 + 3] = 0;
            }
        }
        const GuestAddr mem = m_rt.task_alloc(bytes ? bytes : 1);
        if (mem == 0) return E_OUTOFMEMORY_HR;
        if (bytes && m.memory().write_bytes(mem, dib.data(), bytes).is_err()) {
            m_rt.task_free(mem);
            return E_POINTER_HR;
        }
        u8 bih[kBihSize] = {};
        const u32 size = kBihSize;
        const u16 planes = 1, bits = 32;
        const u32 compression = 0;
        std::memcpy(bih, &size, 4);
        std::memcpy(bih + 4, &w, 4);
        std::memcpy(bih + 8, &h, 4);
        std::memcpy(bih + 12, &planes, 2);
        std::memcpy(bih + 14, &bits, 2);
        std::memcpy(bih + 16, &compression, 4);
        std::memcpy(bih + 20, &bytes, 4);
        if (m.memory().write_bytes(pbih, bih, kBihSize).is_err() || m.write_ptr(pdib, mem).is_err() ||
            m.write_u32(pcb, bytes).is_err()) {
            m_rt.task_free(mem);
            return E_POINTER_HR;
        }
        if (pts) (void)m.write_u64(pts, static_cast<u64>(ts));
        return S_OK_HR;
    }

    MfPlatManager& m_mgr;
    MfRuntime& m_rt;
    std::shared_ptr<EvrCore> m_core;
    EvrPresentEngine m_engine;
};

// ---------------------------------------------------------------------------
// Media sink
// ---------------------------------------------------------------------------

class EvrSinkObject final : public MfAttributeObject, public std::enable_shared_from_this<EvrSinkObject> {
public:
    static constexpr MfKind kKind = MfKind::EvrSink;
    explicit EvrSinkObject(MfPlatManager& mgr)
        : MfAttributeObject(mgr.runtime()), m_mgr(mgr), m_core(std::make_shared<EvrCore>(mgr)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override {
        return k == kKind || k == MfKind::MediaSink || MfAttributeObject::is_kind(k);
    }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        // Recorded "EVR sink QI yes: IMFMediaSink,IMFMediaEventGenerator,
        // IMFClockStateSink,IMFGetService,IMFMediaSinkPreroll,
        // IMFVideoRenderer,IMFQualityAdvise,IMFVideoPositionMapper,
        // IMFAttributes,IMFRateSupport"; == EVR quality and processor:
        // no IMFQualityAdvise2 / IMFQualityAdviseLimits.
        if (iid == IID_IMFMediaSink) return MfIface::MediaSink;
        if (iid == IID_IMFMediaEventGenerator) return MfIface::MediaEventGenerator;
        if (iid == IID_IMFClockStateSink) return MfIface::ClockStateSink;
        if (iid == IID_IMFGetService) return MfIface::GetService;
        if (iid == IID_IMFMediaSinkPreroll) return MfIface::MediaSinkPreroll;
        if (iid == IID_IMFVideoRenderer) return MfIface::VideoRenderer;
        if (iid == IID_IMFVideoPositionMapper) return MfIface::VideoPositionMapper;
        if (iid == IID_IMFRateSupport) return MfIface::RateSupport;
        if (iid == IID_IMFQualityAdvise) return MfIface::QualityAdvise;
        return MfAttributeObject::query(iid);
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override {
        (void)shutdown(m);
        MfAttributeObject::on_final_release(m);
    }
    /// The media sink's own event queue (MEQualityNotify, MEError: == EVR
    /// event sink), which the Media Session listens to.
    [[nodiscard]] std::shared_ptr<MfEventQueueObject> host_event_queue() const override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_shutdown ? nullptr : m_queue;
    }

    /// Makes stream 0 and, with a display device, the default mixer and
    /// presenter; sets @p hwnd as the video window when non-zero.
    u32 init(Marshaler& m, GuestAddr self, u64 hwnd);
    u32 shutdown(Marshaler& m);
    /// IMFGetService::GetService(svc, riid -> @p iid, out).
    u32 service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr riid, GuestAddr out);

private:
    struct StreamEntry {
        u32 id{0};
        std::shared_ptr<EvrStreamSink> obj;
        GuestAddr cell{0};  ///< one reference
    };
    [[nodiscard]] bool is_shut_down() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_shutdown;
    }
    u32 make_plugins(Marshaler& m);
    u32 add_stream(Marshaler& m, u32 id, GuestAddr type, GuestAddr out);
    u64 call_sink(u32 slot, Marshaler& m);
    u64 call_rate(u32 slot, Marshaler& m);
    u64 call_quality(u32 slot, Marshaler& m);
    u64 call_clock_sink(u32 slot, Marshaler& m);
    u32 get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out);
    u32 set_clock(Marshaler& m, GuestAddr clock);
    void clock_sink_add(Marshaler& m, GuestAddr clock, bool add);
    [[nodiscard]] std::vector<StreamEntry> streams_copy() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_streams;
    }

    MfPlatManager& m_mgr;
    std::shared_ptr<EvrCore> m_core;
    mutable std::mutex m_mutex;
    bool m_shutdown{false};
    GuestAddr m_self{0};
    std::vector<StreamEntry> m_streams;  ///< by id
    std::shared_ptr<EvrMixerObject> m_mixer;
    GuestAddr m_mixer_cell{0};          ///< one reference
    std::shared_ptr<EvrPresenterObject> m_presenter;
    GuestAddr m_presenter_cell{0};      ///< one reference
    std::shared_ptr<MfEventQueueObject> m_queue;
    GuestAddr m_queue_cell{0};          ///< one reference
    GuestAddr m_clock{0};               ///< one reference
    GuestAddr m_state_sink{0};
    std::shared_ptr<EvrEventSink> m_events;  ///< the IMediaEventSink the plug-ins look up
    GuestAddr m_events_cell{0};              ///< one reference
    std::shared_ptr<EvrPluginHost> m_host;
    u32 initialize_renderer(Marshaler& m, GuestAddr mixer, GuestAddr presenter);
    void make_host(Marshaler& m);
    /// Hosts the default mixer and presenter by COM when a Direct3D 9
    /// device can be made (services.d3d9).
    u32 host_default_pair(Marshaler& m);
    /// The default presenter runs hosted (with the default or a guest
    /// mixer): EvrCore::paired and the presenter's mixer_output hook.
    void own_presenter_hosted(bool on);
};

void EvrSinkObject::make_host(Marshaler& m) {
    m_events_cell = EvrEventSink::create(m_mgr, m, m_events);
    if (m_events_cell == 0) return;
    m_host = std::make_shared<EvrPluginHost>(m_mgr, m_events_cell, m_events);
    std::weak_ptr<EvrSinkObject> weak = shared_from_this();
    EvrEventSink::Hooks h;
    // == EVR event sink: the latencies and EC_ERRORABORT on the media sink,
    // EC_DISPLAY_CHANGED / EC_SCRUB_TIME on the reference stream.
    h.sink_event = [this, weak](Marshaler& mm, const EvrEventSink::Event& e) {
        auto self = weak.lock();
        if (!self) return;
        GuestAddr q = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_shutdown) return;
            q = m_queue_cell;
        }
        if (q) (void)EvrEventSink::queue(m_mgr, mm, q, e);
    };
    h.stream_event = [this, weak](Marshaler& mm, const EvrEventSink::Event& e) {
        auto self = weak.lock();
        if (!self) return;
        for (auto& st : streams_copy())
            if (st.id == 0) st.obj->raise(mm, e);
    };
    h.display_changed = [this, weak](Marshaler& mm) {
        if (auto self = weak.lock())
            if (m_host) m_host->display_changed(mm);
    };
    m_events->set_hooks(std::move(h));
    std::lock_guard<std::mutex> lock(m_core->mu);
    m_core->host = m_host;
    m_core->events = m_events;
}

u32 EvrSinkObject::initialize_renderer(Marshaler& m, GuestAddr mixer, GuestAddr presenter) {
    if (is_shut_down()) return kMF_E_SHUTDOWN;
    // Learn InitializeRenderer: MF_E_INVALIDREQUEST once a stream has a
    // media type or the clock is running or paused.
    {
        std::lock_guard<std::mutex> lock(m_core->mu);
        if (m_core->clock != EvrCore::Clock::Stopped) return kMF_E_INVALIDREQUEST;
    }
    for (auto& st : streams_copy())
        if (st.obj->typed()) return kMF_E_INVALIDREQUEST;
    // Recorded "InitializeRenderer(NULL, NULL) -> 0", "again -> 0": the
    // default plug-ins (made at creation when a display exists).
    if (const u32 hr = make_plugins(m); failed(hr)) return hr;
    if (presenter != 0 || mixer != 0) {
        // A guest on either side, the default plug-in on the other (Learn:
        // NULL = the default), all of them driven by COM.
        if (!m_host) return E_OUTOFMEMORY_HR;
        std::shared_ptr<EvrMixerObject> mx;
        GuestAddr clock = 0, pc = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            mx = m_mixer;
            clock = m_clock;
            pc = m_presenter_cell;
        }
        const GuestAddr xc = mixer ? mixer : (mx ? m_rt.table.cell_for(m, mx, MfIface::Transform) : 0);
        const GuestAddr vp = presenter ? presenter : pc;
        if (xc == 0 || vp == 0) return E_OUTOFMEMORY_HR;
        {
            std::lock_guard<std::mutex> lock(m_core->mu);
            m_core->default_pair = false;
        }
        // A guest mixer with the default presenter: the stream sinks keep
        // what the mixer does not accept as with the default pair (recorded
        // == EVR stream sink holders: a probe mixer around the default one).
        own_presenter_hosted(presenter == 0);
        if (const u32 hr = m_host->initialize(m, xc, vp, clock); failed(hr)) return hr;
    } else if (!m_core->hosts_default_pair()) {
        // Back to the default presenter (not recorded): the hosted one's
        // service pointers are released as at a replacement.
        if (m_host && m_host->active()) m_host->reset(m);
        if (const u32 hr = host_default_pair(m); failed(hr)) return hr;
    }
    bool has0 = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        has0 = !m_streams.empty() && m_streams.front().id == 0;
    }
    return has0 ? S_OK_HR : add_stream(m, 0, 0, 0);
}

u32 EvrSinkObject::make_plugins(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_presenter) return S_OK_HR;
    }
    // The default presenter draws on the display device (recorded == Sink
    // identity, no display: "MFCreateVideoPresenter(NULL, IDirect3DDevice9,
    // IMFVideoPresenter) -> 80070057", "GetStreamSinkCount -> 80070057").
    i32 w = 0, h = 0;
    if (!m_rt.services.present_video || !m_rt.services.display_size || !m_rt.services.display_size(w, h))
        return E_INVALIDARG_HR;
    auto mixer = std::make_shared<EvrMixerObject>(m_mgr, m_core);
    const GuestAddr mc = m_rt.table.create(m, mixer, MfIface::VideoMixerControl2);
    auto pres = std::make_shared<EvrPresenterObject>(m_mgr, m_core);
    const GuestAddr pc = m_rt.table.create(m, pres, MfIface::VideoPresenter);
    if (mc == 0 || pc == 0) {
        (void)m_rt.table.release(m, mc);
        (void)m_rt.table.release(m, pc);
        return E_OUTOFMEMORY_HR;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_mixer = mixer;
    m_mixer_cell = mc;
    m_presenter = pres;
    m_presenter_cell = pc;
    std::lock_guard<std::mutex> core_lock(m_core->mu);
    m_core->plugins = true;
    return S_OK_HR;
}

u32 EvrSinkObject::init(Marshaler& m, GuestAddr self, u64 hwnd) {
    m_self = self;
    Tmp t(m_rt, 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    if (const u32 h = m_mgr.events().create_queue(m, t.at); failed(h)) return h;
    m_queue_cell = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    m_queue = m_rt.table.find_as<MfEventQueueObject>(m_queue_cell);
    if (!m_queue) return E_OUTOFMEMORY_HR;
    make_host(m);
    if (failed(make_plugins(m))) return S_OK_HR;  // no display: the sink exists without plug-ins (== Sink identity)
    if (const u32 hr = add_stream(m, 0, 0, 0); failed(hr)) return hr;
    if (hwnd) (void)m_presenter->set_window(m, hwnd);
    return host_default_pair(m);
}

u32 EvrSinkObject::host_default_pair(Marshaler& m) {
    // The default presenter draws through a Direct3D 9 device (MfD3D9Bridge);
    // without one the EVR's own path presents.
    if (!m_rt.services.d3d9.create_device || !m_host) return S_OK_HR;
    std::shared_ptr<EvrMixerObject> mx;
    GuestAddr pc = 0, clock = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        mx = m_mixer;
        pc = m_presenter_cell;
        clock = m_clock;
    }
    if (!mx || pc == 0) return S_OK_HR;
    const GuestAddr xc = m_rt.table.cell_for(m, mx, MfIface::Transform);
    if (xc == 0) return E_OUTOFMEMORY_HR;
    if (const u32 hr = m_host->initialize(m, xc, pc, clock); failed(hr)) return hr;
    {
        std::lock_guard<std::mutex> lock(m_core->mu);
        m_core->default_pair = true;
    }
    own_presenter_hosted(true);
    return S_OK_HR;
}

void EvrSinkObject::own_presenter_hosted(bool on) {
    std::weak_ptr<EvrSinkObject> weak = weak_from_this();
    std::lock_guard<std::mutex> lock(m_core->mu);
    m_core->paired.store(on, std::memory_order_release);
    if (!on) {
        m_core->mixer_output = nullptr;
        return;
    }
    m_core->mixer_output = [weak](Marshaler& wm) {
        auto self = weak.lock();
        if (!self) return;
        for (auto& e : self->streams_copy())
            if (e.obj) e.obj->hand_on_kept(wm);
    };
}

u32 EvrSinkObject::add_stream(Marshaler& m, u32 id, GuestAddr type, GuestAddr out) {
    if (id >= kMaxStreams) return E_INVALIDARG_HR;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& s : m_streams)
            if (s.id == id) return kMF_E_STREAMSINK_EXISTS;  // recorded "AddStreamSink(1) twice -> c00d4a3c"
    }
    MfStreamSinkBase::Policy p;
    p.request_depth = kRequestDepth;
    p.abort_markers_on_flush = true;
    p.write_closest_null = false;  // recorded "closest unchanged"
    p.untyped_silent = true;
    p.started_before_requests = true;
    p.render_first_while_stopped = true;
    p.scrub_at_rate_zero = true;
    // A Start after NotifyPreroll asks only for what is not outstanding (the
    // preroll's requests are the only ones a stopped stream sink posts).
    p.start_keeps_credits = true;
    std::weak_ptr<EvrSinkObject> weak = weak_from_this();
    auto obj = std::make_shared<EvrStreamSink>(
        m_mgr, id, p, m_core, [weak](Marshaler& mm, const MfGuid& svc, const MfGuid& iid, GuestAddr riid, GuestAddr out) {
            auto self = weak.lock();
            return self ? self->service(mm, svc, iid, riid, out) : kMF_E_SHUTDOWN;
        });
    const GuestAddr cell = m_rt.table.create(m, obj, MfIface::StreamSink);
    if (cell == 0) return E_OUTOFMEMORY_HR;
    if (const u32 hr = obj->init(m, m_self, 0, {}); failed(hr)) {
        (void)m_rt.table.release(m, cell);
        return hr;
    }
    if (type) {
        if (const u32 hr = obj->set_type(m, type); failed(hr)) {
            obj->close(m);
            (void)m_rt.table.release(m, cell);
            return hr;
        }
    }
    GuestAddr clock = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        StreamEntry e{id, obj, cell};
        auto at = std::lower_bound(m_streams.begin(), m_streams.end(), id,
                                   [](const StreamEntry& a, u32 v) { return a.id < v; });
        m_streams.insert(at, e);
        clock = m_clock;
        if (clock) m_rt.add_ref(m, clock);
    }
    {
        std::lock_guard<std::mutex> lock(m_core->mu);
        EvrCore::Stream st;
        st.z = 0;
        m_core->streams[id] = st;
        if (id == 0) {
            std::weak_ptr<EvrStreamSink> ws = obj;
            m_core->own_step = [ws](Marshaler& mm, u32 frames) {
                if (auto sp = ws.lock()) sp->frame_step(mm, frames);
            };
            m_core->own_cancel_step = [ws]() {
                if (auto sp = ws.lock()) sp->cancel_frame_step();
            };
        }
    }
    if (clock) {
        obj->set_clock(m, clock);
        (void)m_rt.release(m, clock);
    }
    if (out) {
        m_rt.add_ref(m, cell);
        (void)m.write_ptr(out, cell);
    }
    return S_OK_HR;
}

u32 EvrSinkObject::shutdown(Marshaler& m) {
    std::vector<StreamEntry> streams;
    GuestAddr clock = 0, queue_cell = 0, mc = 0, pc = 0;
    std::shared_ptr<MfEventQueueObject> queue;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Recorded "EVR Shutdown twice -> 00000000".
        if (m_shutdown) return S_OK_HR;
        m_shutdown = true;
        streams.swap(m_streams);
        clock = m_clock;
        m_clock = 0;
        queue = m_queue;
        queue_cell = m_queue_cell;
        m_queue_cell = 0;
        mc = m_mixer_cell;
        pc = m_presenter_cell;
        m_mixer_cell = m_presenter_cell = 0;
    }
    u64 shown = 0;
    {
        std::lock_guard<std::mutex> lock(m_core->mu);
        m_core->shutdown = true;
        if (m_core->shown) shown = m_core->hwnd;
        m_core->shown = false;
    }
    if (shown && m_rt.services.hide_video) m_rt.services.hide_video(shown);
    // Recorded "events shutdown call: ProcessMessage(MFVP_MESSAGE_FLUSH),
    // QI IMFTopologyServiceLookupClient, ReleaseServicePointers".
    if (m_host) {
        std::vector<u32> ids;
        for (const auto& st : streams) ids.push_back(st.id);
        m_host->shutdown(m, ids);
    }
    if (m_events) m_events->detach();
    {
        std::lock_guard<std::mutex> lock(m_core->mu);
        m_core->host.reset();
    }
    (void)m_rt.release(m, m_events_cell);
    m_events_cell = 0;
    if (clock) clock_sink_add(m, clock, false);
    for (auto& s : streams) {
        s.obj->close(m);
        (void)m_rt.table.release(m, s.cell);
    }
    (void)m_rt.release(m, clock);
    if (queue) (void)queue->shutdown(m);
    (void)m_rt.release(m, queue_cell);
    (void)m_rt.table.release(m, mc);
    (void)m_rt.table.release(m, pc);
    return S_OK_HR;
}

void EvrSinkObject::clock_sink_add(Marshaler& m, GuestAddr clock, bool add) {
    if (!clock) return;
    GuestAddr ss = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state_sink == 0 && add) m_state_sink = m_rt.table.cell_for(m, shared_from_this(), MfIface::ClockStateSink);
        ss = m_state_sink;
        if (!add) m_state_sink = 0;
    }
    if (!ss) return;
    if (auto own = m_rt.table.find_as<MfPresentationClockObject>(clock)) {
        (void)(add ? own->host_add_sink(m, ss) : own->host_remove_sink(m, ss));
    } else {
        (void)vcall(m_rt, m, clock, add ? kAddClockStateSink : kRemoveClockStateSink, {ss});
    }
}

u32 EvrSinkObject::set_clock(Marshaler& m, GuestAddr clock) {
    GuestAddr old = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
        old = m_clock;
        m_clock = clock;
        if (clock) m_rt.add_ref(m, clock);
    }
    clock_sink_add(m, old, false);
    (void)m_rt.release(m, old);
    // Recorded "after SetPresentationClock stream events: none".
    for (auto& s : streams_copy()) s.obj->set_clock(m, clock);
    clock_sink_add(m, clock, true);
    // Recorded "set clock call: ReleaseServicePointers ... InitServicePointers".
    if (m_host && m_host->active()) m_host->set_clock(m, clock);
    return S_OK_HR;
}

u64 EvrSinkObject::call(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::MediaSink: return call_sink(slot, m);
        case MfIface::ClockStateSink: return call_clock_sink(slot, m);
        case MfIface::RateSupport: return call_rate(slot, m);
        case MfIface::QualityAdvise: return call_quality(slot, m);
        case MfIface::VideoPositionMapper: return slot == 3 ? map_position(*m_core, m) : E_NOTIMPL_HR;
        case MfIface::MediaSinkPreroll: {
            if (slot != 3) return E_NOTIMPL_HR;  // NotifyPreroll(MFTIME)
            if (is_shut_down()) return kMF_E_SHUTDOWN;
            for (auto& s : streams_copy()) s.obj->preroll(m);
            return S_OK_HR;
        }
        case MfIface::VideoRenderer: {
            if (slot != 3) return E_NOTIMPL_HR;  // InitializeRenderer(IMFTransform*, IMFVideoPresenter*)
            return initialize_renderer(m, m.arg_ptr(1), m.arg_ptr(2));
        }
        case MfIface::MediaEventGenerator: {
            std::shared_ptr<MfEventQueueObject> q;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_shutdown) return kMF_E_SHUTDOWN;
                q = m_queue;
            }
            if (slot < 3 || slot > 6 || !q) return E_NOTIMPL_HR;
            return q->call(MfIface::MediaEventQueue, slot == 6 ? 7 : slot, m);
        }
        case MfIface::GetService: {
            if (slot != 3) return E_NOTIMPL_HR;
            MfGuid svc{}, iid{};
            if (!MfAttributeStore::read_guid(m, m.arg_ptr(1), svc) || !MfAttributeStore::read_guid(m, m.arg_ptr(2), iid))
                return E_POINTER_HR;
            return service(m, svc, iid, m.arg_ptr(2), m.arg_ptr(3));
        }
        default: return MfAttributeObject::call(iface, slot, m);
    }
}

u32 EvrSinkObject::service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr riid, GuestAddr out) {
    if (auto host = m_core->hosted()) {
        // A hosted presenter (recorded == EVR plugins "plugins presenter
        // sink ..."): RENDER the sink's own, else the presenter's
        // (MFGetService on it); ACCELERATION the manager it gave at
        // InitializeRenderer; MIXER the mixer's (MFGetService on it,
        // recorded "plugins mixer sink MR_VIDEO_MIXER_SERVICE
        // IMFTransform -> 80004002 NULL").
        if (svc == MR_VIDEO_MIXER_SERVICE) {
            if (out == 0) return E_POINTER_HR;
            if (is_shut_down()) return kMF_E_SHUTDOWN;
            return host->mixer_service(m, svc, riid, out);
        }
        if (svc == MR_VIDEO_RENDER_SERVICE && iid != kIID_IUnknown && iid != IID_IMFVideoPositionMapper &&
            iid != IID_IMFGetService) {
            if (out == 0) return E_POINTER_HR;
            if (is_shut_down()) return kMF_E_SHUTDOWN;
            return host->presenter_service(m, svc, riid, out);
        }
        if (svc == MR_VIDEO_ACCELERATION_SERVICE) {
            if (out == 0) return E_POINTER_HR;
            (void)m.write_ptr(out, 0);
            if (is_shut_down()) return kMF_E_SHUTDOWN;
            // Only the device manager (recorded "ssa untyped/typed stream
            // sink MFGetService(MR_VIDEO_ACCELERATION_SERVICE, IUnknown) ->
            // 80004002 NULL" and == Sink identity's 80004002 list).
            if (iid != IID_IDirect3DDeviceManager9) return E_NOINTERFACE_HR;
            const GuestAddr dm = host->manager();
            if (dm == 0) return E_NOINTERFACE_HR;
            return m_rt.query(m, dm, riid, out);
        }
    }
    return get_service(m, svc, iid, out);
}

u32 EvrSinkObject::get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out) {
    if (out != 0) (void)m.write_ptr(out, 0);
    if (is_shut_down()) return kMF_E_SHUTDOWN;
    std::shared_ptr<EvrPresenterObject> pres;
    std::shared_ptr<EvrMixerObject> mixer;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        pres = m_presenter;
        mixer = m_mixer;
    }
    if (svc == MR_VIDEO_RENDER_SERVICE) {
        // Recorded "EVR sink MFGetService(MR_VIDEO_RENDER_SERVICE):
        // 00000000=[IUnknown,IMFVideoPositionMapper,IMFGetService]" (the
        // sink's own), the rest the presenter's or, without one, E_INVALIDARG.
        std::optional<MfIface> own;
        if (iid == kIID_IUnknown) own = MfIface::MediaSink;
        else if (iid == IID_IMFVideoPositionMapper) own = MfIface::VideoPositionMapper;
        else if (iid == IID_IMFGetService) own = MfIface::GetService;
        if (own) {
            if (out == 0) return E_POINTER_HR;
            const GuestAddr cell = iid == kIID_IUnknown ? m_rt.table.primary_cell(*this)
                                                       : m_rt.table.cell_for(m, shared_from_this(), *own);
            if (cell == 0) return E_OUTOFMEMORY_HR;
            m_rt.add_ref(m, cell);
            return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        if (!pres) return E_INVALIDARG_HR;
        return pres->get_service(m, svc, iid, out);
    }
    if (svc == MR_VIDEO_MIXER_SERVICE) {
        if (!mixer) return E_INVALIDARG_HR;  // recorded "MR_VIDEO_MIXER_SERVICE -> 80070057 all" without one
        return mixer->get_service(m, svc, iid, out);
    }
    if (svc == MR_VIDEO_ACCELERATION_SERVICE) {
        if (!pres) {
            // Recorded == Sink identity (no display): "MFGetService(
            // MR_VIDEO_ACCELERATION_SERVICE): 80004002=[...]
            // c0000005=[IDirect3DDeviceManager9]" (Windows reads the
            // presenter it could not make).
            if (iid == IID_IDirect3DDeviceManager9) (void)m.raise_access_violation(false, 0);
            return E_NOINTERFACE_HR;
        }
        return pres->get_service(m, svc, iid, out);
    }
    if (svc == MF_RATE_CONTROL_SERVICE) {
        // Recorded "EVR sink MFGetService(MF_RATE_CONTROL_SERVICE):
        // c00d36ba=[...] 00000000=[IMFRateSupport]".
        if (iid != IID_IMFRateSupport) return kMF_E_UNSUPPORTED_SERVICE;
        if (out == 0) return E_POINTER_HR;
        const GuestAddr cell = m_rt.table.cell_for(m, shared_from_this(), MfIface::RateSupport);
        if (cell == 0) return E_OUTOFMEMORY_HR;
        m_rt.add_ref(m, cell);
        return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
    }
    return kMF_E_UNSUPPORTED_SERVICE;
}

u64 EvrSinkObject::call_clock_sink(u32 slot, Marshaler& m) {
    if (slot < 3 || slot > 7) return E_NOTIMPL_HR;
    if (is_shut_down()) return kMF_E_SHUTDOWN;
    const bool is64 = m.cpu_is_64bit();
    const mfx::Args a(m, slot == 3 ? "pqq" : "pq");
    const i64 sys = static_cast<i64>(a.q(1));
    const i64 offset = slot == 3 ? static_cast<i64>(a.q(2)) : 0;
    const float rate = slot == 7 ? m.arg_f32(is64 ? 2 : 3) : 1.0f;
    for (auto& s : streams_copy())
        s.obj->clock_event(m, static_cast<MfStreamSinkBase::ClockNote>(slot), sys, offset, rate);
    // Recorded "start call: ProcessMessage(MFVP_MESSAGE_BEGINSTREAMING),
    // OnClockStart(offset)", "pause call: OnClockPause", "stop call:
    // OnClockStop, FLUSH, ENDSTREAMING".
    if (auto host = m_core->hosted()) host->clock(m, static_cast<EvrPluginHost::Clock>(slot), sys, offset, rate);
    return S_OK_HR;
}

u64 EvrSinkObject::call_quality(u32 slot, Marshaler& m) {
    // IMFQualityAdvise (mfidl.h), recorded == EVR quality and processor
    // (untyped and typed alike): only MF_DROP_MODE_NONE and
    // MF_QUALITY_NORMAL are accepted (MF_E_NO_MORE_DROP_MODES /
    // MF_E_NO_MORE_QUALITY_LEVELS for the rest, the current value kept),
    // NULL out pointers E_POINTER, DropTime S_OK for any amount, and after
    // Shutdown MF_E_SHUTDOWN before any argument check.
    constexpr u32 kNoMoreDropModes = 0xc00da028u, kNoMoreQualityLevels = 0xc00da029u;
    if (is_shut_down()) return kMF_E_SHUTDOWN;
    switch (slot) {
        case 3: return static_cast<u32>(m.arg(1)) == 0 ? S_OK_HR : kNoMoreDropModes;     // SetDropMode
        case 4: return static_cast<u32>(m.arg(1)) == 0 ? S_OK_HR : kNoMoreQualityLevels;  // SetQualityLevel
        case 5:    // GetDropMode(MF_QUALITY_DROP_MODE*)
        case 6: {  // GetQualityLevel(MF_QUALITY_LEVEL*)
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            return m.write_u32(p, 0).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 7: {  // DropTime(LONGLONG hnsAmountToDrop)
            const mfx::Args a(m, "pq");
            const i64 amount = static_cast<i64>(a.q(1));
            GuestAddr clock = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                clock = m_clock;
                if (clock) m_rt.add_ref(m, clock);
            }
            i64 now = 0;
            bool have = false;
            if (auto own = m_rt.table.find_as<MfPresentationClockObject>(clock)) {
                have = !failed(own->host_time(m, now));
            } else if (clock) {
                // A guest clock: IMFPresentationClock::GetTime (slot 10).
                Tmp t(m_rt, 8);
                const u64 args[2] = {clock, t.at};
                have = t.at && !failed(m_rt.call(m, clock, 10, args, 2));
                if (have) now = static_cast<i64>(m.read_u64(t.at).value_or(0));
            }
            if (clock) (void)m_rt.release(m, clock);
            std::lock_guard<std::mutex> lock(m_core->mu);
            // Without a clock nothing is being presented: nothing to drop.
            m_core->drop_until = have && amount > 0 ? now + amount : INT64_MIN;
            return S_OK_HR;
        }
        default: return E_NOTIMPL_HR;
    }
}

u64 EvrSinkObject::call_rate(u32 slot, Marshaler& m) {
    if (is_shut_down()) return kMF_E_SHUTDOWN;
    return evr_rate_support(*m_core, slot, m, false);
}

u64 EvrSinkObject::call_sink(u32 slot, Marshaler& m) {
    if (slot == 11) return shutdown(m);
    if (is_shut_down()) return kMF_E_SHUTDOWN;  // recorded "GetCharacteristics after Shutdown -> c00d3e85 unchanged"
    switch (slot) {
        case 3: {  // GetCharacteristics(DWORD*)
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            return m.write_u32(p, kEvrCharacteristics).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 4: {  // AddStreamSink(DWORD, IMFMediaType*, IMFStreamSink**)
            const GuestAddr out = m.arg_ptr(3);
            if (out == 0) return E_POINTER_HR;
            (void)m.write_ptr(out, 0);
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_presenter) return E_INVALIDARG_HR;
            }
            return add_stream(m, static_cast<u32>(m.arg(1)), m.arg_ptr(2), out);
        }
        case 5: {  // RemoveStreamSink(DWORD)
            const u32 id = static_cast<u32>(m.arg(1));
            if (id == 0) return E_INVALIDARG_HR;  // recorded "RemoveStreamSink(0) -> 80070057"
            StreamEntry e;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                auto it = std::find_if(m_streams.begin(), m_streams.end(), [id](const StreamEntry& s) { return s.id == id; });
                if (it == m_streams.end()) return kMF_E_INVALIDSTREAMNUMBER;  // recorded "again -> c00d36b3"
                e = *it;
                m_streams.erase(it);
            }
            {
                std::lock_guard<std::mutex> lock(m_core->mu);
                m_core->streams.erase(id);
            }
            e.obj->close(m);
            (void)m_rt.table.release(m, e.cell);
            return S_OK_HR;
        }
        case 6: {  // GetStreamSinkCount(DWORD*)
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            std::lock_guard<std::mutex> lock(m_mutex);
            // Recorded == Sink identity (no display) "GetStreamSinkCount -> 80070057 unchanged".
            if (!m_presenter) return E_INVALIDARG_HR;
            return m.write_u32(p, static_cast<u32>(m_streams.size())).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 7:
        case 8: {  // GetStreamSinkByIndex / GetStreamSinkById(DWORD, IMFStreamSink**)
            const u32 key = static_cast<u32>(m.arg(1));
            const GuestAddr out = m.arg_ptr(2);
            if (out == 0) return E_POINTER_HR;
            GuestAddr cell = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (slot == 7) {
                    if (key >= m_streams.size()) return kMF_E_INVALIDINDEX;
                    cell = m_streams[key].cell;
                } else {
                    for (const auto& s : m_streams)
                        if (s.id == key) cell = s.cell;
                    if (cell == 0) return kMF_E_INVALIDSTREAMNUMBER;
                }
                m_rt.add_ref(m, cell);
            }
            return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 9: return set_clock(m, m.arg_ptr(1));
        case 10: {  // GetPresentationClock(IMFPresentationClock**)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            GuestAddr c = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                c = m_clock;
                if (c) m_rt.add_ref(m, c);
            }
            if (c == 0) return kMF_E_NO_CLOCK;
            return m.write_ptr(out, c).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        default: return E_NOTIMPL_HR;
    }
}

/// A new EVR (one reference in @p cell).
u32 create_evr(MfPlatManager& mgr, Marshaler& m, u64 hwnd, GuestAddr& cell) {
    MfRuntime& rt = mgr.runtime();
    auto obj = std::make_shared<EvrSinkObject>(mgr);
    const GuestAddr c = rt.table.create(m, obj, MfIface::MediaSink);
    if (c == 0) return E_OUTOFMEMORY_HR;
    if (const u32 hr = obj->init(m, c, hwnd); failed(hr)) {
        (void)rt.table.release(m, c);
        return hr;
    }
    cell = c;
    return S_OK_HR;
}

/// The activate MFCreateVideoRendererActivate returns.
class EvrActivateObject final : public MfAttributeObject {
public:
    static constexpr MfKind kKind = MfKind::Activate;
    explicit EvrActivateObject(MfPlatManager& mgr) : MfAttributeObject(mgr.runtime()), m_mgr(mgr) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfAttributeObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        // Recorded "EVR activate QI yes: IMFAttributes,IPersistStream,
        // IMFActivate", "ids EVR activate QI IPersist -> 00000000"
        // (IPersistStream Load / Save, as the SAR's).
        if (iid == MfObjectTable::iid(MfIface::Activate)) return MfIface::Activate;
        if (iid == MfObjectTable::iid(MfIface::Persist)) return MfIface::Persist;
        return MfAttributeObject::query(iid);
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        if (iface == MfIface::Persist) {
            if (slot != 3) return E_NOTIMPL_HR;  // IPersist::GetClassID(CLSID*)
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            return MfAttributeStore::write_guid(m, p, kEvrActivateClassId) ? S_OK_HR : E_POINTER_HR;
        }
        if (slot < 33) return MfAttributeObject::call(iface, slot, m);
        switch (slot) {
            case 33: return activate(m, m.arg_ptr(1), m.arg_ptr(2));
            case 34: return shutdown_object(m);
            case 35: return E_NOTIMPL_HR;  // DetachObject (as the SAR activate's recorded 80004001)
            default: return E_NOTIMPL_HR;
        }
    }
    void on_final_release(Marshaler& m) override {
        GuestAddr sink = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            sink = m_sink;
            m_sink = 0;
        }
        (void)m_rt.release(m, sink);
        MfAttributeObject::on_final_release(m);
    }

protected:
    [[nodiscard]] MfIface attribute_cell() const override { return MfIface::Activate; }

private:
    u32 activate(Marshaler& m, GuestAddr riid, GuestAddr out) {
        if (out == 0 || riid == 0) return E_POINTER_HR;
        (void)m.write_ptr(out, 0);
        for (const auto& it : attrs.items()) {
            if (it.key == MF_ACTIVATE_CUSTOM_VIDEO_MIXER_CLSID || it.key == MF_ACTIVATE_CUSTOM_VIDEO_MIXER_ACTIVATE ||
                it.key == MF_ACTIVATE_CUSTOM_VIDEO_PRESENTER_CLSID || it.key == MF_ACTIVATE_CUSTOM_VIDEO_PRESENTER_ACTIVATE) {
                static std::atomic<bool> logged{false};
                log_once(logged, "mf!MFCreateVideoRendererActivate",
                         "MF_ACTIVATE_CUSTOM_VIDEO_MIXER / PRESENTER: E_NOTIMPL");
                return E_NOTIMPL_HR;
            }
        }
        GuestAddr sink = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            sink = m_sink;
            if (sink) m_rt.add_ref(m, sink);
        }
        if (sink == 0) {
            u64 hwnd = 0;
            for (const auto& it : attrs.items())
                if (it.key == MF_ACTIVATE_VIDEO_WINDOW && it.vt == kVtUi8) hwnd = it.u64v;
            GuestAddr cell = 0;
            if (const u32 hr = create_evr(m_mgr, m, hwnd, cell); failed(hr)) return hr;
            GuestAddr extra = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_sink != 0) extra = cell;
                else m_sink = cell;
                sink = m_sink;
                m_rt.add_ref(m, sink);
            }
            if (extra) (void)m_rt.table.release(m, extra);
        }
        const u32 hr = m_rt.query(m, sink, riid, out);
        (void)m_rt.release(m, sink);
        return hr;
    }
    u32 shutdown_object(Marshaler& m) {
        GuestAddr sink = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            sink = m_sink;
            m_sink = 0;
        }
        // Recorded "EVR activate ShutdownObject -> 00000000".
        if (sink) {
            if (auto obj = m_rt.table.find_as<EvrSinkObject>(sink)) (void)obj->shutdown(m);
            (void)m_rt.release(m, sink);
        }
        return S_OK_HR;
    }

    MfPlatManager& m_mgr;
    std::mutex m_mutex;
    GuestAddr m_sink{0};  ///< one reference
};

} // namespace

u32 mf_create_video_renderer(MfPlatManager& mgr, Marshaler& m, GuestAddr riid, GuestAddr out) {
    // Recorded "MFCreateVideoRenderer(IMFMediaSink, NULL) -> 80004003".
    if (out == 0 || riid == 0) return E_POINTER_HR;
    (void)m.write_ptr(out, 0);
    MfRuntime& rt = mgr.runtime();
    GuestAddr cell = 0;
    if (const u32 hr = create_evr(mgr, m, 0, cell); failed(hr)) return hr;
    // Recorded "(IUnknown) / (IMFGetService) / (IMFMediaSink) -> 0",
    // "(IMFTransform) -> 80004002".
    const u32 hr = rt.query(m, cell, riid, out);
    (void)rt.table.release(m, cell);
    return hr;
}

u32 mf_create_video_renderer_activate(MfPlatManager& mgr, Marshaler& m, u64 hwnd, GuestAddr out) {
    // Recorded "MFCreateVideoRendererActivate(hwnd, NULL) -> 80004003".
    if (out == 0) return E_POINTER_HR;
    MfRuntime& rt = mgr.runtime();
    auto a = std::make_shared<EvrActivateObject>(mgr);
    const GuestAddr cell = rt.table.create(m, a, MfIface::Activate);
    if (cell == 0) return E_OUTOFMEMORY_HR;
    // Recorded "EVR activate keys: {9a2dbbdd-...}:VT_UI8" (NULL window too).
    a->attrs.set_u64(m, MF_ACTIVATE_VIDEO_WINDOW, hwnd);
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.table.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

namespace {

/// The device check every plug-in factory makes (recorded
/// "MFCreateVideoMixer(IUnknown device) -> 80070057"), then the aggregation
/// rule: Learn MFCreateVideoMixer / MFCreateVideoPresenter, pOwner "the
/// aggregating object's IUnknown"; an aggregated object hands out its inner
/// IUnknown alone (recorded "CreateInstance(aggregated, IMFTransform) ->
/// 80004002" for every EVR class, before the display check: "no display
/// device" records the same).
u32 plugin_args(Marshaler& m, GuestAddr owner, GuestAddr riid_device, GuestAddr riid) {
    MfGuid dev{};
    if (riid_device == 0 || !MfAttributeStore::read_guid(m, riid_device, dev)) return E_POINTER_HR;
    if (dev != kIID_IDirect3DDevice9) return E_INVALIDARG_HR;
    if (owner != 0) {
        MfGuid want{};
        if (!MfAttributeStore::read_guid(m, riid, want)) return E_POINTER_HR;
        if (want != kIID_IUnknown) return E_NOINTERFACE_HR;
    }
    return S_OK_HR;
}

/// Publishes a new plug-in @p obj: aggregated under @p owner its inner
/// IUnknown goes to @p out with the creation reference; otherwise
/// QueryInterface @p riid into @p out, then the creation reference drops.
u32 hand_out(MfRuntime& rt, Marshaler& m, std::shared_ptr<MfObject> obj, MfIface iface, GuestAddr owner,
             GuestAddr riid, GuestAddr out) {
    if (owner != 0) {
        const GuestAddr inner = rt.table.create_aggregated(m, std::move(obj), iface, owner);
        if (inner == 0) return E_OUTOFMEMORY_HR;
        if (m.write_ptr(out, inner).is_err()) {
            (void)rt.table.release(m, inner);
            return E_POINTER_HR;
        }
        return S_OK_HR;
    }
    const GuestAddr cell = rt.table.create(m, std::move(obj), iface);
    if (cell == 0) return E_OUTOFMEMORY_HR;
    const u32 hr = rt.query(m, cell, riid, out);
    (void)rt.table.release(m, cell);
    return hr;
}

std::shared_ptr<MfObject> new_mixer(MfPlatManager& mgr) {
    return std::make_shared<EvrMixerObject>(mgr, std::make_shared<EvrCore>(mgr));
}

/// The default presenter draws on the display device: recorded == Sink
/// identity (no display) "MFCreateVideoPresenter(NULL, IDirect3DDevice9,
/// IMFVideoPresenter) -> 80070057".
bool have_display(MfRuntime& rt) {
    i32 w = 0, h = 0;
    return rt.services.present_video && rt.services.display_size && rt.services.display_size(w, h);
}

std::shared_ptr<MfObject> new_presenter(MfPlatManager& mgr) {
    return std::make_shared<EvrPresenterObject>(mgr, std::make_shared<EvrCore>(mgr));
}

}  // namespace

u32 mf_create_video_presenter(MfPlatManager& mgr, Marshaler& m, GuestAddr owner, GuestAddr riid_device, GuestAddr riid,
                              GuestAddr out) {
    // Recorded "MFCreateVideoPresenter(NULL out) -> 80004003".
    if (out == 0 || riid == 0) return E_POINTER_HR;
    (void)m.write_ptr(out, 0);
    // Recorded "MFCreateVideoPresenter(IUnknown device) -> 80070057".
    if (const u32 hr = plugin_args(m, owner, riid_device, riid); failed(hr)) return hr;
    if (!have_display(mgr.runtime())) return E_INVALIDARG_HR;
    return hand_out(mgr.runtime(), m, new_presenter(mgr), MfIface::VideoPresenter, owner, riid, out);
}

u32 mf_create_video_mixer_and_presenter(MfPlatManager& mgr, Marshaler& m, GuestAddr mixer_owner,
                                        GuestAddr presenter_owner, GuestAddr riid_mixer, GuestAddr out_mixer,
                                        GuestAddr riid_presenter, GuestAddr out_presenter) {
    // Recorded "MFCreateVideoMixerAndPresenter(NULL, NULL) -> 80004003".
    if (out_mixer == 0 || out_presenter == 0 || riid_mixer == 0 || riid_presenter == 0) return E_POINTER_HR;
    (void)m.write_ptr(out_mixer, 0);
    (void)m.write_ptr(out_presenter, 0);
    // Learn: both objects are made with IID_IDirect3DDevice9.
    Tmp dev(mgr.runtime(), 16);
    if (!dev.at || !MfAttributeStore::write_guid(m, dev.at, kIID_IDirect3DDevice9)) return E_OUTOFMEMORY_HR;
    if (const u32 hr = plugin_args(m, mixer_owner, dev.at, riid_mixer); failed(hr)) return hr;
    if (const u32 hr = plugin_args(m, presenter_owner, dev.at, riid_presenter); failed(hr)) return hr;
    if (!have_display(mgr.runtime())) return E_INVALIDARG_HR;
    MfRuntime& rt = mgr.runtime();
    u32 hr = hand_out(rt, m, new_mixer(mgr), MfIface::Transform, mixer_owner, riid_mixer, out_mixer);
    if (failed(hr)) return hr;
    hr = hand_out(rt, m, new_presenter(mgr), MfIface::VideoPresenter, presenter_owner, riid_presenter, out_presenter);
    if (failed(hr)) {
        // Recorded "(presenter as IMFTransform) -> 80004002 mixer NULL
        // presenter NULL": neither object is handed out.
        (void)rt.release(m, static_cast<GuestAddr>(m.read_ptr(out_mixer).value_or(0)));
        (void)m.write_ptr(out_mixer, 0);
    }
    return hr;
}

u32 mf_create_video_mixer(MfPlatManager& mgr, Marshaler& m, GuestAddr owner, GuestAddr riid_device, GuestAddr riid,
                          GuestAddr out) {
    // Recorded "MFCreateVideoMixer(NULL out) -> 80004003".
    if (out == 0 || riid == 0) return E_POINTER_HR;
    (void)m.write_ptr(out, 0);
    if (const u32 hr = plugin_args(m, owner, riid_device, riid); failed(hr)) return hr;
    // Recorded "(D3D9, IMFVideoPresenter) -> 80004002".
    return hand_out(mgr.runtime(), m, new_mixer(mgr), MfIface::Transform, owner, riid, out);
}

} // namespace vitreo::winapi::evr
