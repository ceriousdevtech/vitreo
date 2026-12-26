// SPDX-License-Identifier: LGPL-2.1-only
/// @file dshow_vmr9.cpp
/// @brief The Video Mixing Renderer 9 (CLSID_VideoMixingRenderer9,
/// quartz.dll) on Vitreo's Direct3D 9.
///
/// Contract: Learn "Video Mixing Renderer Filter 9", "VMR Modes of
/// Operation", "Supplying a Custom Allocator-Presenter for VMR-9", "VMR with
/// Multiple Streams (Mixing Mode)" and the vmr9.h interface pages
/// (IVMRFilterConfig9, IVMRSurfaceAllocatorNotify9, IVMRSurfaceAllocator9,
/// IVMRImagePresenter9, IVMRMixerControl9, IVMRMixerBitmap9,
/// IVMRWindowlessControl9, IVMRDeinterlaceControl9, IVMRMonitorConfig9,
/// IVMRAspectRatioControl9, IVMRVideoStreamControl9, IQualProp), with
/// CBaseRenderer's state rules (a paused renderer shows and holds its first
/// sample; EC_COMPLETE once the stream has ended while running).
///
/// The filter itself could not be measured: winoracle has no Direct3D 9
/// device, and CoCreateInstance there fails with VFW_E_DDRAW_CAPS_NOT_SUITABLE
/// (tests/oracle_data/vmr9_probe{32,64}.expected).
///
/// Rendering: frames are converted (YUV -> RGB) and composed on the CPU and
/// written into the presenter's Direct3D 9 surfaces through the guest's own
/// IDirect3DDevice9 / IDirect3DSurface9 (LockRect, StretchRect), so a custom
/// allocator-presenter (renderless mode) sees exactly what the VMR-9's
/// mixer hands it on Windows. The default allocator-presenter of windowed /
/// windowless mode (the VMR's own video window) is not implemented.

#include "winapi/com/ole32/dshow_objects.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>

namespace vitreo::winapi::dshow {

namespace {

// vfwmsgs.h
constexpr u32 VFW_E_SAMPLE_REJECTED_EOS = 0x8004022Cu;
constexpr u32 VFW_E_VMR_NOT_IN_MIXER_MODE = 0x80040296u;
constexpr u32 VFW_E_VMR_NO_DEINTERLACE_HW = 0x80040298u;
constexpr u32 VFW_E_VMR_NO_PROCAMP_HW = 0x80040299u;
constexpr u32 VFW_E_DDRAW_CAPS_NOT_SUITABLE = 0x80040273u;
constexpr u32 VFW_E_SAMPLE_TIME_NOT_SET = 0x80040249u;
constexpr u32 EC_COMPLETE = 0x01;

// vmr9.h
constexpr u32 VMR9Mode_Windowed = 0x1;
constexpr u32 VMR9Mode_Windowless = 0x2;
constexpr u32 VMR9Mode_Renderless = 0x4;
constexpr u32 RenderPrefs9_Mask = 0x1;
constexpr u32 VMR9AllocFlag_3DRenderTarget = 0x1;
constexpr u32 VMR9AllocFlag_TextureSurface = 0x4;
constexpr u32 VMR9AllocFlag_OffscreenSurface = 0x8;
constexpr u32 VMR9Sample_SyncPoint = 0x1;
constexpr u32 VMR9Sample_Preroll = 0x2;
constexpr u32 VMR9Sample_Discontinuity = 0x4;
constexpr u32 VMR9Sample_TimeValid = 0x8;
constexpr u32 MixerPref9_NoDecimation = 0x1;
constexpr u32 MixerPref9_DecimateMask = 0xF;
constexpr u32 MixerPref9_BiLinearFiltering = 0x10;
constexpr u32 MixerPref9_FilteringMask = 0xFF0;
constexpr u32 MixerPref9_RenderTargetRGB = 0x1000;
constexpr u32 MixerPref9_RenderTargetMask = 0xFF000;
constexpr u32 MixerPref9_DynamicMask = 0xF00000;
constexpr u32 DeinterlacePref9_NextBest = 0x1;
constexpr u32 DeinterlacePref9_Mask = 0x7;
constexpr u32 ProcAmpControl9_Mask = 0xF;
// VMR9AlphaBitmapFlags (vmr9.h): Disable 1, hDC 2, EntireDDS 4,
// SrcColorKey 8, SrcRect 0x10, FilterMode 0x20.
constexpr u32 VMR9AlphaBitmap_Disable = 0x1;
constexpr u32 VMR9AlphaBitmap_hDC = 0x2;
constexpr u32 VMR9AlphaBitmap_EntireDDS = 0x4;
constexpr u32 VMR9AlphaBitmap_SrcColorKey = 0x8;
constexpr u32 VMR9AlphaBitmap_SrcRect = 0x10;
constexpr u32 VMR9AlphaBitmap_FilterMode = 0x20;
constexpr u32 kMaxStreams = 16;
constexpr u32 kDefaultPins = 4;  // Learn: four input pins until SetNumberOfStreams
constexpr u32 AM_FILTER_MISC_FLAGS_IS_RENDERER = 0x1;

// d3d9types.h
constexpr u32 D3DFMT_R8G8B8 = 20;
constexpr u32 D3DFMT_A8R8G8B8 = 21;
constexpr u32 D3DFMT_X8R8G8B8 = 22;
constexpr u32 D3DFMT_R5G6B5 = 23;
constexpr u32 D3DFMT_X1R5G5B5 = 24;
constexpr u32 D3DPOOL_DEFAULT = 0;
constexpr u32 D3DPOOL_SYSTEMMEM = 2;
constexpr u32 D3DUSAGE_RENDERTARGET = 0x1;
constexpr u32 D3DTEXF_NONE = 0;

// IDirect3DDevice9 / IDirect3DSurface9 / IDirect3DTexture9 vtable slots
// (d3d9.h order; audited against d3d9_interface_methods by
// test_dshow_vmr9.cpp).
constexpr u32 kDevCreateTexture = 23;
constexpr u32 kDevCreateRenderTarget = 28;
constexpr u32 kDevStretchRect = 34;
constexpr u32 kDevCreateOffscreenPlainSurface = 36;
constexpr u32 kSurfGetDesc = 12;
constexpr u32 kSurfLockRect = 13;
constexpr u32 kSurfUnlockRect = 14;
constexpr u32 kTexGetSurfaceLevel = 18;

constexpr u32 fourcc(char a, char b, char c, char d) {
    return static_cast<u32>(static_cast<u8>(a)) | (static_cast<u32>(static_cast<u8>(b)) << 8) |
           (static_cast<u32>(static_cast<u8>(c)) << 16) | (static_cast<u32>(static_cast<u8>(d)) << 24);
}

enum class Pixel : u8 { None, YV12, I420, NV12, YUY2, UYVY, RGB32, ARGB32, RGB24, RGB565, RGB555 };

/// The video format of a connection.
struct VideoFormat {
    Pixel pixel{Pixel::None};
    u32 width{0};
    u32 height{0};
    i32 stride{0};          ///< bytes per luma / packed row in the sample
    bool bottom_up{false};  ///< RGB DIB with positive biHeight
    u32 aspect_x{0};
    u32 aspect_y{0};
    i64 avg_time_per_frame{0};
    u32 d3d_format{0};      ///< the surface format for non-mixing allocation
};

[[nodiscard]] u32 rd32(const std::vector<u8>& b, usize o) {
    if (o + 4 > b.size()) return 0;
    return static_cast<u32>(b[o]) | (static_cast<u32>(b[o + 1]) << 8) | (static_cast<u32>(b[o + 2]) << 16) |
           (static_cast<u32>(b[o + 3]) << 24);
}

/// VIDEOINFOHEADER: rcSource 0, rcTarget 16, dwBitRate 32, dwBitErrorRate
/// 36, AvgTimePerFrame 40, bmiHeader 48. VIDEOINFOHEADER2 adds
/// dwInterlaceFlags 48, dwCopyProtectFlags 52, dwPictAspectRatioX 56,
/// dwPictAspectRatioY 60, dwControlFlags 64, dwReserved2 68, bmiHeader 72
/// (amvideo.h / dvdmedia.h).
bool parse_video(const MediaType& t, VideoFormat& out) {
    if (!guid_eq(t.major, sdk::MEDIATYPE_Video)) return false;
    usize bmi = 0;
    bool vih2 = false;
    if (guid_eq(t.format, sdk::FORMAT_VideoInfo)) {
        bmi = 48;
    } else if (guid_eq(t.format, sdk::FORMAT_VideoInfo2)) {
        bmi = 72;
        vih2 = true;
    } else {
        return false;
    }
    if (t.format_bytes.size() < bmi + 40) return false;
    const auto& b = t.format_bytes;
    const i32 width = static_cast<i32>(rd32(b, bmi + 4));
    const i32 height = static_cast<i32>(rd32(b, bmi + 8));
    const u16 bits = static_cast<u16>(rd32(b, bmi + 14) & 0xFFFF);
    const u32 compression = rd32(b, bmi + 16);
    if (width <= 0 || height == 0) return false;
    struct Known { const Guid* sub; Pixel pixel; u16 bits; u32 d3d; bool rgb; };
    const Known known[] = {
        {&sdk::MEDIASUBTYPE_YV12, Pixel::YV12, 12, fourcc('Y', 'V', '1', '2'), false},
        {&sdk::MEDIASUBTYPE_IYUV, Pixel::I420, 12, fourcc('I', 'Y', 'U', 'V'), false},
        {&sdk::MEDIASUBTYPE_NV12, Pixel::NV12, 12, fourcc('N', 'V', '1', '2'), false},
        {&sdk::MEDIASUBTYPE_YUY2, Pixel::YUY2, 16, fourcc('Y', 'U', 'Y', '2'), false},
        {&sdk::MEDIASUBTYPE_UYVY, Pixel::UYVY, 16, fourcc('U', 'Y', 'V', 'Y'), false},
        {&sdk::MEDIASUBTYPE_RGB32, Pixel::RGB32, 32, D3DFMT_X8R8G8B8, true},
        {&sdk::MEDIASUBTYPE_ARGB32, Pixel::ARGB32, 32, D3DFMT_A8R8G8B8, true},
        {&sdk::MEDIASUBTYPE_RGB24, Pixel::RGB24, 24, D3DFMT_R8G8B8, true},
        {&sdk::MEDIASUBTYPE_RGB565, Pixel::RGB565, 16, D3DFMT_R5G6B5, true},
        {&sdk::MEDIASUBTYPE_RGB555, Pixel::RGB555, 16, D3DFMT_X1R5G5B5, true},
    };
    const Known* k = nullptr;
    for (const Known& e : known) {
        if (guid_eq(t.sub, *e.sub)) k = &e;
    }
    if (k == nullptr || bits != k->bits) return false;
    // The I420 FOURCC names the same layout as IYUV.
    if (k->pixel == Pixel::I420 && compression != fourcc('I', 'Y', 'U', 'V') &&
        compression != fourcc('I', '4', '2', '0')) {
        return false;
    }
    if (!k->rgb && k->pixel != Pixel::I420 && compression != k->d3d) return false;
    if (k->rgb && compression != 0 /*BI_RGB*/ && compression != 3 /*BI_BITFIELDS*/) return false;
    // YUV DIBs are top-down whatever the sign; RGB is bottom-up when positive.
    if (!k->rgb && height < 0) return false;
    out.pixel = k->pixel;
    out.width = static_cast<u32>(width);
    out.height = static_cast<u32>(height < 0 ? -height : height);
    out.bottom_up = k->rgb && height > 0;
    out.stride = k->rgb ? static_cast<i32>(((static_cast<u32>(width) * bits + 31u) / 32u) * 4u)
               : (k->pixel == Pixel::YUY2 || k->pixel == Pixel::UYVY) ? width * 2 : width;
    out.d3d_format = k->d3d;
    out.avg_time_per_frame = static_cast<i64>(static_cast<u64>(rd32(b, 40)) | (static_cast<u64>(rd32(b, 44)) << 32));
    // rcTarget narrows the visible picture.
    const i32 tl = static_cast<i32>(rd32(b, 16)), tt = static_cast<i32>(rd32(b, 20));
    const i32 tr = static_cast<i32>(rd32(b, 24)), tb = static_cast<i32>(rd32(b, 28));
    (void)tl; (void)tt;
    if (tr > 0 && tb > 0 && static_cast<u32>(tr) <= out.width && static_cast<u32>(tb) <= out.height) {
        out.width = static_cast<u32>(tr - tl);
        out.height = static_cast<u32>(tb - tt);
    }
    u32 ax = vih2 ? rd32(b, 56) : 0, ay = vih2 ? rd32(b, 60) : 0;
    if (ax == 0 || ay == 0) {
        ax = out.width;
        ay = out.height;
    }
    u32 a = ax, c = ay;
    while (c != 0) { const u32 r = a % c; a = c; c = r; }
    out.aspect_x = a ? ax / a : ax;
    out.aspect_y = a ? ay / a : ay;
    return true;
}

inline u8 clamp8(i32 v) { return static_cast<u8>(v < 0 ? 0 : v > 255 ? 255 : v); }

/// BT.601 limited-range YUV to X8R8G8B8 (B, G, R, X in memory), the
/// conversion the VMR-9 mixer applies to standard-definition YUV.
inline void yuv_to_bgrx(i32 y, i32 u, i32 v, u8* out) {
    const i32 c = (y - 16) * 298, d = u - 128, e = v - 128;
    out[0] = clamp8((c + 516 * d + 128) >> 8);
    out[1] = clamp8((c - 100 * d - 208 * e + 128) >> 8);
    out[2] = clamp8((c + 409 * e + 128) >> 8);
    out[3] = 0xFF;
}

/// Convert one sample to a top-down X8R8G8B8 frame of fmt.width x height.
bool to_bgrx(const VideoFormat& f, const std::vector<u8>& src, std::vector<u8>& out) {
    const u32 w = f.width, h = f.height;
    out.assign(static_cast<usize>(w) * h * 4, 0);
    const usize s = static_cast<usize>(f.stride);
    const auto need = [&](usize bytes) { return src.size() >= bytes; };
    switch (f.pixel) {
    case Pixel::YV12:
    case Pixel::I420: {
        const usize cs = s / 2, ch = (h + 1) / 2;
        if (!need(s * h + 2 * cs * ch)) return false;
        const u8* yp = src.data();
        const u8* p1 = yp + s * h;
        const u8* p2 = p1 + cs * ch;
        const u8* vp = f.pixel == Pixel::YV12 ? p1 : p2;
        const u8* up = f.pixel == Pixel::YV12 ? p2 : p1;
        for (u32 r = 0; r < h; ++r) {
            for (u32 x = 0; x < w; ++x) {
                yuv_to_bgrx(yp[r * s + x], up[(r / 2) * cs + x / 2], vp[(r / 2) * cs + x / 2],
                            &out[(static_cast<usize>(r) * w + x) * 4]);
            }
        }
        return true;
    }
    case Pixel::NV12: {
        const usize ch = (h + 1) / 2;
        if (!need(s * h + s * ch)) return false;
        const u8* yp = src.data();
        const u8* uv = yp + s * h;
        for (u32 r = 0; r < h; ++r) {
            for (u32 x = 0; x < w; ++x) {
                const usize c = (r / 2) * s + (x & ~1u);
                yuv_to_bgrx(yp[r * s + x], uv[c], uv[c + 1], &out[(static_cast<usize>(r) * w + x) * 4]);
            }
        }
        return true;
    }
    case Pixel::YUY2:
    case Pixel::UYVY: {
        if (!need(s * h)) return false;
        const bool yuy2 = f.pixel == Pixel::YUY2;
        for (u32 r = 0; r < h; ++r) {
            const u8* row = src.data() + r * s;
            for (u32 x = 0; x < w; ++x) {
                const u8* pair = row + (x / 2) * 4;
                const i32 y = yuy2 ? pair[(x & 1) * 2] : pair[(x & 1) * 2 + 1];
                const i32 u = yuy2 ? pair[1] : pair[0];
                const i32 v = yuy2 ? pair[3] : pair[2];
                yuv_to_bgrx(y, u, v, &out[(static_cast<usize>(r) * w + x) * 4]);
            }
        }
        return true;
    }
    default: {
        if (!need(s * h)) return false;
        for (u32 r = 0; r < h; ++r) {
            const u8* row = src.data() + (f.bottom_up ? (h - 1 - r) : r) * s;
            u8* o = &out[static_cast<usize>(r) * w * 4];
            for (u32 x = 0; x < w; ++x, o += 4) {
                switch (f.pixel) {
                case Pixel::RGB32: o[0] = row[x * 4]; o[1] = row[x * 4 + 1]; o[2] = row[x * 4 + 2]; o[3] = 0xFF; break;
                case Pixel::ARGB32: std::memcpy(o, row + x * 4, 4); break;
                case Pixel::RGB24: o[0] = row[x * 3]; o[1] = row[x * 3 + 1]; o[2] = row[x * 3 + 2]; o[3] = 0xFF; break;
                case Pixel::RGB565: {
                    const u16 p = static_cast<u16>(row[x * 2] | (row[x * 2 + 1] << 8));
                    o[0] = static_cast<u8>(((p & 0x1F) * 255 + 15) / 31);
                    o[1] = static_cast<u8>((((p >> 5) & 0x3F) * 255 + 31) / 63);
                    o[2] = static_cast<u8>((((p >> 11) & 0x1F) * 255 + 15) / 31);
                    o[3] = 0xFF;
                    break;
                }
                case Pixel::RGB555: {
                    const u16 p = static_cast<u16>(row[x * 2] | (row[x * 2 + 1] << 8));
                    o[0] = static_cast<u8>(((p & 0x1F) * 255 + 15) / 31);
                    o[1] = static_cast<u8>((((p >> 5) & 0x1F) * 255 + 15) / 31);
                    o[2] = static_cast<u8>((((p >> 10) & 0x1F) * 255 + 15) / 31);
                    o[3] = 0xFF;
                    break;
                }
                default: return false;
                }
            }
        }
        return true;
    }
    }
}

struct NormRect { float l{0}, t{0}, r{1}, b{1}; };

class Vmr9Filter;

class Vmr9InputPin final : public PinBase {
public:
    Vmr9Filter* vmr{nullptr};
    u32 index{0};
    GuestAddr allocator{0};
    VideoFormat format;
    bool active{true};
    bool eos{false};
    float alpha{1.0f};
    u32 z{0};
    NormRect out_rect{};
    std::vector<u8> frame;  ///< latest frame, top-down X8R8G8B8
    std::vector<u8> raw;    ///< latest sample bytes in the connection format
    bool have_frame{false};

    std::vector<u8> raw_frame_copy();

    bool interface_for(const Guid& iid, Iface& out) const override {
        if (guid_eq(iid, sdk::IID_IMemInputPin)) { out = Iface::VmrMemInputPin; return true; }
        if (guid_eq(iid, sdk::IID_IVMRVideoStreamControl9)) { out = Iface::VmrVideoStreamControl9; return true; }
        if (guid_eq(iid, sdk::IID_IPinConnection)) { out = Iface::PinConnection; return true; }
        if (guid_eq(iid, sdk::IID_IPin)) { out = Iface::VmrPin; return true; }
        return PinBase::interface_for(iid, out);
    }

protected:
    bool accept(Marshaler& m, const MediaType& type) override {
        (void)m;
        VideoFormat f;
        return parse_video(type, f);
    }
    u32 complete_connect(Marshaler& m) override;
    void on_disconnect(Marshaler& m) override;
    u32 on_end_of_stream(Marshaler& m) override;
    u32 on_begin_flush(Marshaler& m) override;
    u32 on_end_flush(Marshaler& m) override;
    u32 on_new_segment(Marshaler& m, i64 start, i64 stop, double rate) override {
        (void)m; (void)start; (void)stop; (void)rate;
        return hr::S_OK;
    }
    u32 call_other(Marshaler& m, Iface iface, u32 slot, std::span<const u64> args) override;
    friend class Vmr9Filter;
};

class Vmr9Filter final : public FilterBase {
public:
    std::mutex vmr_mutex;
    std::condition_variable vmr_cv;
    u32 mode{VMR9Mode_Windowed};
    bool mixer{false};
    u32 render_prefs{0};
    u32 mixing_prefs{MixerPref9_NoDecimation | MixerPref9_BiLinearFiltering | MixerPref9_RenderTargetRGB};
    u32 background{0};  ///< COLORREF
    u32 deinterlace_prefs{DeinterlacePref9_NextBest};
    u32 aspect_mode{0};
    // Renderless: the application's allocator-presenter and device.
    GuestAddr allocator{0};
    GuestAddr presenter{0};
    u64 user_id{0};
    GuestAddr device{0};
    u64 monitor{0};
    bool device_initialized{false};
    u32 surface_count{0};
    u32 next_surface{0};
    u32 target_width{0}, target_height{0};
    GuestAddr staging{0};  ///< X8R8G8B8 offscreen plain surface (mixing)
    bool presenting{false};
    // Windowless state.
    u64 clip_window{0};
    i32 src_rect[4]{0, 0, 0, 0};
    i32 dst_rect[4]{0, 0, 0, 0};
    bool src_set{false};
    u32 border{0};
    // IVMRMixerBitmap9 (VMR9AlphaBitmap copied; the pixels of a pDDS source
    // captured at SetAlphaBitmap).
    struct AlphaBitmap {
        u32 flags{VMR9AlphaBitmap_Disable};
        u64 hdc{0};
        u64 dds{0};
        i32 src[4]{0, 0, 0, 0};
        NormRect dest{};
        float alpha{1.0f};
        u32 key{0};
        u32 filter{0};
        u32 w{0}, h{0};
        std::vector<u8> pixels;  ///< top-down B,G,R,A
        bool has_alpha{false};
    } bitmap;
    // Stream state.
    bool flushing{false};
    bool complete_sent{false};
    bool eos_pending{false};
    // IQualProp statistics.
    i32 frames_drawn{0};
    i32 frames_dropped{0};
    std::deque<i64> present_times;  ///< host ns of recent presentations
    double sync_sum{0}, sync_sq{0};
    u32 sync_count{0};
    std::vector<u8> last_image;  ///< composed frame for GetCurrentImage
    u32 last_w{0}, last_h{0};

    ~Vmr9Filter() override = default;

    /// Replace the (unconnected) input pins with @p n new ones, "VMR Input0".. .
    bool rebuild_pins(Marshaler& m, u32 n);

    void final_release(Marshaler& m) override {
        terminate_device(m);
        GuestAddr alloc = 0, pres = 0, dev = 0;
        {
            std::lock_guard<std::mutex> lock(vmr_mutex);
            alloc = allocator;
            pres = presenter;
            dev = device;
            allocator = presenter = device = 0;
        }
        if (pres != 0) (void)host->release(m, pres);
        if (alloc != 0) (void)host->release(m, alloc);
        release_guest(m, dev);
        for (auto& p : vpins()) {
            GuestAddr a = 0;
            {
                std::lock_guard<std::mutex> lock(vmr_mutex);
                a = p->allocator;
                p->allocator = 0;
            }
            if (a != 0) (void)host->release(m, a);
        }
        FilterBase::final_release(m);
    }

    std::vector<std::shared_ptr<Vmr9InputPin>> vpins() {
        std::vector<std::shared_ptr<Vmr9InputPin>> out;
        for (auto& p : pins) out.push_back(std::static_pointer_cast<Vmr9InputPin>(p));
        return out;
    }
    bool any_connected() {
        for (auto& p : vpins()) {
            std::lock_guard<std::mutex> lock(p->pin_mutex);
            if (p->peer != 0) return true;
        }
        return false;
    }
    u32 current_state() {
        std::lock_guard<std::mutex> lock(filter_mutex);
        return state;
    }

    bool interface_for(const Guid& iid, Iface& out) const override {
        struct Map { const Guid* iid; Iface iface; };
        const Map common[] = {
            {&sdk::IID_IAMFilterMiscFlags, Iface::MiscFlags},
            {&sdk::IID_IMediaSeeking, Iface::MediaSeeking},
            {&sdk::IID_IQualProp, Iface::QualProp},
            {&sdk::IID_IVMRFilterConfig9, Iface::VmrFilterConfig9},
            {&sdk::IID_IVMRMixerControl9, Iface::VmrMixerControl9},
            {&sdk::IID_IVMRMixerBitmap9, Iface::VmrMixerBitmap9},
            {&sdk::IID_IVMRDeinterlaceControl9, Iface::VmrDeinterlaceControl9},
            {&sdk::IID_IVMRAspectRatioControl9, Iface::VmrAspectRatioControl9},
        };
        for (const Map& e : common) {
            if (guid_eq(iid, *e.iid)) { out = e.iface; return true; }
        }
        // Mode-dependent interfaces (Learn "Video Mixing Renderer Filter 9").
        const u32 m = mode;
        if (m == VMR9Mode_Renderless && guid_eq(iid, sdk::IID_IVMRSurfaceAllocatorNotify9)) {
            out = Iface::VmrSurfaceAllocatorNotify9;
            return true;
        }
        if (m == VMR9Mode_Windowless && guid_eq(iid, sdk::IID_IVMRWindowlessControl9)) {
            out = Iface::VmrWindowlessControl9;
            return true;
        }
        if (m != VMR9Mode_Renderless && guid_eq(iid, sdk::IID_IVMRMonitorConfig9)) {
            out = Iface::VmrMonitorConfig9;
            return true;
        }
        return FilterBase::interface_for(iid, out);
    }

    // ------------------------------------------------ Direct3D helpers
    u32 dcall(Marshaler& m, GuestAddr obj, u32 slot, std::initializer_list<u64> rest) {
        std::vector<u64> a{obj};
        a.insert(a.end(), rest.begin(), rest.end());
        return host->mgr().call_guest_slot(m, obj, slot, a.data(), a.size());
    }
    void release_guest(Marshaler& m, GuestAddr p) {
        if (p != 0) (void)dcall(m, p, 2, {});
    }

    /// IVMRSurfaceAllocatorNotify9::AllocateSurfaceHelper on the device.
    u32 allocate_surfaces(Marshaler& m, GuestAddr info, GuestAddr count_ptr, GuestAddr out) {
        GuestAddr dev = 0;
        {
            std::lock_guard<std::mutex> lock(vmr_mutex);
            dev = device;
        }
        if (info == 0 || count_ptr == 0 || out == 0) return hr::E_POINTER;
        if (dev == 0) return hr::E_FAIL;  // inferred: no SetD3DDevice yet
        const u32 flags = m.memory().read_u32(info + 0).value_or(0);
        const u32 w = m.memory().read_u32(info + 4).value_or(0);
        const u32 h = m.memory().read_u32(info + 8).value_or(0);
        u32 fmt = m.memory().read_u32(info + 12).value_or(0);
        const u32 pool = m.memory().read_u32(info + 16).value_or(D3DPOOL_DEFAULT);
        const u32 n = m.memory().read_u32(count_ptr).value_or(0);
        // D3DFMT_UNKNOWN: a display-compatible format (Learn VMR9AllocationInfo).
        if (fmt == 0) fmt = D3DFMT_X8R8G8B8;
        const GuestAddr ps = m.cpu_is_64bit() ? 8u : 4u;
        const GuestAddr slot = host->scratch(16);
        u32 result = hr::S_OK;
        u32 made = 0;
        for (; made < n; ++made) {
            (void)m.write_ptr(slot, 0);
            u32 r = 0;
            GuestAddr surface = 0;
            if ((flags & VMR9AllocFlag_TextureSurface) != 0) {
                const u32 usage = (flags & VMR9AllocFlag_3DRenderTarget) != 0 ? D3DUSAGE_RENDERTARGET : 0;
                r = dcall(m, dev, kDevCreateTexture, {w, h, 1, usage, fmt, pool, slot, 0});
                const GuestAddr tex = static_cast<GuestAddr>(m.read_ptr(slot).value_or(0));
                if (static_cast<i32>(r) >= 0 && tex != 0) {
                    (void)m.write_ptr(slot, 0);
                    r = dcall(m, tex, kTexGetSurfaceLevel, {0, slot});
                    surface = static_cast<GuestAddr>(m.read_ptr(slot).value_or(0));
                    release_guest(m, tex);  // the surface keeps its container
                }
            } else if ((flags & VMR9AllocFlag_3DRenderTarget) != 0) {
                r = dcall(m, dev, kDevCreateRenderTarget, {w, h, fmt, 0, 0, 0, slot, 0});
                surface = static_cast<GuestAddr>(m.read_ptr(slot).value_or(0));
            } else {
                r = dcall(m, dev, kDevCreateOffscreenPlainSurface, {w, h, fmt, pool, slot, 0});
                surface = static_cast<GuestAddr>(m.read_ptr(slot).value_or(0));
            }
            if (static_cast<i32>(r) < 0 || surface == 0) {
                result = static_cast<i32>(r) < 0 ? r : hr::E_FAIL;
                break;
            }
            (void)m.write_ptr(out + made * ps, surface);
        }
        host->free_scratch(slot);
        if (result != hr::S_OK) {
            for (u32 i = 0; i < made; ++i) {
                release_guest(m, static_cast<GuestAddr>(m.read_ptr(out + i * ps).value_or(0)));
                (void)m.write_ptr(out + i * ps, 0);
            }
            return result;
        }
        (void)m.write_u32(count_ptr, made);
        return hr::S_OK;
    }

    /// IVMRSurfaceAllocator9::InitializeDevice for the current connection.
    u32 initialize_device(Marshaler& m) {
        auto pin0 = vpins().front();
        VideoFormat f;
        {
            std::lock_guard<std::mutex> lock(pin0->pin_mutex);
            f = pin0->format;
        }
        GuestAddr alloc = 0;
        u64 id = 0;
        bool mix = false;
        {
            std::lock_guard<std::mutex> lock(vmr_mutex);
            alloc = allocator;
            id = user_id;
            mix = mixer;
        }
        if (alloc == 0) return hr::E_FAIL;  // inferred: renderless without AdviseSurfaceAllocator
        // VMR9AllocationInfo (40 bytes): dwFlags, dwWidth, dwHeight, Format,
        // Pool, MinBuffers, szAspectRatio, szNativeSize.
        const GuestAddr info = host->scratch(48);
        const u32 flags = mix ? (VMR9AllocFlag_3DRenderTarget | VMR9AllocFlag_TextureSurface)
                              : VMR9AllocFlag_OffscreenSurface;
        const u32 fmt = mix ? D3DFMT_X8R8G8B8 : f.d3d_format;
        const u32 values[10] = {flags, f.width, f.height, fmt, D3DPOOL_DEFAULT, 1,
                                f.aspect_x, f.aspect_y, f.width, f.height};
        for (u32 i = 0; i < 10; ++i) (void)m.write_u32(info + i * 4, values[i]);
        (void)m.write_u32(info + 40, 1);  // *lpNumBuffers
        const u32 r = host->call(m, alloc, Iface::VmrSurfaceAllocator9, 3, {id, info, info + 40});
        const u32 count = m.memory().read_u32(info + 40).value_or(0);
        host->free_scratch(info);
        std::fprintf(stderr, "[quartz] VMR-9 InitializeDevice %ux%u fmt=0x%x flags=0x%x -> 0x%x buffers=%u\n",
                     f.width, f.height, fmt, flags, r, count);
        if (static_cast<i32>(r) < 0) return r;
        std::lock_guard<std::mutex> lock(vmr_mutex);
        device_initialized = true;
        surface_count = std::max<u32>(count, 1);
        next_surface = 0;
        target_width = f.width;
        target_height = f.height;
        return hr::S_OK;
    }

    void terminate_device(Marshaler& m) {
        GuestAddr alloc = 0, stage = 0;
        u64 id = 0;
        bool was = false;
        {
            std::lock_guard<std::mutex> lock(vmr_mutex);
            was = device_initialized;
            device_initialized = false;
            alloc = allocator;
            id = user_id;
            stage = staging;
            staging = 0;
        }
        release_guest(m, stage);
        if (was && alloc != 0) (void)host->call(m, alloc, Iface::VmrSurfaceAllocator9, 4, {id});
    }

    /// Write @p bgrx (w x h, top-down) into @p surface: a lockable surface
    /// directly, a render target through the staging surface + StretchRect.
    u32 upload(Marshaler& m, GuestAddr surface, const std::vector<u8>& bgrx, u32 w, u32 h, bool mixing,
               const VideoFormat& f, const std::vector<u8>& raw) {
        GuestAddr dev = 0;
        {
            std::lock_guard<std::mutex> lock(vmr_mutex);
            dev = device;
        }
        const GuestAddr scratch = host->scratch(64);
        const auto lock_and_write = [&](GuestAddr target, auto&& writer) -> u32 {
            // D3DLOCKED_RECT {INT Pitch; void* pBits}: pBits at 4 (x86) / 8 (x64).
            (void)m.write_u64(scratch, 0);
            (void)m.write_u64(scratch + 8, 0);
            const u32 r = dcall(m, target, kSurfLockRect, {scratch, 0, 0});
            if (static_cast<i32>(r) < 0) return r;
            const i32 pitch = static_cast<i32>(m.memory().read_u32(scratch).value_or(0));
            const GuestAddr bits = static_cast<GuestAddr>(m.read_ptr(scratch + (m.cpu_is_64bit() ? 8u : 4u)).value_or(0));
            if (bits != 0 && pitch > 0) writer(bits, static_cast<u32>(pitch));
            (void)dcall(m, target, kSurfUnlockRect, {});
            return hr::S_OK;
        };
        u32 r = hr::S_OK;
        if (!mixing) {
            // Non-mixing: the surface has the connection's own format; copy
            // the planes row by row at the surface pitch.
            r = lock_and_write(surface, [&](GuestAddr bits, u32 pitch) {
                const u32 rows = f.height;
                const usize s = static_cast<usize>(f.stride);
                const auto copy_rows = [&](usize src_off, GuestAddr dst, u32 count, usize src_pitch, u32 bytes,
                                           u32 dst_pitch, bool flip) {
                    for (u32 y = 0; y < count; ++y) {
                        const usize from = src_off + (flip ? (count - 1 - y) : y) * src_pitch;
                        if (from + bytes > raw.size()) return;
                        (void)m.memory().write_bytes(dst + static_cast<GuestAddr>(y) * dst_pitch, raw.data() + from,
                                                     bytes);
                    }
                };
                switch (f.pixel) {
                case Pixel::YV12:
                case Pixel::I420: {
                    const usize cs = s / 2;
                    const u32 ch = (rows + 1) / 2;
                    copy_rows(0, bits, rows, s, f.width, pitch, false);
                    copy_rows(s * rows, bits + rows * pitch, ch, cs, (f.width + 1) / 2, pitch / 2, false);
                    copy_rows(s * rows + cs * ch, bits + rows * pitch + ch * (pitch / 2), ch, cs,
                              (f.width + 1) / 2, pitch / 2, false);
                    break;
                }
                case Pixel::NV12:
                    copy_rows(0, bits, rows, s, f.width, pitch, false);
                    copy_rows(s * rows, bits + rows * pitch, (rows + 1) / 2, s, f.width, pitch, false);
                    break;
                case Pixel::YUY2:
                case Pixel::UYVY:
                    copy_rows(0, bits, rows, s, f.width * 2, pitch, false);
                    break;
                default: {
                    const u32 bpp = f.pixel == Pixel::RGB24 ? 3 : (f.pixel == Pixel::RGB565 || f.pixel == Pixel::RGB555) ? 2 : 4;
                    copy_rows(0, bits, rows, s, f.width * bpp, pitch, f.bottom_up);
                    break;
                }
                }
            });
        } else {
            GuestAddr stage = 0;
            {
                std::lock_guard<std::mutex> lock(vmr_mutex);
                stage = staging;
            }
            if (stage == 0 && dev != 0) {
                (void)m.write_ptr(scratch + 16, 0);
                const u32 cr = dcall(m, dev, kDevCreateOffscreenPlainSurface,
                                     {w, h, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, scratch + 16, 0});
                stage = static_cast<i32>(cr) >= 0 ? static_cast<GuestAddr>(m.read_ptr(scratch + 16).value_or(0)) : 0;
                std::lock_guard<std::mutex> lock(vmr_mutex);
                staging = stage;
            }
            if (stage == 0) {
                host->free_scratch(scratch);
                return hr::E_FAIL;
            }
            r = lock_and_write(stage, [&](GuestAddr bits, u32 pitch) {
                for (u32 y = 0; y < h; ++y) {
                    (void)m.memory().write_bytes(bits + static_cast<GuestAddr>(y) * pitch,
                                                 bgrx.data() + static_cast<usize>(y) * w * 4, w * 4);
                }
            });
            if (static_cast<i32>(r) >= 0) {
                r = dcall(m, dev, kDevStretchRect, {stage, 0, surface, 0, D3DTEXF_NONE});
            }
        }
        host->free_scratch(scratch);
        return r;
    }

    /// The mixer: background, streams by Z order (far first) with alpha and
    /// their output rectangles, then the alpha bitmap (Learn "VMR with
    /// Multiple Streams"; IVMRMixerControl9; IVMRMixerBitmap9).
    std::vector<u8> compose(u32 w, u32 h) {
        std::vector<u8> out(static_cast<usize>(w) * h * 4);
        const u8 bg[4] = {static_cast<u8>((background >> 16) & 0xFF), static_cast<u8>((background >> 8) & 0xFF),
                          static_cast<u8>(background & 0xFF), 0xFF};
        for (usize i = 0; i < out.size(); i += 4) std::memcpy(&out[i], bg, 4);
        auto streams = vpins();
        std::stable_sort(streams.begin(), streams.end(), [](const auto& a, const auto& b) { return a->z > b->z; });
        const auto blit = [&](const u8* src, u32 sw, u32 sh, NormRect r, float a, bool use_src_alpha,
                              bool keyed, u32 key) {
            const float x0 = r.l * w, x1 = r.r * w, y0 = r.t * h, y1 = r.b * h;
            if (x0 == x1 || y0 == y1 || sw == 0 || sh == 0) return;
            const i32 ix0 = static_cast<i32>(std::floor(std::min(x0, x1)));
            const i32 ix1 = static_cast<i32>(std::ceil(std::max(x0, x1)));
            const i32 iy0 = static_cast<i32>(std::floor(std::min(y0, y1)));
            const i32 iy1 = static_cast<i32>(std::ceil(std::max(y0, y1)));
            for (i32 y = std::max(iy0, 0); y < std::min(iy1, static_cast<i32>(h)); ++y) {
                const float v = ((y + 0.5f) - y0) / (y1 - y0);
                if (v < 0 || v >= 1) continue;
                const u32 sy = std::min(sh - 1, static_cast<u32>(v * sh));
                for (i32 x = std::max(ix0, 0); x < std::min(ix1, static_cast<i32>(w)); ++x) {
                    const float u = ((x + 0.5f) - x0) / (x1 - x0);  // left > right mirrors
                    if (u < 0 || u >= 1) continue;
                    const u32 sx = std::min(sw - 1, static_cast<u32>(u * sw));
                    const u8* s = src + (static_cast<usize>(sy) * sw + sx) * 4;
                    if (keyed && (static_cast<u32>(s[2]) | (static_cast<u32>(s[1]) << 8) | (static_cast<u32>(s[0]) << 16)) == key) {
                        continue;
                    }
                    float k = a * (use_src_alpha ? s[3] / 255.0f : 1.0f);
                    u8* d = &out[(static_cast<usize>(y) * w + x) * 4];
                    for (int c = 0; c < 3; ++c) d[c] = static_cast<u8>(d[c] + (s[c] - d[c]) * k + 0.5f);
                }
            }
        };
        for (auto& p : streams) {
            if (!p->have_frame || !p->active) continue;
            blit(p->frame.data(), p->format.width, p->format.height, p->out_rect, p->alpha, false, false, 0);
        }
        if ((bitmap.flags & VMR9AlphaBitmap_Disable) == 0 && !bitmap.pixels.empty()) {
            blit(bitmap.pixels.data(), bitmap.w, bitmap.h, bitmap.dest, bitmap.alpha, bitmap.has_alpha,
                 (bitmap.flags & VMR9AlphaBitmap_SrcColorKey) != 0, bitmap.key);
        }
        return out;
    }

    /// Present the reference stream's latest frame (the mixer or the
    /// single stream), as the VMR's core synchronization unit does.
    void present(Marshaler& m, i64 start, i64 stop, bool time_valid, u32 sample_flags) {
        auto pin0 = vpins().front();
        GuestAddr alloc = 0, pres = 0;
        u64 id = 0;
        u32 index = 0;
        bool mix = false;
        u32 w = 0, h = 0;
        {
            std::lock_guard<std::mutex> lock(vmr_mutex);
            if (!device_initialized) return;
            alloc = allocator;
            pres = presenter;
            id = user_id;
            index = next_surface;
            next_surface = (next_surface + 1) % std::max<u32>(surface_count, 1);
            mix = mixer;
            w = target_width;
            h = target_height;
        }
        if (alloc == 0 || pres == 0) return;
        VideoFormat f;
        std::vector<u8> raw;
        {
            std::lock_guard<std::mutex> lock(pin0->pin_mutex);
            f = pin0->format;
        }
        std::vector<u8> image = mix ? compose(w, h) : pin0->frame;
        const GuestAddr scratch = host->scratch(128);
        (void)m.write_ptr(scratch, 0);
        // IVMRSurfaceAllocator9::GetSurface(dwUserID, index, flags, &surface)
        u32 r = host->call(m, alloc, Iface::VmrSurfaceAllocator9, 5, {id, index, 0, scratch});
        const GuestAddr surface = static_cast<GuestAddr>(m.read_ptr(scratch).value_or(0));
        if (static_cast<i32>(r) < 0 || surface == 0) {
            host->free_scratch(scratch);
            return;
        }
        if (!mix) raw = pin0->raw_frame_copy();
        r = upload(m, surface, image, w, h, mix, f, raw);
        // VMR9PresentationInfo: x64 {flags 0, lpSurf 8, rtStart 16, rtEnd 24,
        // szAspectRatio 32, rcSrc 40, rcDst 56, dwReserved1 72, dwReserved2 76};
        // x86 {flags 0, lpSurf 4, rtStart 8, rtEnd 16, sz 24, rcSrc 32,
        // rcDst 48, reserved 64, 68}.
        const bool x64 = m.cpu_is_64bit();
        const GuestAddr info = scratch + 16;
        for (u32 i = 0; i < 80; i += 4) (void)m.write_u32(info + i, 0);
        const u32 flags = sample_flags | (time_valid ? VMR9Sample_TimeValid : 0u);
        (void)m.write_u32(info, flags);
        (void)m.write_ptr(info + (x64 ? 8u : 4u), surface);
        (void)m.write_u64(info + (x64 ? 16u : 8u), static_cast<u64>(start));
        (void)m.write_u64(info + (x64 ? 24u : 16u), static_cast<u64>(stop));
        const GuestAddr sz = info + (x64 ? 32u : 24u);
        (void)m.write_u32(sz, f.aspect_x);
        (void)m.write_u32(sz + 4, f.aspect_y);
        const GuestAddr rc = info + (x64 ? 40u : 32u);
        (void)m.write_u32(rc + 8, w);
        (void)m.write_u32(rc + 12, h);
        (void)m.write_u32(rc + 24, w);
        (void)m.write_u32(rc + 28, h);
        if (static_cast<i32>(r) >= 0) {
            r = host->call(m, pres, Iface::VmrImagePresenter9, 5, {id, info});
        }
        release_guest(m, surface);
        host->free_scratch(scratch);
        std::lock_guard<std::mutex> lock(vmr_mutex);
        if (static_cast<i32>(r) >= 0) {
            ++frames_drawn;
            const i64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count();
            present_times.push_back(now);
            while (present_times.size() > 64) present_times.pop_front();
            last_image = mix ? std::move(image) : pin0->frame;
            last_w = mix ? w : f.width;
            last_h = mix ? h : f.height;
        } else {
            ++frames_dropped;
        }
    }

    /// The graph clock's time, or -1 without a clock.
    i64 clock_now(Marshaler& m) {
        GuestAddr c = 0;
        {
            std::lock_guard<std::mutex> lock(filter_mutex);
            c = clock;
        }
        if (c == 0) return -1;
        const GuestAddr t = host->scratch(16);
        (void)m.write_u64(t, 0);
        (void)host->call(m, c, Iface::ReferenceClock, 3, {t});
        const i64 now = static_cast<i64>(m.memory().read_u64(t).value_or(0));
        host->free_scratch(t);
        return now;
    }

    void send_complete_if_due(Marshaler& m) {
        bool send = false;
        GuestAddr g = 0;
        {
            std::lock_guard<std::mutex> lock(vmr_mutex);
            bool all_ended = true;
            for (auto& p : vpins()) {
                std::lock_guard<std::mutex> pl(p->pin_mutex);
                if (p->peer != 0 && !p->eos) all_ended = false;
            }
            if (all_ended && eos_pending && !complete_sent && current_state() == 2) {
                complete_sent = true;
                send = true;
            }
        }
        if (send) {
            {
                std::lock_guard<std::mutex> lock(filter_mutex);
                g = graph;
            }
            std::fprintf(stderr, "[quartz] VMR-9 EndOfStream played (frames=%d); EC_COMPLETE\n", frames_drawn);
            if (g != 0) host->mgr().filter_graph_post_event(g, EC_COMPLETE, 0, identity());
        }
    }

protected:
    u32 on_stop(Marshaler& m) override {
        const u32 previous = current_state();
        (void)FilterBase::on_stop(m);
        GuestAddr pres = 0;
        u64 id = 0;
        {
            std::lock_guard<std::mutex> lock(vmr_mutex);
            eos_pending = false;
            complete_sent = false;
            for (auto& p : vpins()) p->eos = false;
            pres = presenting ? presenter : 0;
            presenting = false;
            id = user_id;
        }
        vmr_cv.notify_all();
        if (previous == 2 && pres != 0) (void)host->call(m, pres, Iface::VmrImagePresenter9, 4, {id});
        // CBaseInputPin::Inactive: decommit so a blocked GetBuffer returns.
        for (auto& p : vpins()) {
            GuestAddr a = 0;
            {
                std::lock_guard<std::mutex> lock(vmr_mutex);
                a = p->allocator;
            }
            if (a != 0) (void)host->call(m, a, Iface::MemAllocator, 6, {});
        }
        return hr::S_OK;
    }
    u32 on_pause(Marshaler& m) override {
        const u32 previous = current_state();
        (void)FilterBase::on_pause(m);
        GuestAddr pres = 0;
        u64 id = 0;
        bool connected = false;
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(vmr_mutex);
            if (previous == 2 && presenting) {
                pres = presenter;
                presenting = false;
                id = user_id;
            }
            auto p0 = vpins().front();
            std::lock_guard<std::mutex> pl(p0->pin_mutex);
            connected = p0->peer != 0;
            have = p0->have_frame || p0->eos;
        }
        vmr_cv.notify_all();
        if (pres != 0) (void)host->call(m, pres, Iface::VmrImagePresenter9, 4, {id});
        // CBaseRenderer::Pause: S_FALSE until the first sample arrives.
        return (previous == 0 && connected && !have) ? hr::S_FALSE : hr::S_OK;
    }
    u32 on_run(Marshaler& m, i64 start) override {
        (void)FilterBase::on_run(m, start);
        GuestAddr pres = 0;
        u64 id = 0;
        {
            std::lock_guard<std::mutex> lock(vmr_mutex);
            if (!presenting && device_initialized && presenter != 0) {
                presenting = true;
                pres = presenter;
                id = user_id;
            }
        }
        // IVMRImagePresenter9::StartPresenting: just before video plays.
        if (pres != 0) (void)host->call(m, pres, Iface::VmrImagePresenter9, 3, {id});
        vmr_cv.notify_all();
        send_complete_if_due(m);
        return hr::S_OK;
    }
    u32 on_get_state(Marshaler& m, u32 timeout_ms, u32& state_out) override {
        (void)m;
        state_out = current_state();
        std::unique_lock<std::mutex> lock(vmr_mutex);
        const auto cueing = [&] {
            if (current_state() != 1) return false;
            auto p0 = vpins().front();
            std::lock_guard<std::mutex> pl(p0->pin_mutex);
            return p0->peer != 0 && !p0->have_frame && !p0->eos;
        };
        if (cueing() && timeout_ms != 0) {
            if (timeout_ms == 0xFFFFFFFFu) vmr_cv.wait(lock, [&] { return !cueing(); });
            else vmr_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return !cueing(); });
        }
        return cueing() ? hr::VFW_S_STATE_INTERMEDIATE : hr::S_OK;
    }
    u32 call_other(Marshaler& m, Iface iface, u32 slot, std::span<const u64> args) override;

    friend class Vmr9InputPin;
};

// ---------------------------------------------------------------- pin

u32 Vmr9InputPin::complete_connect(Marshaler& m) {
    VideoFormat f;
    if (!parse_video(connected_type, f)) return hr::VFW_E_TYPE_NOT_ACCEPTED;
    u32 mode = 0;
    bool mix = false;
    {
        std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
        mode = vmr->mode;
        mix = vmr->mixer;
        format = f;
        eos = false;
        have_frame = false;
    }
    if (index != 0 && !mix) {
        // inferred: only the mixer composes a second stream.
        return VFW_E_VMR_NOT_IN_MIXER_MODE;
    }
    if (mode != VMR9Mode_Renderless) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED quartz!VMR-9 %s mode: the default allocator-presenter "
                         "(the VMR's own video window / clipping-window drawing)\n",
                         mode == VMR9Mode_Windowed ? "windowed" : "windowless");
        }
        return hr::E_NOTIMPL;
    }
    if (index == 0) return vmr->initialize_device(m);
    return hr::S_OK;
}

void Vmr9InputPin::on_disconnect(Marshaler& m) {
    GuestAddr old = 0;
    {
        std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
        old = allocator;
        allocator = 0;
        have_frame = false;
        frame.clear();
        raw.clear();
    }
    if (old != 0) (void)host->release(m, old);
    if (index == 0) vmr->terminate_device(m);
}

u32 Vmr9InputPin::on_end_of_stream(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
        if (vmr->current_state() == 0) return hr::VFW_E_WRONG_STATE;
        if (flushing) return hr::S_FALSE;
        eos = true;
        vmr->eos_pending = true;
    }
    vmr->vmr_cv.notify_all();
    vmr->send_complete_if_due(m);
    return hr::S_OK;
}

u32 Vmr9InputPin::on_begin_flush(Marshaler& m) {
    (void)m;
    std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
    flushing = true;
    eos = false;
    vmr->eos_pending = false;
    vmr->complete_sent = false;
    vmr->vmr_cv.notify_all();
    return hr::S_OK;
}

u32 Vmr9InputPin::on_end_flush(Marshaler& m) {
    (void)m;
    std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
    flushing = false;
    have_frame = false;
    return hr::S_OK;
}


std::vector<u8> Vmr9InputPin::raw_frame_copy() {
    std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
    return raw;
}

u32 Vmr9InputPin::call_other(Marshaler& m, Iface iface, u32 slot, std::span<const u64> args) {
    const auto arg = [&](usize i) { return i < args.size() ? args[i] : 0; };
    if (iface == Iface::VmrVideoStreamControl9) {
        // SetStreamActiveState(BOOL) / GetStreamActiveState(BOOL*).
        std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
        if (slot == 3) {
            active = static_cast<u32>(arg(0)) != 0;
            return hr::S_OK;
        }
        const GuestAddr out = static_cast<GuestAddr>(arg(0));
        if (out == 0) return hr::E_POINTER;
        (void)m.write_u32(out, active ? 1u : 0u);
        return hr::S_OK;
    }
    if (iface == Iface::PinConnection) {
        switch (slot) {
        case 3: {  // DynamicQueryAccept(const AM_MEDIA_TYPE*)
            const GuestAddr pmt = static_cast<GuestAddr>(arg(0));
            if (pmt == 0) return hr::E_POINTER;
            return accept(m, read_media_type(m, pmt)) ? hr::S_OK : hr::VFW_E_TYPE_NOT_ACCEPTED;
        }
        case 4: {  // NotifyEndOfStream(HANDLE hNotifyEvent)
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED quartz!VMR-9 IPinConnection::NotifyEndOfStream: "
                                     "dynamic-reconnection end-of-stream event\n");
            }
            return hr::E_NOTIMPL;
        }
        case 5:  // IsEndPin: a renderer's input pin ends the stream
            return hr::S_OK;
        case 6: {  // DynamicDisconnect
            std::lock_guard<std::mutex> lock(pin_mutex);
            if (peer == 0) return hr::S_FALSE;
            return hr::E_NOTIMPL;
        }
        default:
            return hr::E_NOTIMPL;
        }
    }
    if (iface != Iface::MemInputPin) return hr::E_NOTIMPL;
    switch (slot) {
    case 3: {  // GetAllocator(IMemAllocator**)
        const GuestAddr out = static_cast<GuestAddr>(arg(0));
        if (out == 0) return hr::E_POINTER;
        GuestAddr a = 0;
        {
            std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
            a = allocator;
        }
        if (a == 0) {
            a = create_memory_allocator(*host, m);
            if (a == 0) return hr::E_OUTOFMEMORY;
            std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
            allocator = a;
        }
        (void)host->add_ref(m, a);
        (void)m.write_ptr(out, a);
        return hr::S_OK;
    }
    case 4: {  // NotifyAllocator(IMemAllocator*, BOOL)
        const GuestAddr a = static_cast<GuestAddr>(arg(0));
        if (a == 0) return hr::E_POINTER;
        (void)host->add_ref(m, a);
        GuestAddr old = 0;
        {
            std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
            old = allocator;
            allocator = a;
        }
        if (old != 0) (void)host->release(m, old);
        return hr::S_OK;
    }
    case 5:  // GetAllocatorRequirements: no requirements
        return hr::E_NOTIMPL;
    case 8:  // ReceiveCanBlock: a renderer blocks until presentation time
        return hr::S_OK;
    case 6:
    case 7: {
        std::vector<GuestAddr> samples;
        GuestAddr processed = 0;
        if (slot == 6) {
            samples.push_back(static_cast<GuestAddr>(arg(0)));
        } else {
            const GuestAddr list = static_cast<GuestAddr>(arg(0));
            const i32 n = static_cast<i32>(static_cast<u32>(arg(1)));
            processed = static_cast<GuestAddr>(arg(2));
            if (list == 0 || processed == 0) return hr::E_POINTER;
            const GuestAddr ps = m.cpu_is_64bit() ? 8u : 4u;
            for (i32 i = 0; i < n; ++i) {
                samples.push_back(static_cast<GuestAddr>(m.read_ptr(list + static_cast<GuestAddr>(i) * ps).value_or(0)));
            }
        }
        u32 result = hr::S_OK;
        u32 done = 0;
        for (const GuestAddr sample : samples) {
            if (sample == 0) { result = hr::E_POINTER; break; }
            {
                std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
                if (vmr->current_state() == 0) { result = hr::VFW_E_WRONG_STATE; break; }
                if (flushing) { result = hr::S_FALSE; break; }
                if (eos) { result = VFW_E_SAMPLE_REJECTED_EOS; break; }
                if (!active) { ++done; continue; }
            }
            const GuestAddr scratch = host->scratch(32);
            // A dynamic format change rides on the sample (GetMediaType S_OK).
            (void)m.write_ptr(scratch, 0);
            if (host->call(m, sample, Iface::MediaSample, 13, {scratch}) == hr::S_OK) {
                const GuestAddr mt = static_cast<GuestAddr>(m.read_ptr(scratch).value_or(0));
                if (mt != 0) {
                    const MediaType t = read_media_type(m, mt);
                    const bool x64 = m.cpu_is_64bit();
                    const GuestAddr pb = static_cast<GuestAddr>(m.read_ptr(mt + (x64 ? 80u : 68u)).value_or(0));
                    if (pb != 0) host->mgr().co_task_mem_free_guest(pb);
                    host->mgr().co_task_mem_free_guest(mt);
                    VideoFormat f;
                    if (parse_video(t, f)) {
                        {
                            std::lock_guard<std::mutex> lock(pin_mutex);
                            connected_type = t;
                        }
                        {
                            std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
                            format = f;
                        }
                        if (index == 0) {
                            vmr->terminate_device(m);
                            (void)vmr->initialize_device(m);
                        }
                    }
                }
            }
            (void)m.write_ptr(scratch, 0);
            (void)host->call(m, sample, Iface::MediaSample, 3, {scratch});  // GetPointer
            const GuestAddr data = static_cast<GuestAddr>(m.read_ptr(scratch).value_or(0));
            const u32 length = host->call(m, sample, Iface::MediaSample, 11, {});  // GetActualDataLength
            (void)m.write_u64(scratch, 0);
            (void)m.write_u64(scratch + 8, 0);
            const u32 time_hr = host->call(m, sample, Iface::MediaSample, 5, {scratch, scratch + 8});  // GetTime
            const i64 t0 = static_cast<i64>(m.memory().read_u64(scratch).value_or(0));
            i64 t1 = static_cast<i64>(m.memory().read_u64(scratch + 8).value_or(0));
            host->free_scratch(scratch);
            const bool time_valid = time_hr == hr::S_OK || time_hr == 0x00040270u;  // VFW_S_NO_STOP_TIME
            if (time_hr == 0x00040270u) t1 = t0 + 1;
            (void)VFW_E_SAMPLE_TIME_NOT_SET;
            u32 sflags = 0;
            if (host->call(m, sample, Iface::MediaSample, 7, {}) == hr::S_OK) sflags |= VMR9Sample_SyncPoint;
            const bool preroll = host->call(m, sample, Iface::MediaSample, 9, {}) == hr::S_OK;
            if (host->call(m, sample, Iface::MediaSample, 15, {}) == hr::S_OK) sflags |= VMR9Sample_Discontinuity;
            std::vector<u8> bytes(length);
            if (data != 0 && length != 0) (void)m.memory().read_bytes(data, bytes.data(), length);
            VideoFormat f;
            {
                std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
                f = format;
            }
            std::vector<u8> bgrx;
            const bool converted = to_bgrx(f, bytes, bgrx);
            bool first = false;
            {
                std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
                if (converted) {
                    first = !have_frame;
                    frame = std::move(bgrx);
                    raw = std::move(bytes);
                    have_frame = true;
                }
            }
            vmr->vmr_cv.notify_all();
            ++done;
            // CBaseRenderer: a preroll sample is not shown; only the
            // reference stream (pin 0) drives presentation.
            if (!converted || preroll || index != 0) continue;
            if (vmr->current_state() == 1) {
                // Paused: show the frame and hold the sender until Run,
                // Stop or a flush.
                vmr->present(m, t0, t1, time_valid, sflags | VMR9Sample_Preroll);
                std::unique_lock<std::mutex> lock(vmr->vmr_mutex);
                vmr->vmr_cv.wait(lock, [&] { return vmr->current_state() != 1 || flushing; });
                if (vmr->current_state() != 2 || flushing) continue;
            }
            (void)first;
            // Running: wait for the sample's presentation time on the
            // graph clock (stream time + tStart).
            if (time_valid) {
                i64 base = 0;
                {
                    std::lock_guard<std::mutex> lock(vmr->filter_mutex);
                    base = vmr->start_time;
                }
                const i64 due = base + t0;
                for (;;) {
                    const i64 now = vmr->clock_now(m);
                    if (now < 0 || now >= due) {
                        if (now >= 0) {
                            const double late_ms = static_cast<double>(now - due) / 10000.0;
                            std::lock_guard<std::mutex> lock(vmr->vmr_mutex);
                            vmr->sync_sum += late_ms;
                            vmr->sync_sq += late_ms * late_ms;
                            ++vmr->sync_count;
                        }
                        break;
                    }
                    std::unique_lock<std::mutex> lock(vmr->vmr_mutex);
                    if (vmr->current_state() != 2 || flushing) break;
                    const i64 wait_100ns = std::min<i64>(due - now, 100000);
                    vmr->vmr_cv.wait_for(lock, std::chrono::microseconds(wait_100ns / 10));
                }
                if (vmr->current_state() != 2 || flushing) continue;
            }
            vmr->present(m, t0, t1, time_valid, sflags);
        }
        if (processed != 0) (void)m.write_u32(processed, done);
        return result;
    }
    default:
        return hr::E_NOTIMPL;
    }
}

// ---------------------------------------------------------------- filter

u32 Vmr9Filter::call_other(Marshaler& m, Iface iface, u32 slot, std::span<const u64> args) {
    const auto arg = [&](usize i) { return i < args.size() ? args[i] : 0; };
    const auto ptr = [&](usize i) { return static_cast<GuestAddr>(arg(i)); };
    const auto u32arg = [&](usize i) { return static_cast<u32>(arg(i)); };
    auto streams = vpins();
    const auto stream = [&](u32 id) -> std::shared_ptr<Vmr9InputPin> {
        return id < streams.size() ? streams[id] : nullptr;
    };
    const auto connected = [&](const std::shared_ptr<Vmr9InputPin>& p) {
        if (p == nullptr) return false;
        std::lock_guard<std::mutex> lock(p->pin_mutex);
        return p->peer != 0;
    };

    switch (iface) {
    case Iface::MiscFlags:
        return slot == 3 ? AM_FILTER_MISC_FLAGS_IS_RENDERER : hr::E_NOTIMPL;

    case Iface::MediaSeeking: {
        // CRendererPosPassThru: the upstream output pin's IMediaSeeking.
        GuestAddr upstream = 0;
        {
            std::lock_guard<std::mutex> lock(streams[0]->pin_mutex);
            upstream = streams[0]->peer;
        }
        if (upstream == 0) return hr::E_NOTIMPL;
        const GuestAddr seeking = host->query(m, upstream, sdk::IID_IMediaSeeking);
        if (seeking == 0) return hr::E_NOTIMPL;
        const u32 result = host->call(m, seeking, Iface::MediaSeeking, slot, args);
        (void)host->release(m, seeking);
        return result;
    }

    case Iface::QualProp: {
        const GuestAddr out = ptr(0);
        if (out == 0) return hr::E_POINTER;
        std::lock_guard<std::mutex> lock(vmr_mutex);
        i32 v = 0;
        switch (slot) {
        case 3: v = frames_dropped; break;
        case 4: v = frames_drawn; break;
        case 5: {  // AvgFrameRate: frames per second x 100
            if (present_times.size() >= 2) {
                const double span = static_cast<double>(present_times.back() - present_times.front()) / 1e9;
                if (span > 0) v = static_cast<i32>((present_times.size() - 1) / span * 100.0 + 0.5);
            }
            break;
        }
        case 6: {  // Jitter: std deviation of the frame interval, ms
            if (present_times.size() >= 3) {
                double sum = 0, sq = 0;
                const usize n = present_times.size() - 1;
                for (usize i = 1; i < present_times.size(); ++i) {
                    const double d = static_cast<double>(present_times[i] - present_times[i - 1]) / 1e6;
                    sum += d;
                    sq += d * d;
                }
                const double var = sq / n - (sum / n) * (sum / n);
                v = static_cast<i32>(var > 0 ? std::sqrt(var) + 0.5 : 0);
            }
            break;
        }
        case 7:  // AvgSyncOffset, ms
            v = sync_count ? static_cast<i32>(sync_sum / sync_count) : 0;
            break;
        case 8: {  // DevSyncOffset, ms
            if (sync_count > 1) {
                const double mean = sync_sum / sync_count;
                const double var = sync_sq / sync_count - mean * mean;
                v = static_cast<i32>(var > 0 ? std::sqrt(var) + 0.5 : 0);
            }
            break;
        }
        default: return hr::E_NOTIMPL;
        }
        (void)m.write_u32(out, static_cast<u32>(v));
        return hr::S_OK;
    }

    case Iface::VmrFilterConfig9:
        switch (slot) {
        case 3: {  // SetImageCompositor
            if (any_connected()) return hr::E_FAIL;
            if (ptr(0) == 0) return hr::E_POINTER;
            if (!mixer) return hr::VFW_E_WRONG_STATE;
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED quartz!IVMRFilterConfig9::SetImageCompositor: "
                                     "a custom IVMRImageCompositor9 (the built-in mixer composes)\n");
            }
            return hr::E_NOTIMPL;
        }
        case 4: {  // SetNumberOfStreams(DWORD)
            const u32 n = u32arg(0);
            if (mixer) return hr::E_FAIL;
            if (n > kMaxStreams || n == 0) return hr::E_INVALIDARG;  // 0: inferred
            if (any_connected()) return hr::VFW_E_WRONG_STATE;       // inferred
            rebuild_pins(m, n);
            std::lock_guard<std::mutex> lock(vmr_mutex);
            mixer = true;
            return hr::S_OK;
        }
        case 5: {  // GetNumberOfStreams(DWORD*)
            if (ptr(0) == 0) return hr::E_POINTER;
            (void)m.write_u32(ptr(0), static_cast<u32>(streams.size()));
            return hr::S_OK;
        }
        case 6:    // SetRenderingPrefs(DWORD)
        case 7: {  // GetRenderingPrefs(DWORD*)
            // The default presenter's IVMRImagePresenterConfig9; a custom
            // one is asked for that interface.
            if (mode == VMR9Mode_Renderless) {
                if (presenter == 0) return hr::VFW_E_WRONG_STATE;
                const GuestAddr cfg = host->query(m, presenter, sdk::IID_IVMRImagePresenterConfig9);
                if (cfg == 0) return hr::VFW_E_WRONG_STATE;
                std::vector<u64> a{cfg, arg(0)};
                const u32 r = host->mgr().call_guest_slot(m, cfg, slot == 6 ? 3u : 4u, a.data(), a.size());
                (void)host->release(m, cfg);
                return r;
            }
            if (slot == 6) {
                if ((u32arg(0) & ~RenderPrefs9_Mask) != 0) return hr::E_INVALIDARG;
                render_prefs = u32arg(0);
                return hr::S_OK;
            }
            if (ptr(0) == 0) return hr::E_POINTER;
            (void)m.write_u32(ptr(0), render_prefs);
            return hr::S_OK;
        }
        case 8: {  // SetRenderingMode(DWORD)
            const u32 want = u32arg(0);
            if (want != VMR9Mode_Windowed && want != VMR9Mode_Windowless && want != VMR9Mode_Renderless) {
                return hr::E_INVALIDARG;
            }
            if (any_connected()) return hr::VFW_E_WRONG_STATE;
            std::lock_guard<std::mutex> lock(vmr_mutex);
            // Learn: windowless / renderless cannot go back to windowed (no effect).
            if (want == VMR9Mode_Windowed && mode != VMR9Mode_Windowed) return hr::S_OK;
            mode = want;
            return hr::S_OK;
        }
        case 9:  // GetRenderingMode(DWORD*)
            if (ptr(0) == 0) return hr::E_POINTER;
            (void)m.write_u32(ptr(0), mode);
            return hr::S_OK;
        default:
            return hr::E_NOTIMPL;
        }

    case Iface::VmrSurfaceAllocatorNotify9:
        switch (slot) {
        case 3: {  // AdviseSurfaceAllocator(DWORD_PTR, IVMRSurfaceAllocator9*)
            const GuestAddr alloc = ptr(1);
            if (any_connected()) return hr::VFW_E_WRONG_STATE;  // inferred
            GuestAddr pres = 0;
            if (alloc != 0) {
                (void)host->add_ref(m, alloc);
                pres = host->query(m, alloc, sdk::IID_IVMRImagePresenter9);  // AddRef'd
            }
            GuestAddr old_alloc = 0, old_pres = 0;
            {
                std::lock_guard<std::mutex> lock(vmr_mutex);
                old_alloc = allocator;
                old_pres = presenter;
                allocator = alloc;
                presenter = pres;
                user_id = arg(0);
            }
            if (old_pres != 0) (void)host->release(m, old_pres);
            if (old_alloc != 0) (void)host->release(m, old_alloc);
            return hr::S_OK;
        }
        case 4:    // SetD3DDevice(IDirect3DDevice9*, HMONITOR)
        case 5: {  // ChangeD3DDevice
            const GuestAddr dev = ptr(0);
            if (dev != 0) (void)dcall(m, dev, 1, {});
            GuestAddr old = 0;
            bool reinit = false;
            {
                std::lock_guard<std::mutex> lock(vmr_mutex);
                old = device;
                device = dev;
                monitor = arg(1);
                reinit = slot == 5 && device_initialized;
            }
            if (reinit) {
                // Learn: after a device change the VMR allocates again.
                terminate_device(m);
                (void)initialize_device(m);
            }
            release_guest(m, old);
            return hr::S_OK;
        }
        case 6:  // AllocateSurfaceHelper(VMR9AllocationInfo*, DWORD*, IDirect3DSurface9**)
            return allocate_surfaces(m, ptr(0), ptr(1), ptr(2));
        case 7: {  // NotifyEvent(LONG, LONG_PTR, LONG_PTR): to the graph
            GuestAddr g = 0;
            {
                std::lock_guard<std::mutex> lock(filter_mutex);
                g = graph;
            }
            if (g != 0) host->mgr().filter_graph_post_event(g, u32arg(0), arg(1), arg(2));
            return hr::S_OK;
        }
        default:
            return hr::E_NOTIMPL;
        }

    case Iface::VmrMixerControl9: {
        const bool per_stream = slot <= 8 || slot >= 13;
        std::shared_ptr<Vmr9InputPin> s = per_stream ? stream(u32arg(0)) : nullptr;
        if (!mixer) return VFW_E_VMR_NOT_IN_MIXER_MODE;  // inferred
        if (per_stream && (slot == 4 || slot == 6 || slot == 8) && ptr(1) == 0) return hr::E_POINTER;
        if (per_stream && slot >= 13) {
            // ProcAmp: dwSize first, then the connection, then the hardware.
            if (ptr(1) == 0) return hr::E_POINTER;
            if (s == nullptr) return hr::E_INVALIDARG;
            const u32 size = m.memory().read_u32(ptr(1)).value_or(0);
            if (size != (slot == 15 ? 24u : 24u)) return hr::E_INVALIDARG;
            if (!connected(s)) return hr::VFW_E_NOT_CONNECTED;
            return VFW_E_VMR_NO_PROCAMP_HW;
        }
        if (per_stream && !connected(s)) return hr::VFW_E_NOT_CONNECTED;
        std::lock_guard<std::mutex> lock(vmr_mutex);
        switch (slot) {
        case 3: {  // SetAlpha(DWORD, float)
            float a = 0;
            const u32 bits = u32arg(1);
            std::memcpy(&a, &bits, 4);
            if (!(a >= 0.0f && a <= 1.0f)) return hr::E_INVALIDARG;  // inferred
            s->alpha = a;
            return hr::S_OK;
        }
        case 4: {
            u32 bits = 0;
            std::memcpy(&bits, &s->alpha, 4);
            (void)m.write_u32(ptr(1), bits);
            return hr::S_OK;
        }
        case 5: s->z = u32arg(1); return hr::S_OK;
        case 6: (void)m.write_u32(ptr(1), s->z); return hr::S_OK;
        case 7: {  // SetOutputRect(DWORD, const VMR9NormalizedRect*)
            if (ptr(1) == 0) return hr::E_POINTER;
            float v[4];
            for (int i = 0; i < 4; ++i) {
                const u32 bits = m.memory().read_u32(ptr(1) + i * 4).value_or(0);
                std::memcpy(&v[i], &bits, 4);
            }
            s->out_rect = NormRect{v[0], v[1], v[2], v[3]};
            return hr::S_OK;
        }
        case 8: {
            const float v[4] = {s->out_rect.l, s->out_rect.t, s->out_rect.r, s->out_rect.b};
            for (int i = 0; i < 4; ++i) {
                u32 bits = 0;
                std::memcpy(&bits, &v[i], 4);
                (void)m.write_u32(ptr(1) + i * 4, bits);
            }
            return hr::S_OK;
        }
        case 9: background = u32arg(0); return hr::S_OK;
        case 10:
            if (ptr(0) == 0) return hr::E_POINTER;
            (void)m.write_u32(ptr(0), background);
            return hr::S_OK;
        case 11: {  // SetMixingPrefs: one flag from each of the three groups
            const u32 p = u32arg(0);
            const auto one = [](u32 bits) { return bits != 0 && (bits & (bits - 1)) == 0; };
            if (!one(p & MixerPref9_DecimateMask) || !one(p & MixerPref9_FilteringMask) ||
                !one(p & MixerPref9_RenderTargetMask)) {
                return hr::E_INVALIDARG;  // inferred
            }
            (void)MixerPref9_DynamicMask;
            mixing_prefs = p;
            return hr::S_OK;
        }
        case 12:
            if (ptr(0) == 0) return hr::E_POINTER;
            (void)m.write_u32(ptr(0), mixing_prefs);
            return hr::S_OK;
        default:
            return hr::E_NOTIMPL;
        }
    }

    case Iface::VmrMixerBitmap9: {
        const GuestAddr p = ptr(0);
        if (p == 0) return hr::E_POINTER;
        const bool x64 = m.cpu_is_64bit();
        const GuestAddr o_hdc = x64 ? 8 : 4, o_dds = x64 ? 16 : 8, o_src = x64 ? 24 : 12, o_dst = x64 ? 40 : 28,
                        o_alpha = x64 ? 56 : 44, o_key = x64 ? 60 : 48, o_filter = x64 ? 64 : 52;
        const auto rd = [&](GuestAddr o) { return m.memory().read_u32(p + o).value_or(0); };
        const auto rdf = [&](GuestAddr o) {
            const u32 bits = rd(o);
            float f = 0;
            std::memcpy(&f, &bits, 4);
            return f;
        };
        if (slot == 5) {  // GetAlphaBitmapParameters
            if (!mixer) return hr::VFW_E_WRONG_STATE;
            std::lock_guard<std::mutex> lock(vmr_mutex);
            (void)m.write_u32(p, bitmap.flags);
            (void)m.write_ptr(p + o_hdc, bitmap.hdc);
            (void)m.write_ptr(p + o_dds, bitmap.dds);
            for (int i = 0; i < 4; ++i) (void)m.write_u32(p + o_src + i * 4, static_cast<u32>(bitmap.src[i]));
            const float d[4] = {bitmap.dest.l, bitmap.dest.t, bitmap.dest.r, bitmap.dest.b};
            for (int i = 0; i < 4; ++i) {
                u32 bits = 0;
                std::memcpy(&bits, &d[i], 4);
                (void)m.write_u32(p + o_dst + i * 4, bits);
            }
            u32 bits = 0;
            std::memcpy(&bits, &bitmap.alpha, 4);
            (void)m.write_u32(p + o_alpha, bits);
            (void)m.write_u32(p + o_key, bitmap.key);
            (void)m.write_u32(p + o_filter, bitmap.filter);
            return hr::S_OK;
        }
        AlphaBitmap b;
        b.flags = rd(0);
        b.hdc = m.read_ptr(p + o_hdc).value_or(0);
        b.dds = m.read_ptr(p + o_dds).value_or(0);
        for (int i = 0; i < 4; ++i) b.src[i] = static_cast<i32>(rd(o_src + i * 4));
        b.dest = NormRect{rdf(o_dst), rdf(o_dst + 4), rdf(o_dst + 8), rdf(o_dst + 12)};
        b.alpha = rdf(o_alpha);
        b.key = rd(o_key);
        b.filter = rd(o_filter);
        if (slot == 4) {  // UpdateAlphaBitmapParameters: placement, not the image
            std::lock_guard<std::mutex> lock(vmr_mutex);
            bitmap.flags = (bitmap.flags & (VMR9AlphaBitmap_hDC | VMR9AlphaBitmap_EntireDDS)) |
                           (b.flags & ~(VMR9AlphaBitmap_hDC | VMR9AlphaBitmap_EntireDDS));
            bitmap.dest = b.dest;
            bitmap.alpha = b.alpha;
            bitmap.key = b.key;
            bitmap.filter = b.filter;
            return hr::S_OK;
        }
        // SetAlphaBitmap
        if ((b.flags & VMR9AlphaBitmap_Disable) != 0) {
            std::lock_guard<std::mutex> lock(vmr_mutex);
            bitmap = AlphaBitmap{};
            return hr::S_OK;
        }
        if ((b.flags & VMR9AlphaBitmap_hDC) != 0) {
            if (b.hdc == 0 || b.dds != 0) return hr::E_INVALIDARG;
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED quartz!IVMRMixerBitmap9::SetAlphaBitmap: "
                                     "a GDI device-context source\n");
            }
            return hr::E_NOTIMPL;
        }
        if (b.dds == 0 || b.hdc != 0) return hr::E_INVALIDARG;
        // The surface: D3DPOOL_SYSTEMMEM, X8R8G8B8 or A8R8G8B8 (A8R8G8B8
        // not with a colour key); D3DSURFACE_DESC Format 0, Pool 12,
        // Width 24, Height 28.
        const GuestAddr desc = host->scratch(32);
        (void)dcall(m, static_cast<GuestAddr>(b.dds), kSurfGetDesc, {desc});
        const u32 fmt = m.memory().read_u32(desc).value_or(0);
        const u32 pool = m.memory().read_u32(desc + 12).value_or(0);
        const u32 sw = m.memory().read_u32(desc + 24).value_or(0);
        const u32 sh = m.memory().read_u32(desc + 28).value_or(0);
        host->free_scratch(desc);
        if (pool != D3DPOOL_SYSTEMMEM || (fmt != D3DFMT_X8R8G8B8 && fmt != D3DFMT_A8R8G8B8)) return hr::E_INVALIDARG;
        if (fmt == D3DFMT_A8R8G8B8 && (b.flags & VMR9AlphaBitmap_SrcColorKey) != 0) return hr::E_INVALIDARG;
        i32 src[4] = {0, 0, static_cast<i32>(sw), static_cast<i32>(sh)};
        if ((b.flags & VMR9AlphaBitmap_EntireDDS) == 0) std::memcpy(src, b.src, sizeof(src));
        if (src[0] < 0 || src[1] < 0 || src[2] > static_cast<i32>(sw) || src[3] > static_cast<i32>(sh) ||
            src[2] <= src[0] || src[3] <= src[1]) {
            return hr::E_INVALIDARG;
        }
        if ((b.flags & VMR9AlphaBitmap_FilterMode) != 0 && b.filter != 0 && (b.filter & (b.filter - 1)) != 0) {
            return hr::E_INVALIDARG;
        }
        (void)VMR9AlphaBitmap_SrcRect;
        b.w = static_cast<u32>(src[2] - src[0]);
        b.h = static_cast<u32>(src[3] - src[1]);
        b.pixels.assign(static_cast<usize>(b.w) * b.h * 4, 0);
        b.has_alpha = fmt == D3DFMT_A8R8G8B8;
        const GuestAddr lr = host->scratch(16);
        if (dcall(m, static_cast<GuestAddr>(b.dds), kSurfLockRect, {lr, 0, 0x10 /*D3DLOCK_READONLY*/}) == hr::S_OK) {
            const i32 pitch = static_cast<i32>(m.memory().read_u32(lr).value_or(0));
            const GuestAddr bits = static_cast<GuestAddr>(m.read_ptr(lr + (m.cpu_is_64bit() ? 8u : 4u)).value_or(0));
            for (u32 y = 0; y < b.h && bits != 0; ++y) {
                (void)m.memory().read_bytes(bits + static_cast<GuestAddr>(src[1] + y) * pitch + src[0] * 4u,
                                            b.pixels.data() + static_cast<usize>(y) * b.w * 4, b.w * 4);
            }
            (void)dcall(m, static_cast<GuestAddr>(b.dds), kSurfUnlockRect, {});
        }
        host->free_scratch(lr);
        std::memcpy(b.src, src, sizeof(src));
        std::lock_guard<std::mutex> lock(vmr_mutex);
        bitmap = std::move(b);
        return hr::S_OK;
    }

    case Iface::VmrWindowlessControl9: {
        if (mode != VMR9Mode_Windowless) return hr::VFW_E_WRONG_STATE;
        auto p0 = streams[0];
        VideoFormat f;
        bool is_connected = connected(p0);
        {
            std::lock_guard<std::mutex> lock(vmr_mutex);
            f = p0->format;
        }
        const auto put = [&](GuestAddr at, u32 v) { if (at != 0) (void)m.write_u32(at, v); };
        switch (slot) {
        case 3:  // GetNativeVideoSize: zeros while unconnected (Learn)
            put(ptr(0), is_connected ? f.width : 0);
            put(ptr(1), is_connected ? f.height : 0);
            put(ptr(2), is_connected ? f.aspect_x : 0);
            put(ptr(3), is_connected ? f.aspect_y : 0);
            return hr::S_OK;
        case 4:    // GetMinIdealVideoSize
        case 5:    // GetMaxIdealVideoSize
            put(ptr(0), is_connected ? f.width : 0);
            put(ptr(1), is_connected ? f.height : 0);
            return hr::S_OK;
        case 6: {  // SetVideoPosition(const RECT*, const RECT*): NULL leaves it
            std::lock_guard<std::mutex> lock(vmr_mutex);
            for (int which = 0; which < 2; ++which) {
                const GuestAddr r = ptr(which);
                if (r == 0) continue;
                i32* to = which == 0 ? src_rect : dst_rect;
                for (int i = 0; i < 4; ++i) to[i] = static_cast<i32>(m.memory().read_u32(r + i * 4).value_or(0));
                if (which == 0) src_set = true;
            }
            return hr::S_OK;
        }
        case 7: {  // GetVideoPosition
            std::lock_guard<std::mutex> lock(vmr_mutex);
            const i32 whole[4] = {0, 0, static_cast<i32>(f.width), static_cast<i32>(f.height)};
            for (int i = 0; i < 4; ++i) {
                put(ptr(0) == 0 ? 0 : ptr(0) + i * 4, static_cast<u32>(src_set ? src_rect[i] : whole[i]));
                put(ptr(1) == 0 ? 0 : ptr(1) + i * 4, static_cast<u32>(dst_rect[i]));
            }
            return hr::S_OK;
        }
        case 8:
            if (ptr(0) == 0) return hr::E_POINTER;
            (void)m.write_u32(ptr(0), aspect_mode);
            return hr::S_OK;
        case 9:
            aspect_mode = u32arg(0);
            return hr::S_OK;
        case 10:  // SetVideoClippingWindow(HWND)
            if (arg(0) == 0) return hr::E_INVALIDARG;
            clip_window = arg(0);
            return hr::S_OK;
        case 11: {  // RepaintVideo(HWND, HDC)
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED quartz!IVMRWindowlessControl9::RepaintVideo: "
                                     "drawing into the clipping window\n");
            }
            return hr::E_NOTIMPL;
        }
        case 12:  // DisplayModeChanged
            return hr::S_OK;
        case 13: {  // GetCurrentImage(BYTE**): a packed DIB, CoTaskMem
            if (ptr(0) == 0) return hr::E_POINTER;
            std::vector<u8> img;
            u32 w = 0, h = 0;
            {
                std::lock_guard<std::mutex> lock(vmr_mutex);
                img = last_image;
                w = last_w;
                h = last_h;
            }
            if (img.empty()) return hr::E_FAIL;  // inferred: nothing presented yet
            const GuestAddr dib = host->mgr().co_task_mem_alloc_guest(40 + img.size());
            if (dib == 0) return hr::E_OUTOFMEMORY;
            const u32 hdr[10] = {40, w, h, 1u | (32u << 16), 0, static_cast<u32>(img.size()), 0, 0, 0, 0};
            for (int i = 0; i < 10; ++i) (void)m.write_u32(dib + i * 4, hdr[i]);
            for (u32 y = 0; y < h; ++y) {  // bottom-up DIB rows
                (void)m.memory().write_bytes(dib + 40 + static_cast<GuestAddr>(h - 1 - y) * w * 4,
                                             img.data() + static_cast<usize>(y) * w * 4, w * 4);
            }
            (void)m.write_ptr(ptr(0), dib);
            return hr::S_OK;
        }
        case 14:
            border = u32arg(0);
            return hr::S_OK;
        case 15:
            if (ptr(0) == 0) return hr::E_POINTER;
            (void)m.write_u32(ptr(0), border);
            return hr::S_OK;
        default:
            return hr::E_NOTIMPL;
        }
    }

    case Iface::VmrDeinterlaceControl9: {
        if (!mixer) return VFW_E_VMR_NOT_IN_MIXER_MODE;
        const auto valid_stream = [&](u32 id) { return id < streams.size(); };
        switch (slot) {
        case 3:  // GetNumberOfDeinterlaceModes: no deinterlacing hardware
            if (ptr(0) == 0 || ptr(1) == 0) return hr::E_POINTER;
            return VFW_E_DDRAW_CAPS_NOT_SUITABLE;
        case 4:  // GetDeinterlaceModeCaps
            if (ptr(0) == 0 || ptr(1) == 0 || ptr(2) == 0) return hr::E_POINTER;
            return VFW_E_VMR_NO_DEINTERLACE_HW;
        case 5:    // GetDeinterlaceMode(DWORD, LPGUID): none set
        case 9: {  // GetActualDeinterlaceMode
            if (!valid_stream(u32arg(0))) return hr::E_INVALIDARG;
            if (ptr(1) == 0) return hr::E_POINTER;
            for (int i = 0; i < 16; i += 4) (void)m.write_u32(ptr(1) + i, 0);
            return slot == 5 ? hr::S_FALSE : hr::S_OK;
        }
        case 6: {  // SetDeinterlaceMode(DWORD, LPGUID)
            if (u32arg(0) != 0xFFFFFFFFu && !valid_stream(u32arg(0))) return hr::E_INVALIDARG;
            if (ptr(1) == 0) return hr::E_POINTER;
            Guid g{};
            (void)m.memory().read_bytes(ptr(1), reinterpret_cast<u8*>(&g), 16);
            const Guid null{};
            return guid_eq(g, null) ? hr::S_OK : hr::E_INVALIDARG;  // inferred: no modes exist
        }
        case 7:
            if (ptr(0) == 0) return hr::E_POINTER;
            (void)m.write_u32(ptr(0), deinterlace_prefs);
            return hr::S_OK;
        case 8:
            if ((u32arg(0) & ~DeinterlacePref9_Mask) != 0 || u32arg(0) == 0) return hr::E_INVALIDARG;
            deinterlace_prefs = u32arg(0);
            return hr::S_OK;
        default:
            return hr::E_NOTIMPL;
        }
    }

    case Iface::VmrMonitorConfig9:
        // The default allocator-presenter owns the monitor choice; it is
        // not implemented (windowed / windowless), so it is "not loaded".
        switch (slot) {
        case 4: case 6:
            if (ptr(0) == 0) return hr::E_POINTER;
            return hr::VFW_E_WRONG_STATE;
        case 3:
            if (any_connected()) return hr::VFW_E_WRONG_STATE;
            return hr::VFW_E_WRONG_STATE;
        case 5:
            return hr::VFW_E_WRONG_STATE;
        case 7: {  // GetAvailableMonitors
            if (ptr(2) == 0) return hr::E_POINTER;
            if (ptr(0) != 0 && u32arg(1) == 0) return hr::E_INVALIDARG;
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED quartz!IVMRMonitorConfig9::GetAvailableMonitors\n");
            }
            return hr::E_NOTIMPL;
        }
        default:
            return hr::E_NOTIMPL;
        }

    case Iface::VmrAspectRatioControl9:
        if (slot == 3) {
            if (ptr(0) == 0) return hr::E_POINTER;
            (void)m.write_u32(ptr(0), aspect_mode);
            return hr::S_OK;
        }
        if (slot == 4) {
            if (u32arg(0) > 1) return hr::E_INVALIDARG;  // VMR_ARMODE_NONE / LETTER_BOX
            aspect_mode = u32arg(0);
            return hr::S_OK;
        }
        return hr::E_NOTIMPL;

    default:
        return hr::E_NOTIMPL;
    }
}

}  // namespace

namespace {

bool Vmr9Filter::rebuild_pins(Marshaler& m, u32 n) {
    for (auto& pin : pins) host->discard(pin);
    pins.clear();
    for (u32 i = 0; i < n; ++i) {
        auto pin = std::make_shared<Vmr9InputPin>();
        pin->vmr = this;
        pin->filter = this;
        pin->index = i;
        pin->z = i;  // Learn: the default Z order is the pin creation order
        pin->output = false;
        // MPC-HC and other presenters look the first pin up by this id.
        const std::string digits = std::to_string(i);
        pin->name = u"VMR Input" + std::u16string(digits.begin(), digits.end());
        if (!publish_pin(*host, m, *this, pin,
                         {Iface::VmrPin, Iface::VmrMemInputPin, Iface::VmrVideoStreamControl9,
                          Iface::PinConnection})) {
            return false;
        }
    }
    return true;
}

}  // namespace

GuestAddr create_vmr9(DShowHost& host, Marshaler& m, GuestAddr outer, u32* hr_out) {
    auto filter = std::make_shared<Vmr9Filter>();
    filter->clsid = sdk::CLSID_VideoMixingRenderer9;
    filter->outer = outer;
    std::initializer_list<Iface> ifaces = {
        Iface::BaseFilter, Iface::MiscFlags, Iface::MediaSeeking, Iface::QualProp,
        Iface::VmrFilterConfig9, Iface::VmrSurfaceAllocatorNotify9, Iface::VmrMixerControl9,
        Iface::VmrMixerBitmap9, Iface::VmrWindowlessControl9, Iface::VmrDeinterlaceControl9,
        Iface::VmrMonitorConfig9, Iface::VmrAspectRatioControl9, Iface::InnerUnknown};
    if (!host.publish(m, filter, ifaces)) {
        if (hr_out != nullptr) *hr_out = hr::E_OUTOFMEMORY;
        return 0;
    }
    filter->inner = filter->pointer(Iface::InnerUnknown);
    if (!filter->rebuild_pins(m, kDefaultPins)) {
        if (hr_out != nullptr) *hr_out = hr::E_OUTOFMEMORY;
        return 0;
    }
    if (hr_out != nullptr) *hr_out = hr::S_OK;
    return outer != 0 ? filter->inner : filter->pointer(Iface::BaseFilter);
}

}  // namespace vitreo::winapi::dshow
