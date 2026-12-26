// The Enhanced Video Renderer media sink with its default mixer and
// presenter, replaying mf_m6_session_probe{64,32}.expected == EVR
// (winoracle-gpu's desktop: a 1978x1018 display, the probe's 336x288 window)
// in the probe's order (tools/oracle_probe/ mf_m6_evr_sections.c evr_body),
// then the host end: frames presented into the window overlay at their times,
// the destination following the window, nothing presented without a window.
#include "mf_session_harness.hpp"
#include "mf_oracle_replay.hpp"

#include <map>
#include <sstream>

#include "winapi/media/evr/evr_media_sink.hpp"
#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "vitreo/graphics_iids.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <sstream>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

namespace ms = vitreo::winapi::mfsession;
using namespace vitreo::winapi::mfguid;
constexpr u32 kNoWait = 1;
enum : u32 { GetCharacteristics = 3, AddStreamSink, RemoveStreamSink, GetStreamSinkCount, GetStreamSinkByIndex,
             GetStreamSinkById, SetPresentationClock, GetPresentationClock, SinkShutdown };
enum : u32 { SsGetEvent = 3, SsGetMediaTypeHandler = 9, SsProcessSample = 10, SsPlaceMarker = 11, SsFlush = 12 };
enum : u32 { HIsSupported = 3, HGetCount = 4, HGetByIndex = 5, HSetCurrent = 6, HGetCurrent = 7, HGetMajor = 8 };
enum : u32 { ActivateObject = 33, ShutdownObject = 34 };
// IMFVideoDisplayControl (evr.h).
enum : u32 { DcNative = 3, DcIdeal, DcSetPos, DcGetPos, DcSetMode, DcGetMode, DcSetWindow, DcGetWindow, DcRepaint,
             DcImage, DcSetBorder, DcGetBorder, DcSetPrefs, DcGetPrefs, DcSetFull, DcGetFull };
// IMFVideoMixerControl2, IMFVideoProcessor, IMFVideoMixerBitmap (evr9.h).
enum : u32 { McSetZ = 3, McGetZ, McSetRect, McGetRect, McSetPrefs, McGetPrefs };
enum : u32 { VpModes = 3, VpCaps, VpGetMode, VpSetMode, VpAmpRange, VpAmpValues, VpSetAmp, VpFilterRange,
             VpGetFilter, VpSetFilter, VpGetBg, VpSetBg };
enum : u32 { AbSet = 3, AbClear, AbUpdate, AbGet };

constexpr u64 kWindow = 0x10010, kNotAWindow = 0x12345678, kDc = 0x5000;

class EvrSinkTest : public MfSessionFixture {
protected:
    void SetUp() override {
        MfSessionFixture::SetUp();
        rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
        auto& s = mgr.runtime().services;
        s.display_size = [](i32& w, i32& h) {
            w = 1978;
            h = 1018;
            return true;
        };
        s.client_size = [this](u64 hwnd, i32& w, i32& h) {
            std::lock_guard<std::mutex> lock(win_mu);
            auto it = windows.find(hwnd);
            if (it == windows.end()) return false;
            w = it->second.first;
            h = it->second.second;
            return true;
        };
        s.present_video = [this](u64 hwnd, const u8* rgba, i32 w, i32 h, i32 dl, i32 dt, i32 dw, i32 dh) {
            std::lock_guard<std::mutex> lock(win_mu);
            Presented p{hwnd, w, h, dl, dt, dw, dh, {}};
            p.px.assign(rgba, rgba + static_cast<usize>(w) * static_cast<usize>(h) * 4);
            presented.push_back(std::move(p));
        };
        s.hide_video = [this](u64 hwnd) {
            std::lock_guard<std::mutex> lock(win_mu);
            hidden.push_back(hwnd);
        };
        s.read_dc_bitmap = [](u64 hdc, i32& w, i32& h, std::vector<u8>& px) {
            if (hdc != kDc) return false;
            w = 32;
            h = 16;
            px.assign(32 * 16 * 4, 0x40);
            return true;
        };
        // The probe's 336x288 overlapped window: a 320x249 client area
        // (recorded == EVR session "ready GetVideoPosition ... dst 0,0,320,249").
        windows[kWindow] = {320, 249};
    }
    struct Presented {
        u64 hwnd;
        i32 w, h, dl, dt, dw, dh;
        std::vector<u8> px;
    };
    std::mutex win_mu;
    std::map<u64, std::pair<i32, i32>> windows;
    std::vector<Presented> presented;
    std::vector<u64> hidden;
    usize presented_count() {
        std::lock_guard<std::mutex> lock(win_mu);
        return presented.size();
    }

    Recording rec;
    std::string sec{"EVR"};
    void T(const std::string& name, u32 got) {
        const Row r = rec.row(name, sec);
        EXPECT_EQ(got, r.hr) << r.line;
    }
    void T(const std::string& name, u32 got, const std::string& rest) {
        const Row r = rec.row(name, sec);
        EXPECT_EQ(got, r.hr) << r.line;
        EXPECT_EQ(rest, r.rest) << r.line;
    }
    void F(const std::string& name, const std::string& value) {
        for (const auto& l : rec.section(sec)) {
            if (l.rfind(name + ": ", 0) == 0) {
                EXPECT_EQ(value, l.substr(name.size() + 2)) << l;
                return;
            }
        }
        ADD_FAILURE() << "no recorded fact '" << name << "' in " << sec;
    }
    /// The probe's rp_iid for a GUID it has no name for.
    static std::string guid_text(const MfGuid& g) {
        char b[64];
        std::snprintf(b, sizeof b, "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", g.data1, g.data2, g.data3, g.data4[0],
                      g.data4[1], g.data4[2], g.data4[3], g.data4[4], g.data4[5], g.data4[6], g.data4[7]);
        return b;
    }
    static std::string fmt(const char* f, ...) {
        char b[512];
        va_list ap;
        va_start(ap, f);
        std::vsnprintf(b, sizeof b, f, ap);
        va_end(ap);
        return b;
    }
    std::string guid_name(const MfGuid& g) {
        if (g == MFMediaType_Video) return "MFMediaType_Video";
        return "?";
    }
    GuestAddr put_rect(i32 l, i32 t, i32 r, i32 b) {
        const GuestAddr at = alloc(16);
        const i32 v[4] = {l, t, r, b};
        EXPECT_TRUE(memory.write_bytes(at, reinterpret_cast<const u8*>(v), 16).is_ok());
        return at;
    }
    GuestAddr put_nrect(float l, float t, float r, float b) {
        const GuestAddr at = alloc(16);
        const float v[4] = {l, t, r, b};
        EXPECT_TRUE(memory.write_bytes(at, reinterpret_cast<const u8*>(v), 16).is_ok());
        return at;
    }
    std::string rect_text(GuestAddr at) {
        i32 v[4];
        EXPECT_TRUE(memory.read_bytes(at, reinterpret_cast<u8*>(v), 16).is_ok());
        return fmt("%d,%d,%d,%d", v[0], v[1], v[2], v[3]);
    }
    std::string nrect_text(GuestAddr at) {
        float v[4];
        EXPECT_TRUE(memory.read_bytes(at, reinterpret_cast<u8*>(v), 16).is_ok());
        return fmt("%.3f,%.3f,%.3f,%.3f", static_cast<double>(v[0]), static_cast<double>(v[1]),
                   static_cast<double>(v[2]), static_cast<double>(v[3]));
    }
    GuestAddr filled(usize n, u8 v) {
        const GuestAddr at = alloc(n);
        fill(at, n, v);
        return at;
    }
    /// A float argument at position @p index (1-based after this): xmm on
    /// x64, the stack slot's bits on x86.
    void set_float_arg(std::vector<u64>& args, usize index, float v) {
        u32 bits = 0;
        std::memcpy(&bits, &v, 4);
        args[index - 1] = bits;
        cpu.sse.xmm[index].u32_[0] = bits;
    }
    float rdf(GuestAddr at) {
        const u32 b = rd32(at);
        float f = 0;
        std::memcpy(&f, &b, 4);
        return f;
    }

    /// The probe's evr_video_type: subtype, frame size (when @p size), PAR
    /// (0 none, 1 1:1, 2 12:11), progressive, 30 fps; ALL_SAMPLES_INDEPENDENT
    /// when @p independent (the probe never sets it in == EVR).
    GuestAddr video_type(const MfGuid& sub, u32 w, u32 h, bool size, int par, bool independent = false) {
        auto t = std::make_shared<MfMediaTypeObject>(mgr.runtime());
        const GuestAddr cell = mgr.table().create(marshaler, t, MfIface::MediaType);
        t->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, MFMediaType_Video);
        t->attrs.set_guid(marshaler, MF_MT_SUBTYPE, sub);
        if (size) t->attrs.set_u64(marshaler, MF_MT_FRAME_SIZE, (static_cast<u64>(w) << 32) | h);
        if (par) t->attrs.set_u64(marshaler, MF_MT_PIXEL_ASPECT_RATIO, par == 2 ? (12ull << 32) | 11 : (1ull << 32) | 1);
        t->attrs.set_u32(marshaler, MF_MT_INTERLACE_MODE, 2);
        t->attrs.set_u64(marshaler, MF_MT_FRAME_RATE, (30ull << 32) | 1);
        if (independent) t->attrs.set_u32(marshaler, MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        return cell;
    }
    /// The probe's evr_nv12_sample (mid grey unless @p y given).
    GuestAddr nv12_sample(u32 w, u32 h, i64 t, u8 y = 0x80) {
        GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.samples().create(marshaler, out), S_OK_HR);
        const GuestAddr s = static_cast<GuestAddr>(rd_ptr(out));
        auto so = mgr.table().find_as<MfSampleObject>(s);
        const u32 size = w * h * 3 / 2;
        out = out_ptr();
        EXPECT_EQ(mgr.buffers().create_memory(marshaler, size, out), S_OK_HR);
        const GuestAddr b = static_cast<GuestAddr>(rd_ptr(out));
        auto bo = mgr.table().find_as<MfMemoryBuffer>(b);
        fill(bo->data(), w * h, y);
        fill(bo->data() + w * h, w * h / 2, 0x80);
        EXPECT_EQ(bo->set_current_length(size), S_OK_HR);
        so->add_buffer(marshaler, b);
        (void)mgr.table().release(marshaler, b);
        so->set_sample_time(t);
        so->set_sample_duration(333333);
        return s;
    }
    std::string stream_events(GuestAddr ss) {
        std::string out;
        static const std::map<u32, std::string> names = {
            {ms::kMEStreamSinkStarted, "MEStreamSinkStarted"}, {ms::kMEStreamSinkStopped, "MEStreamSinkStopped"},
            {ms::kMEStreamSinkPaused, "MEStreamSinkPaused"}, {ms::kMEStreamSinkMarker, "MEStreamSinkMarker"},
            {ms::kMEStreamSinkRequestSample, "MEStreamSinkRequestSample"}, {ms::kMEStreamSinkPrerolled, "MEStreamSinkPrerolled"},
            {ms::kMEQualityNotify, "MEQualityNotify"}, {ms::kMEError, "MEError"}};
        for (int i = 0; i < 64; ++i) {
            const GuestAddr p = out_ptr();
            if (hr(MfIface::StreamSink, ss, SsGetEvent, {kNoWait, p}) != S_OK_HR) break;
            const GuestAddr ev = static_cast<GuestAddr>(rd_ptr(p));
            auto e = mgr.table().find_as<MfMediaEventObject>(ev);
            if (!out.empty()) out += ",";
            out += (names.count(e->type()) ? names.at(e->type()) : std::to_string(e->type())) + fmt("(%08x)", e->status());
            (void)mgr.table().release(marshaler, ev);
        }
        return out.empty() ? "none" : out;
    }
    /// IMFGetService::GetService on @p obj (an @p iface cell); one reference in *cell.
    u32 svc(MfIface iface, GuestAddr obj, const MfGuid& service, const MfGuid& iid, GuestAddr* cell) {
        auto [hq, gs] = qi(iface, obj, ms::IID_IMFGetService);
        if (hq != S_OK_HR) return hq;
        const GuestAddr out = out_ptr();
        const u32 h = hr(MfIface::GetService, gs, 3, {put_guid(service), put_guid(iid), out});
        (void)mgr.table().release(marshaler, gs);
        if (cell) *cell = h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
        return h;
    }
    void rel(GuestAddr p) {
        if (p) (void)mgr.table().release(marshaler, p);
    }

    // ---- the probe's helpers -----------------------------------------------------
    void type_list(const std::string& prefix, GuestAddr h) {
        const GuestAddr n = filled(4, 0xCC);
        const u32 hc = hr(MfIface::MediaTypeHandler, h, HGetCount, {n});
        T(prefix + " GetMediaTypeCount", hc, std::to_string(rd32(n)));
        const GuestAddr o = out_ptr();
        const u32 h0 = hr(MfIface::MediaTypeHandler, h, HGetByIndex, {0, o});
        F(prefix + " types", h0 == S_OK_HR ? "set" : fmt("[0]%08x", h0));
        if (h0 == S_OK_HR) rel(static_cast<GuestAddr>(rd_ptr(o)));
    }
    void supported_rows(const std::string& prefix, GuestAddr h) {
        const std::vector<std::pair<MfGuid, const char*>> subs = {
            {MFVideoFormat_NV12, "NV12"}, {mft::MFVideoFormat_YUY2, "YUY2"}, {mft::MFVideoFormat_YV12, "YV12"},
            {mft::MFVideoFormat_IYUV, "IYUV"}, {mft::MFVideoFormat_I420, "I420"}, {mft::MFVideoFormat_UYVY, "UYVY"},
            {mft::MFVideoFormat_AYUV, "AYUV"}, {mft::MFVideoFormat_P010, "P010"}, {MFVideoFormat_RGB32, "RGB32"},
            {MFVideoFormat_ARGB32, "ARGB32"}, {MFVideoFormat_RGB24, "RGB24"}, {MFVideoFormat_RGB565, "RGB565"},
            {MFVideoFormat_RGB555, "RGB555"}, {MFVideoFormat_RGB8, "RGB8"}, {mft::MFVideoFormat_H264, "H264"}};
        for (const auto& [g, n] : subs) {
            const GuestAddr t = video_type(g, 176, 144, true, 1);
            const GuestAddr closest = out_ptr();
            const u32 h1 = hr(MfIface::MediaTypeHandler, h, HIsSupported, {t, closest});
            T(prefix + " IsMediaTypeSupported " + n + " 176x144", h1,
              untouched_ptr(closest) ? "closest unchanged" : (rd_ptr(closest) ? "closest set" : "closest null"));
            rel(t);
        }
        GuestAddr t = video_type(MFVideoFormat_NV12, 0, 0, false, 0);
        T(prefix + " IsMediaTypeSupported NV12 no frame size", hr(MfIface::MediaTypeHandler, h, HIsSupported, {t, 0}));
        rel(t);
        t = video_type(MFVideoFormat_NV12, 175, 143, true, 1);
        T(prefix + " IsMediaTypeSupported NV12 175x143", hr(MfIface::MediaTypeHandler, h, HIsSupported, {t, 0}));
        rel(t);
        t = video_type(MFVideoFormat_NV12, 176, 144, true, 0);
        T(prefix + " IsMediaTypeSupported NV12 no PAR", hr(MfIface::MediaTypeHandler, h, HIsSupported, {t, 0}));
        rel(t);
        auto a = std::make_shared<MfMediaTypeObject>(mgr.runtime());
        t = mgr.table().create(marshaler, a, MfIface::MediaType);
        a->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        a->attrs.set_guid(marshaler, MF_MT_SUBTYPE, MFAudioFormat_PCM);
        T(prefix + " IsMediaTypeSupported audio", hr(MfIface::MediaTypeHandler, h, HIsSupported, {t, 0}));
        rel(t);
        T(prefix + " IsMediaTypeSupported(NULL)", hr(MfIface::MediaTypeHandler, h, HIsSupported, {0, 0}));
    }
    void display_rows(const std::string& prefix, GuestAddr dc, u64 hwnd) {
        GuestAddr n = filled(8, 0xFF), ar = filled(8, 0xFF);
        u32 h = hr(MfIface::VideoDisplayControl, dc, DcNative, {n, ar});
        T(prefix + " GetNativeVideoSize", h,
          fmt("%dx%d ar %dx%d", static_cast<i32>(rd32(n)), static_cast<i32>(rd32(n + 4)), static_cast<i32>(rd32(ar)),
              static_cast<i32>(rd32(ar + 4))));
        n = filled(8, 0xFF);
        ar = filled(8, 0xFF);
        h = hr(MfIface::VideoDisplayControl, dc, DcIdeal, {n, ar});
        T(prefix + " GetIdealVideoSize", h,
          fmt("min %dx%d max %dx%d", static_cast<i32>(rd32(n)), static_cast<i32>(rd32(n + 4)), static_cast<i32>(rd32(ar)),
              static_cast<i32>(rd32(ar + 4))));
        const GuestAddr s = put_nrect(-1, -1, -1, -1), d = put_rect(-1, -1, -1, -1);
        h = hr(MfIface::VideoDisplayControl, dc, DcGetPos, {s, d});
        T(prefix + " GetVideoPosition", h, "src " + nrect_text(s) + " dst " + rect_text(d));
        GuestAddr v = filled(4, 0xCC);
        h = hr(MfIface::VideoDisplayControl, dc, DcGetMode, {v});
        T(prefix + " GetAspectRatioMode", h, std::to_string(rd32(v)));
        const GuestAddr w = out_ptr();
        h = hr(MfIface::VideoDisplayControl, dc, DcGetWindow, {w});
        const u64 got = rd_ptr(w);
        T(prefix + " GetVideoWindow", h,
          untouched_ptr(w) ? "unchanged" : (got == hwnd ? (hwnd ? "probe window" : "null") : (got ? "other" : "null")));
        v = filled(4, 0xCC);
        h = hr(MfIface::VideoDisplayControl, dc, DcGetBorder, {v});
        T(prefix + " GetBorderColor", h, fmt("%08x", rd32(v)));
        v = filled(4, 0xCC);
        h = hr(MfIface::VideoDisplayControl, dc, DcGetPrefs, {v});
        T(prefix + " GetRenderingPrefs", h, fmt("%08x", rd32(v)));
        v = filled(4, 0xCC);
        h = hr(MfIface::VideoDisplayControl, dc, DcGetFull, {v});
        T(prefix + " GetFullscreen", h, std::to_string(static_cast<i32>(rd32(v))));
    }
    void display_setters(const std::string& prefix, GuestAddr dc) {
        const GuestAddr src = put_nrect(0.25f, 0.25f, 0.75f, 0.75f), bad = put_nrect(0.5f, 0.5f, 0.25f, 0.75f),
                        over = put_nrect(0, 0, 1.5f, 1);
        const GuestAddr dst = put_rect(10, 20, 170, 140), inv = put_rect(50, 50, 10, 10);
        T(prefix + " SetVideoWindow(probe)", hr(MfIface::VideoDisplayControl, dc, DcSetWindow, {kWindow}));
        T(prefix + " SetVideoWindow(not a window)", hr(MfIface::VideoDisplayControl, dc, DcSetWindow, {kNotAWindow}));
        T(prefix + " SetVideoWindow(probe) again", hr(MfIface::VideoDisplayControl, dc, DcSetWindow, {kWindow}));
        T(prefix + " SetVideoPosition(NULL, NULL)", hr(MfIface::VideoDisplayControl, dc, DcSetPos, {0, 0}));
        T(prefix + " SetVideoPosition(src, dst)", hr(MfIface::VideoDisplayControl, dc, DcSetPos, {src, dst}));
        GuestAddr gs = alloc(16), gd = alloc(16);
        u32 h = hr(MfIface::VideoDisplayControl, dc, DcGetPos, {gs, gd});
        T(prefix + " GetVideoPosition after set", h, "src " + nrect_text(gs) + " dst " + rect_text(gd));
        T(prefix + " SetVideoPosition(inverted src)", hr(MfIface::VideoDisplayControl, dc, DcSetPos, {bad, 0}));
        T(prefix + " SetVideoPosition(src beyond 1)", hr(MfIface::VideoDisplayControl, dc, DcSetPos, {over, 0}));
        T(prefix + " SetVideoPosition(inverted dst)", hr(MfIface::VideoDisplayControl, dc, DcSetPos, {0, inv}));
        T(prefix + " SetVideoPosition(NULL src, dst)", hr(MfIface::VideoDisplayControl, dc, DcSetPos, {0, dst}));
        gs = alloc(16);
        gd = alloc(16);
        h = hr(MfIface::VideoDisplayControl, dc, DcGetPos, {gs, gd});
        T(prefix + " GetVideoPosition after NULL src", h, "src " + nrect_text(gs) + " dst " + rect_text(gd));
        T(prefix + " GetVideoPosition(NULL, NULL)", hr(MfIface::VideoDisplayControl, dc, DcGetPos, {0, 0}));
        for (u32 mode = 0; mode <= 8; mode = mode ? mode << 1 : 1) {
            const u32 hs = hr(MfIface::VideoDisplayControl, dc, DcSetMode, {mode});
            const GuestAddr back = filled(4, 0xCC);
            (void)hr(MfIface::VideoDisplayControl, dc, DcGetMode, {back});
            T(prefix + fmt(" SetAspectRatioMode %u", mode), hs, "now " + std::to_string(rd32(back)));
        }
        T(prefix + " SetAspectRatioMode PreservePicture|PreservePixel", hr(MfIface::VideoDisplayControl, dc, DcSetMode, {3}));
        T(prefix + " SetAspectRatioMode 0x20", hr(MfIface::VideoDisplayControl, dc, DcSetMode, {0x20}));
        T(prefix + " SetAspectRatioMode PreservePicture", hr(MfIface::VideoDisplayControl, dc, DcSetMode, {1}));
        T(prefix + " SetBorderColor 0x00ff0000", hr(MfIface::VideoDisplayControl, dc, DcSetBorder, {0x00ff0000}));
        const GuestAddr c = filled(4, 0);
        (void)hr(MfIface::VideoDisplayControl, dc, DcGetBorder, {c});
        F(prefix + " border after set", fmt("%08x", rd32(c)));
        T(prefix + " SetBorderColor 0xff000000", hr(MfIface::VideoDisplayControl, dc, DcSetBorder, {0xff000000u}));
        T(prefix + " SetBorderColor 0", hr(MfIface::VideoDisplayControl, dc, DcSetBorder, {0}));
        T(prefix + " SetRenderingPrefs DoNotRenderBorder", hr(MfIface::VideoDisplayControl, dc, DcSetPrefs, {1}));
        T(prefix + " SetRenderingPrefs 0x80", hr(MfIface::VideoDisplayControl, dc, DcSetPrefs, {0x80}));
        T(prefix + " SetRenderingPrefs 0", hr(MfIface::VideoDisplayControl, dc, DcSetPrefs, {0}));
        T(prefix + " SetFullscreen(TRUE)", hr(MfIface::VideoDisplayControl, dc, DcSetFull, {1}));
        T(prefix + " SetFullscreen(FALSE)", hr(MfIface::VideoDisplayControl, dc, DcSetFull, {0}));
        {
            const GuestAddr bih = filled(40, 0);
            (void)memory.write_u32(bih, 40);
            const GuestAddr dib = out_ptr(), cb = filled(4, 0xCC), ts = alloc(8);
            (void)memory.write_u64(ts, static_cast<u64>(-7));
            h = hr(MfIface::VideoDisplayControl, dc, DcImage, {bih, dib, cb, ts});
            T(prefix + " GetCurrentImage", h,
              fmt("%dx%d bits %u comp %u image %u cb %u ts %lld", static_cast<i32>(rd32(bih + 4)),
                  static_cast<i32>(rd32(bih + 8)), rd32(bih + 12) >> 16, rd32(bih + 16), rd32(bih + 20), rd32(cb),
                  static_cast<long long>(rd64(ts))));
            (void)memory.write_u32(bih, 0);
            T(prefix + " GetCurrentImage(biSize 0)", hr(MfIface::VideoDisplayControl, dc, DcImage, {bih, dib, cb, ts}));
        }
        T(prefix + " RepaintVideo", hr(MfIface::VideoDisplayControl, dc, DcRepaint));
    }
    void mixer_rows(const std::string& prefix, GuestAddr sink) {
        GuestAddr mc = 0, vp = 0, mb = 0, pm = 0;
        T(prefix + " mixer control",
          svc(MfIface::MediaSink, sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFVideoMixerControl2, &mc));
        if (mc) {
            GuestAddr z = filled(4, 0xCC);
            u32 h = hr(MfIface::VideoMixerControl2, mc, McGetZ, {0, z});
            T(prefix + " GetStreamZOrder(0)", h, std::to_string(rd32(z)));
            T(prefix + " SetStreamZOrder(0, 0)", hr(MfIface::VideoMixerControl2, mc, McSetZ, {0, 0}));
            T(prefix + " SetStreamZOrder(0, 1)", hr(MfIface::VideoMixerControl2, mc, McSetZ, {0, 1}));
            T(prefix + " SetStreamZOrder(1, 1)", hr(MfIface::VideoMixerControl2, mc, McSetZ, {1, 1}));
            z = filled(4, 0xCC);
            h = hr(MfIface::VideoMixerControl2, mc, McGetZ, {1, z});
            T(prefix + " GetStreamZOrder(1)", h, rd32(z) == 0xCCCCCCCCu ? "unchanged" : std::to_string(rd32(z)));
            GuestAddr r = put_nrect(-1, -1, -1, -1);
            h = hr(MfIface::VideoMixerControl2, mc, McGetRect, {0, r});
            T(prefix + " GetStreamOutputRect(0)", h, nrect_text(r));
            const GuestAddr half = put_nrect(0, 0, 0.5f, 0.5f), bad = put_nrect(0.5f, 0, 0.25f, 1);
            T(prefix + " SetStreamOutputRect(0, half)", hr(MfIface::VideoMixerControl2, mc, McSetRect, {0, half}));
            T(prefix + " SetStreamOutputRect(0, inverted)", hr(MfIface::VideoMixerControl2, mc, McSetRect, {0, bad}));
            r = put_nrect(-1, -1, -1, -1);
            h = hr(MfIface::VideoMixerControl2, mc, McGetRect, {0, r});
            T(prefix + " GetStreamOutputRect(0) after", h, nrect_text(r));
            T(prefix + " SetStreamOutputRect(5, half)", hr(MfIface::VideoMixerControl2, mc, McSetRect, {5, half}));
            T(prefix + " SetStreamOutputRect(0, NULL)", hr(MfIface::VideoMixerControl2, mc, McSetRect, {0, 0}));
            GuestAddr p = filled(4, 0xCC);
            h = hr(MfIface::VideoMixerControl2, mc, McGetPrefs, {p});
            T(prefix + " GetMixingPrefs", h, std::to_string(rd32(p)));
            T(prefix + " SetMixingPrefs 0x20", hr(MfIface::VideoMixerControl2, mc, McSetPrefs, {0x20}));
            p = filled(4, 0xCC);
            h = hr(MfIface::VideoMixerControl2, mc, McGetPrefs, {p});
            T(prefix + " GetMixingPrefs after", h, std::to_string(rd32(p)));
            T(prefix + " SetMixingPrefs 0", hr(MfIface::VideoMixerControl2, mc, McSetPrefs, {0}));
            rel(mc);
        }
        T(prefix + " video processor", svc(MfIface::MediaSink, sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFVideoProcessor, &vp));
        if (vp) {
            GuestAddr n = filled(4, 0xCC);
            const GuestAddr modes = out_ptr();
            u32 h = hr(MfIface::VideoProcessor, vp, VpModes, {n, modes});
            T(prefix + " GetAvailableVideoProcessorModes", h, std::to_string(rd32(n)));
            const GuestAddr mode = alloc(16);
            h = hr(MfIface::VideoProcessor, vp, VpGetMode, {mode});
            T(prefix + " GetVideoProcessorMode", h, h == S_OK_HR ? "?" : "-");
            const GuestAddr caps = filled(64, 0xCC);
            h = hr(MfIface::VideoProcessor, vp, VpCaps, {put_guid(MfGuid{}), caps});
            // DXVA2_VideoProcessorCaps: DeviceCaps 0, InputPool 4, ...,
            // VideoProcessorOperations 16, ProcAmpControlCaps 24, ...,
            // NoiseFilterTechnology 32 (dxva2api.h).
            T(prefix + " GetVideoProcessorCaps(progressive)", h,
              fmt("pool %u ops %08x procamp %08x filters %08x", rd32(caps + 4), rd32(caps + 16), rd32(caps + 24),
                  rd32(caps + 32)));
            GuestAddr bg = filled(4, 0xCC);
            h = hr(MfIface::VideoProcessor, vp, VpGetBg, {bg});
            T(prefix + " GetBackgroundColor", h, std::to_string(rd32(bg)));
            T(prefix + " SetBackgroundColor", hr(MfIface::VideoProcessor, vp, VpSetBg, {0x00102030}));
            bg = filled(4, 0xCC);
            h = hr(MfIface::VideoProcessor, vp, VpGetBg, {bg});
            T(prefix + " GetBackgroundColor after", h, std::to_string(rd32(bg)));
            for (u32 k = 1; k <= 8; k <<= 1) {
                const GuestAddr vr = filled(16, 0);
                h = hr(MfIface::VideoProcessor, vp, VpAmpRange, {k, vr});
                // DXVA2_ValueRange: four DXVA2_Fixed32 {USHORT Fraction; SHORT Value}.
                auto fx = [&](GuestAddr at) {
                    const u32 v = rd32(at);
                    return fmt("%d.%u", static_cast<i16>(v >> 16), v & 0xffff);
                };
                T(prefix + fmt(" GetProcAmpRange(%u)", k), h,
                  "min " + fx(vr) + " max " + fx(vr + 4) + " def " + fx(vr + 8) + " step " + fx(vr + 12));
            }
            const GuestAddr pa = filled(16, 0xCC);
            h = hr(MfIface::VideoProcessor, vp, VpAmpValues, {0xF, pa});
            auto fx = [&](GuestAddr at) {
                const u32 v = rd32(at);
                return fmt("%d.%u", static_cast<i16>(v >> 16), v & 0xffff);
            };
            T(prefix + " GetProcAmpValues(all)", h, fx(pa) + " " + fx(pa + 4) + " " + fx(pa + 8) + " " + fx(pa + 12));
            const GuestAddr vr = filled(16, 0);
            h = hr(MfIface::VideoProcessor, vp, VpFilterRange, {1, vr});  // DXVA2_NoiseFilterLumaLevel
            T(prefix + " GetFilteringRange(NoiseFilterLumaLevel)", h,
              fmt("min %d max %d", static_cast<i16>(rd32(vr) >> 16), static_cast<i16>(rd32(vr + 4) >> 16)));
            rel(vp);
        }
        T(prefix + " mixer bitmap", svc(MfIface::MediaSink, sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFVideoMixerBitmap, &mb));
        if (mb) {
            GuestAddr p = filled(48, 0xCC);
            u32 h = hr(MfIface::VideoMixerBitmap, mb, AbGet, {p});
            T(prefix + " GetAlphaBitmapParameters before", h, fmt("flags %08x", rd32(p)));
            T(prefix + " ClearAlphaBitmap before", hr(MfIface::VideoMixerBitmap, mb, AbClear));
            // MFVideoAlphaBitmap: GetBitmapFromDC, the hdc, the params.
            const u32 po = is64 ? 16 : 8;
            const GuestAddr ab = filled(po + 48, 0);
            (void)memory.write_u32(ab, 1);
            (void)marshaler.write_ptr(ab + (is64 ? 8 : 4), kDc);
            (void)memory.write_u32(ab + po, 0x4 | 0x8 | 0x20);
            const i32 sr[4] = {0, 0, 32, 16};
            const float dr[4] = {0.1f, 0.1f, 0.4f, 0.3f};
            const float alpha = 0.5f;
            (void)memory.write_bytes(ab + po + 8, reinterpret_cast<const u8*>(sr), 16);
            (void)memory.write_bytes(ab + po + 24, reinterpret_cast<const u8*>(dr), 16);
            (void)memory.write_bytes(ab + po + 40, reinterpret_cast<const u8*>(&alpha), 4);
            T(prefix + " SetAlphaBitmap(hdc)", hr(MfIface::VideoMixerBitmap, mb, AbSet, {ab}));
            p = filled(48, 0xCC);
            h = hr(MfIface::VideoMixerBitmap, mb, AbGet, {p});
            T(prefix + " GetAlphaBitmapParameters after", h,
              fmt("flags %08x src %s dst %s alpha %.2f", rd32(p), rect_text(p + 8).c_str(), nrect_text(p + 24).c_str(),
                  static_cast<double>(rdf(p + 40))));
            const float two = 2.0f;
            (void)memory.write_bytes(p + 40, reinterpret_cast<const u8*>(&two), 4);
            T(prefix + " UpdateAlphaBitmapParameters(alpha 2)", hr(MfIface::VideoMixerBitmap, mb, AbUpdate, {p}));
            T(prefix + " ClearAlphaBitmap", hr(MfIface::VideoMixerBitmap, mb, AbClear));
            rel(mb);
        }
        T(prefix + " position mapper",
          svc(MfIface::MediaSink, sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoPositionMapper, &pm));
        if (pm) {
            auto map = [&](float x, float y, u32 out_index, const std::string& name) {
                const GuestAddr px = put_f(-1), py = put_f(-1);
                std::vector<u64> a{0, 0, out_index, 0, px, py};
                set_float_arg(a, 1, x);
                set_float_arg(a, 2, y);
                const u32 h = hr(MfIface::VideoPositionMapper, pm, 3, a);
                T(prefix + " " + name, h, fmt("%.3f,%.3f", static_cast<double>(rdf(px)), static_cast<double>(rdf(py))));
            };
            map(0.5f, 0.5f, 0, "map (0.5,0.5)");
            map(0.1f, 0.9f, 0, "map (0.1,0.9)");
            map(0.5f, 0.5f, 1, "map stream 1");
            rel(pm);
        }
    }
    GuestAddr put_f(float v) {
        const GuestAddr at = alloc(4);
        u32 b = 0;
        std::memcpy(&b, &v, 4);
        (void)memory.write_u32(at, b);
        return at;
    }
    void device_ids(const std::string& prefix, GuestAddr sink) {
        GuestAddr mixer = 0, pres = 0, dm = 0;
        T(prefix + " mixer IMFTransform", svc(MfIface::MediaSink, sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFTransform, &mixer));
        rel(mixer);
        T(prefix + " presenter IMFVideoPresenter",
          svc(MfIface::MediaSink, sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoPresenter, &pres));
        if (pres) {
            auto [hq, id] = qi(MfIface::VideoPresenter, pres, ms::IID_IMFVideoDeviceID);
            EXPECT_EQ(hq, S_OK_HR);
            const GuestAddr dev = alloc(16);
            const u32 h = hr(MfIface::VideoDeviceID, id, 3, {dev});
            MfGuid g{};
            (void)memory.read_bytes(dev, reinterpret_cast<u8*>(&g), 16);
            const MfGuid d3d9 = kIID_IDirect3DDevice9;
            T(prefix + " presenter GetDeviceID", h, g == d3d9 ? "IID_IDirect3DDevice9" : "?");
            rel(id);
            rel(pres);
        }
        // "MR_VIDEO_ACCELERATION_SERVICE IDirect3DDeviceManager9 -> 00000000"
        // is the (the D3D9 device manager): owed, not replayed here.
        (void)dm;
    }
};

TEST_P(EvrSinkTest, EvrRowsReplay) {
    F("EVR probe window", "created");
    // Creation.
    T("MFCreateVideoRenderer(IMFMediaSink, NULL)", mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), 0));
    for (const auto& [iid, name] : std::vector<std::pair<MfGuid, std::string>>{
             {MfObjectTable::iid(MfIface::Unknown), "IUnknown"}, {ms::IID_IMFTransform, "IMFTransform"},
             {ms::IID_IMFGetService, "IMFGetService"}}) {
        const GuestAddr o = out_ptr();
        const u32 h = mf_create_video_renderer(mgr, marshaler, put_guid(iid), o);
        T("MFCreateVideoRenderer(" + name + ")", h);
        if (h == S_OK_HR) {
            const GuestAddr u = static_cast<GuestAddr>(rd_ptr(o));
            const GuestAddr so2 = out_ptr();
            const GuestAddr s =
                mgr.runtime().query(marshaler, u, put_guid(ms::IID_IMFMediaSink), so2) == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(so2)) : 0;
            if (s) {
                (void)hr(MfIface::MediaSink, s, SinkShutdown);
                rel(s);
            }
            (void)mgr.runtime().release(marshaler, u);
        } else {
            EXPECT_EQ(rd_ptr(o), 0u);
        }
    }
    T("MFCreateVideoRendererActivate(hwnd, NULL)", mf_create_video_renderer_activate(mgr, marshaler, kWindow, 0));
    {
        const GuestAddr o = out_ptr();
        T("MFCreateVideoRendererActivate(hwnd)", mf_create_video_renderer_activate(mgr, marshaler, kWindow, o));
        const GuestAddr act = static_cast<GuestAddr>(rd_ptr(o));
        const GuestAddr v = alloc(8);
        u32 h = hr(MfIface::Activate, act, 8 /* GetUINT64 */, {put_guid(ms::MF_ACTIVATE_VIDEO_WINDOW), v});
        T("EVR activate MF_ACTIVATE_VIDEO_WINDOW", h, rd64(v) == kWindow ? "probe window" : "other");
        const GuestAddr so = out_ptr();
        h = hr(MfIface::Activate, act, ActivateObject, {put_guid(ms::IID_IMFMediaSink), so});
        T("EVR activate ActivateObject(IMFMediaSink)", h);
        const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(so));
        GuestAddr dc = 0;
        if (svc(MfIface::MediaSink, sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, &dc) == S_OK_HR) {
            const GuestAddr w = out_ptr();
            (void)hr(MfIface::VideoDisplayControl, dc, DcGetWindow, {w});
            F("EVR activated sink display control window", rd_ptr(w) == kWindow ? "probe window" : (rd_ptr(w) ? "other" : "null"));
            rel(dc);
        } else {
            F("EVR activated sink display control window", "no display control");
        }
        T("EVR activate ShutdownObject", hr(MfIface::Activate, act, ShutdownObject));
        rel(sink);
        rel(act);
    }

    const GuestAddr so = out_ptr();
    T("MFCreateVideoRenderer(IMFMediaSink)", mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), so));
    const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(so));
    ASSERT_NE(sink, 0u);
    auto [hvr, vr] = qi(MfIface::MediaSink, sink, ms::IID_IMFVideoRenderer);
    EXPECT_EQ(hvr, S_OK_HR);
    {
        GuestAddr c = filled(4, 0xCC);
        u32 h = hr(MfIface::MediaSink, sink, GetCharacteristics, {c});
        T("EVR GetCharacteristics", h, std::to_string(rd32(c)));
        c = filled(4, 0xCC);
        h = hr(MfIface::MediaSink, sink, GetStreamSinkCount, {c});
        T("EVR GetStreamSinkCount", h, std::to_string(rd32(c)));
    }
    GuestAddr dc = 0;
    T("EVR display control before InitializeRenderer",
      svc(MfIface::MediaSink, sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, &dc));
    rel(dc);
    dc = 0;
    {
        const GuestAddr sub = out_ptr();
        const u32 h = hr(MfIface::MediaSink, sink, AddStreamSink, {1, 0, sub});
        T("EVR AddStreamSink(1) before a reference type", h);
        if (h == S_OK_HR) {
            T("EVR RemoveStreamSink(1)", hr(MfIface::MediaSink, sink, RemoveStreamSink, {1}));
            rel(static_cast<GuestAddr>(rd_ptr(sub)));
        }
    }
    GuestAddr o = out_ptr();
    ASSERT_EQ(hr(MfIface::MediaSink, sink, GetStreamSinkByIndex, {0, o}), S_OK_HR);
    const GuestAddr ss = static_cast<GuestAddr>(rd_ptr(o));
    o = out_ptr();
    ASSERT_EQ(hr(MfIface::StreamSink, ss, SsGetMediaTypeHandler, {o}), S_OK_HR);
    const GuestAddr h = static_cast<GuestAddr>(rd_ptr(o));
    {
        const GuestAddr major = alloc(16);
        u32 hm = hr(MfIface::MediaTypeHandler, h, HGetMajor, {major});
        MfGuid g{};
        (void)memory.read_bytes(major, reinterpret_cast<u8*>(&g), 16);
        T("EVR stream 0 GetMajorType", hm, hm == S_OK_HR ? guid_name(g) : "-");
        const GuestAddr cur = out_ptr();
        hm = hr(MfIface::MediaTypeHandler, h, HGetCurrent, {cur});
        T("EVR stream 0 GetCurrentMediaType before", hm, untouched_ptr(cur) ? "unchanged" : (rd_ptr(cur) ? "set" : "null"));
        type_list("EVR stream 0 before InitializeRenderer", h);
    }
    T("EVR InitializeRenderer(NULL, NULL)", hr(MfIface::VideoRenderer, vr, 3, {0, 0}));
    T("EVR InitializeRenderer(NULL, NULL) again", hr(MfIface::VideoRenderer, vr, 3, {0, 0}));
    type_list("EVR stream 0", h);
    supported_rows("EVR stream 0", h);
    T("EVR display control", svc(MfIface::MediaSink, sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, &dc));
    ASSERT_NE(dc, 0u);
    display_rows("EVR display no window", dc, 0);
    display_setters("EVR display", dc);
    display_rows("EVR display set", dc, kWindow);
    device_ids("EVR", sink);

    // The reference type: NV12 176x144, PAR 12:11 (no ALL_SAMPLES_INDEPENDENT).
    {
        const GuestAddr t = video_type(MFVideoFormat_NV12, 176, 144, true, 2);
        T("EVR stream 0 SetCurrentMediaType NV12 176x144 PAR 12:11", hr(MfIface::MediaTypeHandler, h, HSetCurrent, {t}));
        rel(t);
        display_rows("EVR display typed", dc, kWindow);
        for (u32 mode = 0; mode <= 1; ++mode) {
            (void)hr(MfIface::VideoDisplayControl, dc, DcSetMode, {mode});
            (void)hr(MfIface::VideoDisplayControl, dc, DcSetPos, {put_nrect(0, 0, 1, 1), put_rect(0, 0, 320, 240)});
            const GuestAddr gs = alloc(16), gd = alloc(16);
            (void)hr(MfIface::VideoDisplayControl, dc, DcGetPos, {gs, gd});
            F(fmt("EVR typed 320x240 mode %s position", mode ? "PreservePicture" : "None"),
              "src " + nrect_text(gs) + " dst " + rect_text(gd));
        }
        type_list("EVR stream 0 typed", h);
        for (u32 i = 1; i <= 16; ++i) {
            const GuestAddr sub = out_ptr();
            const u32 ha = hr(MfIface::MediaSink, sink, AddStreamSink, {i, 0, sub});
            if (i <= 2 || i >= 15) T(fmt("EVR AddStreamSink(%u)", i), ha);
            const GuestAddr s1 = ha == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(sub)) : 0;
            if (i == 1 && s1) {
                const GuestAddr ho = out_ptr();
                ASSERT_EQ(hr(MfIface::StreamSink, s1, SsGetMediaTypeHandler, {ho}), S_OK_HR);
                const GuestAddr sh = static_cast<GuestAddr>(rd_ptr(ho));
                type_list("EVR substream 1", sh);
                for (const auto& [g, n] : std::vector<std::pair<MfGuid, std::string>>{
                         {mft::MFVideoFormat_AYUV, "AYUV"}, {MFVideoFormat_NV12, "NV12"}, {MFVideoFormat_ARGB32, "ARGB32"}}) {
                    const GuestAddr st = video_type(g, 176, 144, true, 1);
                    T("EVR substream 1 IsMediaTypeSupported " + n, hr(MfIface::MediaTypeHandler, sh, HIsSupported, {st, 0}));
                    rel(st);
                }
                rel(sh);
            }
            rel(s1);
        }
        GuestAddr n = filled(4, 0xCC);
        const u32 hc = hr(MfIface::MediaSink, sink, GetStreamSinkCount, {n});
        T("EVR GetStreamSinkCount after substreams", hc, std::to_string(rd32(n)));
        const GuestAddr again = out_ptr();
        T("EVR AddStreamSink(1) twice", hr(MfIface::MediaSink, sink, AddStreamSink, {1, 0, again}));
        T("EVR RemoveStreamSink(0)", hr(MfIface::MediaSink, sink, RemoveStreamSink, {0}));
        for (u32 i = 16; i >= 2; --i) (void)hr(MfIface::MediaSink, sink, RemoveStreamSink, {i});
        T("EVR RemoveStreamSink(1)", hr(MfIface::MediaSink, sink, RemoveStreamSink, {1}));
        T("EVR RemoveStreamSink(1) again", hr(MfIface::MediaSink, sink, RemoveStreamSink, {1}));
    }
    mixer_rows("EVR", sink);

    // One frame through a clock.
    o = out_ptr();
    ASSERT_EQ(mf_create_presentation_clock(mgr, marshaler, o), S_OK_HR);
    const GuestAddr clock = static_cast<GuestAddr>(rd_ptr(o));
    auto clk = mgr.table().find_as<MfPresentationClockObject>(clock);
    o = out_ptr();
    ASSERT_EQ(mf_create_system_time_source(mgr, marshaler, o), S_OK_HR);
    const GuestAddr ts = static_cast<GuestAddr>(rd_ptr(o));
    ASSERT_EQ(clk->host_set_time_source(marshaler, ts), S_OK_HR);
    T("EVR SetPresentationClock", hr(MfIface::MediaSink, sink, SetPresentationClock, {clock}));
    F("EVR after SetPresentationClock stream events", stream_events(ss));
    T("EVR clock Start(0)", clk->host_start(marshaler, 0));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    F("EVR after clock start stream events", stream_events(ss));
    {
        const GuestAddr s = nv12_sample(176, 144, 0);
        T("EVR ProcessSample t=0", hr(MfIface::StreamSink, ss, SsProcessSample, {s}));
        rel(s);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    F("EVR after one sample stream events", stream_events(ss));
    display_setters("EVR display after a frame", dc);
    {
        const GuestAddr s = nv12_sample(176, 144, 0);
        T("EVR ProcessSample 1 s late", hr(MfIface::StreamSink, ss, SsProcessSample, {s}));
        rel(s);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        F("EVR after a late sample stream events", stream_events(ss));
    }
    {
        std::lock_guard<std::mutex> lock(win_mu);
        windows[kWindow] = {484, 361};  // SetWindowPos 500x400
    }
    display_rows("EVR display resized", dc, kWindow);
    T("EVR RepaintVideo after resize", hr(MfIface::VideoDisplayControl, dc, DcRepaint));
    T("EVR clock Pause", clk->host_pause(marshaler));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    F("EVR after pause stream events", stream_events(ss));
    T("EVR RepaintVideo paused", hr(MfIface::VideoDisplayControl, dc, DcRepaint));
    T("EVR clock Stop", clk->host_stop(marshaler));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    F("EVR after stop stream events", stream_events(ss));
    {
        const GuestAddr bih = filled(40, 0);
        (void)memory.write_u32(bih, 40);
        const GuestAddr dib = out_ptr(), cb = filled(4, 0), tsp = alloc(8);
        (void)memory.write_u64(tsp, static_cast<u64>(-7));
        const u32 hi = hr(MfIface::VideoDisplayControl, dc, DcImage, {bih, dib, cb, tsp});
        T("EVR GetCurrentImage after stop", hi,
          fmt("%dx%d bits %u cb %u ts %lld", static_cast<i32>(rd32(bih + 4)), static_cast<i32>(rd32(bih + 8)),
              rd32(bih + 12) >> 16, rd32(cb), static_cast<long long>(rd64(tsp))));
    }
    T("EVR Flush", hr(MfIface::StreamSink, ss, SsFlush));
    T("EVR SetPresentationClock(NULL)", hr(MfIface::MediaSink, sink, SetPresentationClock, {0}));
    (void)clk->host_stop(marshaler);
    clk->host_shutdown(marshaler);
    rel(ts);
    rel(clock);
    // The window destroyed while the renderer holds it.
    {
        std::lock_guard<std::mutex> lock(win_mu);
        windows.erase(kWindow);
    }
    T("EVR RepaintVideo after DestroyWindow", hr(MfIface::VideoDisplayControl, dc, DcRepaint));
    display_rows("EVR display window gone", dc, 0);
    T("EVR Shutdown", hr(MfIface::MediaSink, sink, SinkShutdown));
    T("EVR Shutdown twice", hr(MfIface::MediaSink, sink, SinkShutdown));
    {
        const GuestAddr c = filled(4, 0xCC);
        const u32 hc = hr(MfIface::MediaSink, sink, GetCharacteristics, {c});
        T("EVR GetCharacteristics after Shutdown", hc, rd32(c) == 0xCCCCCCCCu ? "unchanged" : std::to_string(rd32(c)));
    }
    T("EVR display RepaintVideo after Shutdown", hr(MfIface::VideoDisplayControl, dc, DcRepaint));
    T("EVR display GetNativeVideoSize after Shutdown", hr(MfIface::VideoDisplayControl, dc, DcNative, {alloc(8), alloc(8)}));
    {
        const GuestAddr c = filled(4, 0xCC);
        const u32 hc = hr(MfIface::MediaTypeHandler, h, HGetCount, {c});
        T("EVR stream 0 GetMediaTypeCount after Shutdown", hc, std::to_string(rd32(c)));
    }
    {
        const GuestAddr s = nv12_sample(176, 144, 0);
        T("EVR ProcessSample after Shutdown", hr(MfIface::StreamSink, ss, SsProcessSample, {s}));
        rel(s);
    }
    rel(dc);
    rel(h);
    rel(ss);
    rel(vr);
    rel(sink);
}

/// A typed EVR in a window, its clock running: frames are presented into
/// the window overlay at the destination, the destination follows the
/// window's client area, GetCurrentImage returns the destination-size DIB.
TEST_P(EvrSinkTest, FramesPresentedIntoTheWindow) {
    GuestAddr o = out_ptr();
    ASSERT_EQ(mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), o), S_OK_HR);
    const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(o));
    GuestAddr dc = 0;
    ASSERT_EQ(svc(MfIface::MediaSink, sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, &dc), S_OK_HR);
    ASSERT_EQ(hr(MfIface::VideoDisplayControl, dc, DcSetWindow, {kWindow}), S_OK_HR);
    o = out_ptr();
    ASSERT_EQ(hr(MfIface::MediaSink, sink, GetStreamSinkByIndex, {0, o}), S_OK_HR);
    const GuestAddr ss = static_cast<GuestAddr>(rd_ptr(o));
    o = out_ptr();
    ASSERT_EQ(hr(MfIface::StreamSink, ss, SsGetMediaTypeHandler, {o}), S_OK_HR);
    const GuestAddr h = static_cast<GuestAddr>(rd_ptr(o));
    const GuestAddr t = video_type(MFVideoFormat_NV12, 176, 144, true, 1, true);
    ASSERT_EQ(hr(MfIface::MediaTypeHandler, h, HSetCurrent, {t}), S_OK_HR);
    rel(t);
    {
        GuestAddr n = alloc(8), ar = alloc(8);
        ASSERT_EQ(hr(MfIface::VideoDisplayControl, dc, DcNative, {n, ar}), S_OK_HR);
        EXPECT_EQ(rd32(n), 176u);
        EXPECT_EQ(rd32(n + 4), 144u);
        EXPECT_EQ(rd32(ar), 11u);  // recorded == EVR session "176x144 ar 11x9"
        EXPECT_EQ(rd32(ar + 4), 9u);
    }
    o = out_ptr();
    ASSERT_EQ(mf_create_presentation_clock(mgr, marshaler, o), S_OK_HR);
    const GuestAddr clock = static_cast<GuestAddr>(rd_ptr(o));
    auto clk = mgr.table().find_as<MfPresentationClockObject>(clock);
    o = out_ptr();
    ASSERT_EQ(mf_create_system_time_source(mgr, marshaler, o), S_OK_HR);
    const GuestAddr tsrc = static_cast<GuestAddr>(rd_ptr(o));
    ASSERT_EQ(clk->host_set_time_source(marshaler, tsrc), S_OK_HR);
    ASSERT_EQ(hr(MfIface::MediaSink, sink, SetPresentationClock, {clock}), S_OK_HR);
    ASSERT_EQ(clk->host_start(marshaler, 0), S_OK_HR);
    // A typed stream asks for samples once started, MEStreamSinkStarted first.
    ASSERT_TRUE(eventually([&] { return true; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string ev = stream_events(ss);
    EXPECT_EQ(ev.rfind("MEStreamSinkStarted(00000000),MEStreamSinkRequestSample", 0), 0u) << ev;
    // A white frame (Y 235) due now, one 200 ms later.
    GuestAddr s = nv12_sample(176, 144, 0, 235);
    ASSERT_EQ(hr(MfIface::StreamSink, ss, SsProcessSample, {s}), S_OK_HR);
    rel(s);
    ASSERT_TRUE(eventually([&] { return presented_count() >= 1; }));
    {
        std::lock_guard<std::mutex> lock(win_mu);
        const Presented& p = presented.back();
        EXPECT_EQ(p.hwnd, kWindow);
        EXPECT_EQ(p.dw, 320);  // the client area (no destination set)
        EXPECT_EQ(p.dh, 249);
        EXPECT_EQ(p.w, 320);
        // PreservePicture: 11:9 inside 320x249 is pillarboxed; the centre is the video (white).
        const usize c = (static_cast<usize>(124) * 320 + 160) * 4;
        EXPECT_GT(p.px[c], 200);
        EXPECT_EQ(p.px[0], 0);  // the border (black)
    }
    s = nv12_sample(176, 144, 2000000, 16);
    ASSERT_EQ(hr(MfIface::StreamSink, ss, SsProcessSample, {s}), S_OK_HR);
    rel(s);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(presented_count(), 1u);  // not before its time
    ASSERT_TRUE(eventually([&] { return presented_count() >= 2; }));
    // The window grows: the next present covers the new client area.
    {
        std::lock_guard<std::mutex> lock(win_mu);
        windows[kWindow] = {640, 480};
    }
    ASSERT_EQ(hr(MfIface::VideoDisplayControl, dc, DcRepaint), S_OK_HR);
    {
        std::lock_guard<std::mutex> lock(win_mu);
        EXPECT_EQ(presented.back().dw, 640);
        EXPECT_EQ(presented.back().dh, 480);
    }
    {
        const GuestAddr bih = filled(40, 0);
        (void)memory.write_u32(bih, 40);
        const GuestAddr dib = out_ptr(), cb = alloc(4), tsp = alloc(8);
        ASSERT_EQ(hr(MfIface::VideoDisplayControl, dc, DcImage, {bih, dib, cb, tsp}), S_OK_HR);
        EXPECT_EQ(static_cast<i32>(rd32(bih + 4)), 640);
        EXPECT_EQ(static_cast<i32>(rd32(bih + 8)), 480);
        EXPECT_EQ(rd32(bih + 12) >> 16, 32u);
        EXPECT_EQ(rd32(cb), 640u * 480u * 4u);
        EXPECT_EQ(rd32(bih + 20), 640u * 480u * 4u);
        EXPECT_EQ(rd64(tsp), 2000000u);
        mgr.runtime().task_free(static_cast<GuestAddr>(rd_ptr(dib)));
    }
    (void)clk->host_stop(marshaler);
    ASSERT_EQ(hr(MfIface::MediaSink, sink, SinkShutdown), S_OK_HR);
    {
        std::lock_guard<std::mutex> lock(win_mu);
        ASSERT_FALSE(hidden.empty());
        EXPECT_EQ(hidden.back(), kWindow);
    }
    clk->host_shutdown(marshaler);
    rel(tsrc);
    rel(clock);
    rel(h);
    rel(ss);
    rel(dc);
    rel(sink);
}

/// IMFVideoMixerBitmap::SetAlphaBitmap with an IDirect3DSurface9 (Learn
/// MFVideoAlphaBitmap.pDDS, fGetBitmapFromDC FALSE): the surface is read
/// through GetDesc / LockRect; EntireDDS takes the whole surface (rcSrc
/// ignored); an A8R8G8B8 surface blends with its own alpha, X8R8G8B8 is
/// opaque; a non-RGB32 surface is refused.
TEST_P(EvrSinkTest, SurfaceAlphaBitmapBlends) {
    GuestAddr o = out_ptr();
    ASSERT_EQ(mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), o), S_OK_HR);
    const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(o));
    GuestAddr dc = 0;
    ASSERT_EQ(svc(MfIface::MediaSink, sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, &dc), S_OK_HR);
    ASSERT_EQ(hr(MfIface::VideoDisplayControl, dc, DcSetWindow, {kWindow}), S_OK_HR);
    o = out_ptr();
    ASSERT_EQ(hr(MfIface::MediaSink, sink, GetStreamSinkByIndex, {0, o}), S_OK_HR);
    const GuestAddr ss = static_cast<GuestAddr>(rd_ptr(o));
    o = out_ptr();
    ASSERT_EQ(hr(MfIface::StreamSink, ss, SsGetMediaTypeHandler, {o}), S_OK_HR);
    const GuestAddr h = static_cast<GuestAddr>(rd_ptr(o));
    const GuestAddr t = video_type(MFVideoFormat_NV12, 176, 144, true, 1, true);
    ASSERT_EQ(hr(MfIface::MediaTypeHandler, h, HSetCurrent, {t}), S_OK_HR);
    rel(t);
    GuestAddr mb = 0;
    ASSERT_EQ(svc(MfIface::MediaSink, sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFVideoMixerBitmap, &mb), S_OK_HR);
    // A fake IDirect3DSurface9 4x2: GetDesc 12, LockRect 13, UnlockRect 14.
    struct Surf { u32 format; GuestAddr bits; int locks; };
    std::map<GuestAddr, Surf> surfs;
    auto surface = [&](u32 format, const std::vector<u32>& px) {
        const GuestAddr sf = make_fake();
        const GuestAddr bits = alloc(px.size() * 4 + 16);
        for (usize i = 0; i < px.size(); ++i) (void)memory.write_u32(bits + 4 * i, px[i]);
        surfs[sf] = Surf{format, bits, 0};
        fake(sf).slots[12] = [&surfs, sf](Marshaler& m, const u64* a, usize) -> u32 {
            const u32 v[8] = {surfs.at(sf).format, 1, 0, 2 /* D3DPOOL_SYSTEMMEM */, 0, 0, 4, 2};
            for (u32 i = 0; i < 8; ++i) (void)m.write_u32(static_cast<GuestAddr>(a[1]) + 4 * i, v[i]);
            return S_OK_HR;
        };
        fake(sf).slots[13] = [this, &surfs, sf](Marshaler& m, const u64* a, usize) -> u32 {
            ++surfs.at(sf).locks;
            (void)m.write_u32(static_cast<GuestAddr>(a[1]), 16);
            (void)m.write_ptr(static_cast<GuestAddr>(a[1]) + (is64 ? 8 : 4), surfs.at(sf).bits);
            return S_OK_HR;
        };
        fake(sf).slots[14] = [&surfs, sf](Marshaler&, const u64*, usize) -> u32 {
            --surfs.at(sf).locks;
            return S_OK_HR;
        };
        return sf;
    };
    // A8R8G8B8 as a DWORD: left two columns opaque red, right two transparent.
    const u32 kRed = 0xFFFF0000u, kClear = 0x0000FF00u;
    const GuestAddr argb = surface(21, {kRed, kRed, kClear, kClear, kRed, kRed, kClear, kClear});
    const u32 po = is64 ? 16 : 8;
    auto set_bitmap = [&](GuestAddr from, u32 flags, bool dc_bitmap = false) {
        const GuestAddr ab = filled(po + 48, 0);
        (void)memory.write_u32(ab, dc_bitmap ? 1 : 0);
        (void)marshaler.write_ptr(ab + (is64 ? 8 : 4), from);
        (void)memory.write_u32(ab + po, flags);
        const i32 sr[4] = {1, 1, 2, 2};  // ignored with EntireDDS
        const float dr[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        const float alpha = 1.0f;
        (void)memory.write_bytes(ab + po + 8, reinterpret_cast<const u8*>(sr), 16);
        (void)memory.write_bytes(ab + po + 24, reinterpret_cast<const u8*>(dr), 16);
        (void)memory.write_bytes(ab + po + 40, reinterpret_cast<const u8*>(&alpha), 4);
        return hr(MfIface::VideoMixerBitmap, mb, AbSet, {ab});
    };
    EXPECT_EQ(set_bitmap(kDc, 0x1 | 0x8 | 0x20, true), 0x80070057u);  // EntireDDS on a DC bitmap
    EXPECT_EQ(set_bitmap(surface(23, std::vector<u32>(8, 0)), 0x1 | 0x8 | 0x20), 0x80070057u);  // R5G6B5
    ASSERT_EQ(set_bitmap(argb, 0x1 | 0x4 | 0x8 | 0x20), S_OK_HR);
    EXPECT_EQ(surfs.at(argb).locks, 0);
    {
        const GuestAddr p = filled(48, 0xCC);
        ASSERT_EQ(hr(MfIface::VideoMixerBitmap, mb, AbGet, {p}), S_OK_HR);
        EXPECT_EQ(rect_text(p + 8), "0,0,4,2");
    }
    o = out_ptr();
    ASSERT_EQ(mf_create_presentation_clock(mgr, marshaler, o), S_OK_HR);
    const GuestAddr clock = static_cast<GuestAddr>(rd_ptr(o));
    auto clk = mgr.table().find_as<MfPresentationClockObject>(clock);
    o = out_ptr();
    ASSERT_EQ(mf_create_system_time_source(mgr, marshaler, o), S_OK_HR);
    const GuestAddr tsrc = static_cast<GuestAddr>(rd_ptr(o));
    ASSERT_EQ(clk->host_set_time_source(marshaler, tsrc), S_OK_HR);
    ASSERT_EQ(hr(MfIface::MediaSink, sink, SetPresentationClock, {clock}), S_OK_HR);
    ASSERT_EQ(clk->host_start(marshaler, 0), S_OK_HR);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    GuestAddr s = nv12_sample(176, 144, 0, 16);  // black
    ASSERT_EQ(hr(MfIface::StreamSink, ss, SsProcessSample, {s}), S_OK_HR);
    rel(s);
    ASSERT_TRUE(eventually([&] { return presented_count() >= 1; }));
    auto pixel = [&](i32 x, i32 y) {
        std::lock_guard<std::mutex> lock(win_mu);
        const Presented& p = presented.back();
        const usize c = (static_cast<usize>(y) * static_cast<usize>(p.w) + static_cast<usize>(x)) * 4;
        return std::array<u8, 3>{p.px[c], p.px[c + 1], p.px[c + 2]};
    };
    {
        const auto l = pixel(80, 124), r = pixel(240, 124);
        EXPECT_GT(*std::max_element(l.begin(), l.end()), 200);  // red over the left half
        EXPECT_LT(*std::min_element(l.begin(), l.end()), 50);
        EXPECT_LT(*std::max_element(r.begin(), r.end()), 50);  // alpha 0: the black video
    }
    // X8R8G8B8: the same pixels are opaque, the right half shows them.
    const GuestAddr xrgb = surface(22, {kRed, kRed, kClear, kClear, kRed, kRed, kClear, kClear});
    ASSERT_EQ(set_bitmap(xrgb, 0x1 | 0x8 | 0x20), S_OK_HR);
    // The bitmap is blended when a frame is mixed: the next frame has it.
    s = nv12_sample(176, 144, 333333, 16);
    ASSERT_EQ(hr(MfIface::StreamSink, ss, SsProcessSample, {s}), S_OK_HR);
    rel(s);
    ASSERT_TRUE(eventually([&] { return presented_count() >= 2; }));
    {
        const auto r = pixel(240, 124);
        EXPECT_GT(*std::max_element(r.begin(), r.end()), 200);  // green, opaque
    }
    // UpdateAlphaBitmapParameters takes EntireDDS for a surface bitmap.
    {
        const GuestAddr p = filled(48, 0);
        (void)memory.write_u32(p, 0x1);
        EXPECT_EQ(hr(MfIface::VideoMixerBitmap, mb, AbUpdate, {p}), S_OK_HR);
    }
    (void)clk->host_stop(marshaler);
    clk->host_shutdown(marshaler);
    ASSERT_EQ(hr(MfIface::MediaSink, sink, SinkShutdown), S_OK_HR);
    rel(mb);
    rel(tsrc);
    rel(clock);
    rel(h);
    rel(ss);
    rel(dc);
    rel(sink);
}

/// mf_m6_session_probe "== EVRA alpha bitmap surfaces" (winoracle-gpu, x64
/// == x86; stored as mf_m6_alpha_surfaces{64,32}.expected): SetAlphaBitmap
/// with an IDirect3DSurface9 of each format and pool the device created
/// (EntireDDS | DestRect | Alpha), then GetAlphaBitmapParameters and
/// ClearAlphaBitmap. Only a D3DPOOL_SYSTEMMEM A8R8G8B8 / X8R8G8B8 surface is
/// taken; the read-back flags are 0 as for a DC bitmap; a refused one leaves
/// no bitmap (MF_E_NOT_INITIALIZED c00d36b6). The surfaces are fakes with
/// the recorded format and pool (GetDesc 12, LockRect 13, UnlockRect 14).
TEST_P(EvrSinkTest, SurfaceAlphaBitmapRowsReplay) {
    const Recording r = Recording::load("mf_m6_alpha_surfaces", is64 ? 64 : 32);
    const std::string sec = "EVRA alpha bitmap surfaces";
    GuestAddr o = out_ptr();
    ASSERT_EQ(mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), o), S_OK_HR);
    const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(o));
    GuestAddr dc = 0;
    ASSERT_EQ(svc(MfIface::MediaSink, sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, &dc), S_OK_HR);
    ASSERT_EQ(hr(MfIface::VideoDisplayControl, dc, DcSetWindow, {kWindow}), S_OK_HR);
    GuestAddr mb = 0;
    ASSERT_EQ(svc(MfIface::MediaSink, sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFVideoMixerBitmap, &mb), S_OK_HR);
    // d3d9types.h D3DFORMAT / D3DPOOL values of the recorded names.
    const std::map<std::string, u32> formats = {{"A8R8G8B8", 21}, {"X8R8G8B8", 22}, {"R5G6B5", 23},
                                                {"X1R5G5B5", 24}, {"A1R5G5B5", 25}, {"A4R4G4B4", 26}};
    const std::map<std::string, u32> pools = {{"DEFAULT", 0}, {"SYSTEMMEM", 2}};
    std::vector<std::string> want, got;
    const std::string kCreate = " CreateOffscreenPlainSurface -> 00000000";
    usize cases = 0;
    for (const std::string& l : r.section(sec)) {
        const bool create = l.size() > kCreate.size() && l.compare(l.size() - kCreate.size(), kCreate.size(), kCreate) == 0;
        if (create || l.find(" SetAlphaBitmap(surface) -> ") != std::string::npos ||
            l.find(" GetAlphaBitmapParameters -> ") != std::string::npos || l.find(" ClearAlphaBitmap -> ") != std::string::npos)
            if (!create) want.push_back(l);
        if (!create) continue;
        // "EVRA <format> <pool> CreateOffscreenPlainSurface -> 00000000"
        std::istringstream in(l);
        std::string evra, fname, pname;
        in >> evra >> fname >> pname;
        ASSERT_TRUE(formats.count(fname) && pools.count(pname)) << l;
        ++cases;
        const GuestAddr sf = make_fake();
        const GuestAddr bits = alloc(32 * 16 * 4);
        const u32 format = formats.at(fname), pool = pools.at(pname);
        fake(sf).slots[12] = [format, pool](Marshaler& m, const u64* a, usize) -> u32 {
            // D3DSURFACE_DESC: Format, Type (SURFACE 1), Usage, Pool,
            // MultiSampleType, MultiSampleQuality, Width, Height.
            const u32 v[8] = {format, 1, 0, pool, 0, 0, 32, 16};
            for (u32 i = 0; i < 8; ++i) (void)m.write_u32(static_cast<GuestAddr>(a[1]) + 4 * i, v[i]);
            return S_OK_HR;
        };
        fake(sf).slots[13] = [this, bits](Marshaler& m, const u64* a, usize) -> u32 {
            (void)m.write_u32(static_cast<GuestAddr>(a[1]), 32 * 4);
            (void)m.write_ptr(static_cast<GuestAddr>(a[1]) + (is64 ? 8 : 4), bits);
            return S_OK_HR;
        };
        fake(sf).slots[14] = [](Marshaler&, const u64*, usize) -> u32 { return S_OK_HR; };
        const std::string tag = "EVRA " + fname + " " + pname;
        const u32 po = is64 ? 16 : 8;
        const GuestAddr ab = filled(po + 48, 0);
        (void)marshaler.write_ptr(ab + (is64 ? 8 : 4), sf);
        (void)memory.write_u32(ab + po, 0x1 | 0x8 | 0x20);  // EntireDDS | DestRect | Alpha
        const float dr[4] = {0.1f, 0.1f, 0.4f, 0.3f};
        const float alpha = 0.5f;
        (void)memory.write_bytes(ab + po + 24, reinterpret_cast<const u8*>(dr), 16);
        (void)memory.write_bytes(ab + po + 40, reinterpret_cast<const u8*>(&alpha), 4);
        got.push_back(fmt("%s SetAlphaBitmap(surface) -> %08x", tag.c_str(), hr(MfIface::VideoMixerBitmap, mb, AbSet, {ab})));
        const GuestAddr p = filled(48, 0xCC);
        const u32 gh = hr(MfIface::VideoMixerBitmap, mb, AbGet, {p});
        got.push_back(fmt("%s GetAlphaBitmapParameters -> %08x ", tag.c_str(), gh) +
                      ((gh & 0x80000000u) ? std::string("-")
                                          : fmt("flags %08x dst %s alpha %.2f", rd32(p), nrect_text(p + 24).c_str(),
                                                static_cast<double>(rdf(p + 40)))));
        got.push_back(fmt("%s ClearAlphaBitmap -> %08x", tag.c_str(), hr(MfIface::VideoMixerBitmap, mb, AbClear)));
    }
    EXPECT_EQ(cases, 12u);
    EXPECT_EQ(want, got);
    ASSERT_EQ(hr(MfIface::MediaSink, sink, SinkShutdown), S_OK_HR);
    rel(mb);
    rel(dc);
    rel(sink);
}

/// IMFVideoProcessor::SetProcAmpValues is applied by the mixer (Learn,
/// DirectX VA "Processing in the 8-Bit YUV Color Space": Y' = (Y - 16) C +
/// B + 16): a grey frame (Y 126) at brightness 50 / contrast 0.5 shows Y'
/// 16 + 55 + 50 = 121; the defaults leave it unchanged.
TEST_P(EvrSinkTest, ProcAmpAppliedToTheMixedFrame) {
    GuestAddr o = out_ptr();
    ASSERT_EQ(mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), o), S_OK_HR);
    const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(o));
    GuestAddr dc = 0;
    ASSERT_EQ(svc(MfIface::MediaSink, sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, &dc), S_OK_HR);
    ASSERT_EQ(hr(MfIface::VideoDisplayControl, dc, DcSetWindow, {kWindow}), S_OK_HR);
    o = out_ptr();
    ASSERT_EQ(hr(MfIface::MediaSink, sink, GetStreamSinkByIndex, {0, o}), S_OK_HR);
    const GuestAddr ss = static_cast<GuestAddr>(rd_ptr(o));
    o = out_ptr();
    ASSERT_EQ(hr(MfIface::StreamSink, ss, SsGetMediaTypeHandler, {o}), S_OK_HR);
    const GuestAddr h = static_cast<GuestAddr>(rd_ptr(o));
    const GuestAddr t = video_type(MFVideoFormat_NV12, 176, 144, true, 1, true);
    ASSERT_EQ(hr(MfIface::MediaTypeHandler, h, HSetCurrent, {t}), S_OK_HR);
    rel(t);
    GuestAddr vp = 0;
    ASSERT_EQ(svc(MfIface::MediaSink, sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFVideoProcessor, &vp), S_OK_HR);
    const GuestAddr n = filled(4, 0), mo = filled(8, 0);
    ASSERT_EQ(hr(MfIface::VideoProcessor, vp, VpModes, {n, mo}), S_OK_HR);
    const GuestAddr list = static_cast<GuestAddr>(rd_ptr(mo));
    ASSERT_EQ(hr(MfIface::VideoProcessor, vp, VpSetMode, {list}), S_OK_HR);
    o = out_ptr();
    ASSERT_EQ(mf_create_presentation_clock(mgr, marshaler, o), S_OK_HR);
    const GuestAddr clock = static_cast<GuestAddr>(rd_ptr(o));
    auto clk = mgr.table().find_as<MfPresentationClockObject>(clock);
    o = out_ptr();
    ASSERT_EQ(mf_create_system_time_source(mgr, marshaler, o), S_OK_HR);
    const GuestAddr tsrc = static_cast<GuestAddr>(rd_ptr(o));
    ASSERT_EQ(clk->host_set_time_source(marshaler, tsrc), S_OK_HR);
    ASSERT_EQ(hr(MfIface::MediaSink, sink, SetPresentationClock, {clock}), S_OK_HR);
    ASSERT_EQ(clk->host_start(marshaler, 0), S_OK_HR);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    auto centre = [&] {
        std::lock_guard<std::mutex> lock(win_mu);
        const Presented& p = presented.back();
        const usize c = (static_cast<usize>(124) * static_cast<usize>(p.w) + 160) * 4;
        return std::array<int, 3>{p.px[c], p.px[c + 1], p.px[c + 2]};
    };
    auto frame = [&](i64 time, usize count) {
        const GuestAddr s = nv12_sample(176, 144, time, 126);
        EXPECT_EQ(hr(MfIface::StreamSink, ss, SsProcessSample, {s}), S_OK_HR);
        rel(s);
        EXPECT_TRUE(eventually([&] { return presented_count() >= count; }));
    };
    // Defaults: Y 126 -> (126 - 16) * 255 / 219 = 128.
    frame(0, 1);
    for (int ch : centre()) EXPECT_NEAR(ch, 128, 2);
    const GuestAddr w = filled(16, 0);
    (void)memory.write_u32(w, 50u << 16);       // Brightness 50
    (void)memory.write_u32(w + 4, 0x8000u);     // Contrast 0.5
    ASSERT_EQ(hr(MfIface::VideoProcessor, vp, VpSetAmp, {0x3, w}), S_OK_HR);
    frame(333333, 2);
    // Y' = 110 * 0.5 + 50 + 16 = 121 -> (121 - 16) * 255 / 219 = 122.
    for (int ch : centre()) EXPECT_NEAR(ch, 122, 2);
    (void)clk->host_stop(marshaler);
    clk->host_shutdown(marshaler);
    ASSERT_EQ(hr(MfIface::MediaSink, sink, SinkShutdown), S_OK_HR);
    mgr.runtime().task_free(list);
    rel(vp);
    rel(tsrc);
    rel(clock);
    rel(h);
    rel(ss);
    rel(dc);
    rel(sink);
}

/// IMFVideoProcessor's caps promise deinterlacing: an interlaced frame
/// (MF_MT_INTERLACE_MODE FieldInterleavedUpperFirst) whose fields differ is
/// shown as its first field by the first listed mode (PixelAdaptive), and
/// woven by the progressive device mode (DeinterlaceTechnology 0).
TEST_P(EvrSinkTest, InterlacedFramesDeinterlacedByTheProcessorMode) {
    GuestAddr o = out_ptr();
    ASSERT_EQ(mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), o), S_OK_HR);
    const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(o));
    GuestAddr dc = 0;
    ASSERT_EQ(svc(MfIface::MediaSink, sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, &dc), S_OK_HR);
    ASSERT_EQ(hr(MfIface::VideoDisplayControl, dc, DcSetWindow, {kWindow}), S_OK_HR);
    o = out_ptr();
    ASSERT_EQ(hr(MfIface::MediaSink, sink, GetStreamSinkByIndex, {0, o}), S_OK_HR);
    const GuestAddr ss = static_cast<GuestAddr>(rd_ptr(o));
    o = out_ptr();
    ASSERT_EQ(hr(MfIface::StreamSink, ss, SsGetMediaTypeHandler, {o}), S_OK_HR);
    const GuestAddr h = static_cast<GuestAddr>(rd_ptr(o));
    const GuestAddr t = video_type(MFVideoFormat_NV12, 176, 144, true, 1, true);
    mgr.table().find_as<MfMediaTypeObject>(t)->attrs.set_u32(marshaler, MF_MT_INTERLACE_MODE, 3);
    ASSERT_EQ(hr(MfIface::MediaTypeHandler, h, HSetCurrent, {t}), S_OK_HR);
    rel(t);
    o = out_ptr();
    ASSERT_EQ(mf_create_presentation_clock(mgr, marshaler, o), S_OK_HR);
    const GuestAddr clock = static_cast<GuestAddr>(rd_ptr(o));
    auto clk = mgr.table().find_as<MfPresentationClockObject>(clock);
    o = out_ptr();
    ASSERT_EQ(mf_create_system_time_source(mgr, marshaler, o), S_OK_HR);
    const GuestAddr tsrc = static_cast<GuestAddr>(rd_ptr(o));
    ASSERT_EQ(clk->host_set_time_source(marshaler, tsrc), S_OK_HR);
    ASSERT_EQ(hr(MfIface::MediaSink, sink, SetPresentationClock, {clock}), S_OK_HR);
    ASSERT_EQ(clk->host_start(marshaler, 0), S_OK_HR);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    // The centre column's red over 24 presented rows: min and max.
    auto column = [&] {
        std::lock_guard<std::mutex> lock(win_mu);
        const Presented& p = presented.back();
        int lo = 255, hi = 0;
        for (usize y = 112; y < 136; ++y) {
            const int v = p.px[(y * static_cast<usize>(p.w) + 160) * 4 + 2];
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        return std::pair<int, int>{lo, hi};
    };
    auto frame = [&](i64 time, usize count) {
        const GuestAddr s = nv12_sample(176, 144, time, 60);
        auto bo = mgr.table().find_as<MfMemoryBuffer>(mgr.table().find_as<MfSampleObject>(s)->buffers().at(0));
        for (u32 y = 1; y < 144; y += 2) fill(bo->data() + y * 176, 176, 200);  // the bottom field
        EXPECT_EQ(hr(MfIface::StreamSink, ss, SsProcessSample, {s}), S_OK_HR);
        rel(s);
        EXPECT_TRUE(eventually([&] { return presented_count() >= count; }));
    };
    // The top field, Y 60: (60 - 16) * 255 / 219 = 51 on every row.
    frame(0, 1);
    auto [lo, hi] = column();
    EXPECT_NEAR(lo, 51, 3);
    EXPECT_NEAR(hi, 51, 3);
    GuestAddr vp = 0;
    ASSERT_EQ(svc(MfIface::MediaSink, sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFVideoProcessor, &vp), S_OK_HR);
    const GuestAddr n = filled(4, 0), mo = filled(8, 0);
    ASSERT_EQ(hr(MfIface::VideoProcessor, vp, VpModes, {n, mo}), S_OK_HR);
    const GuestAddr list = static_cast<GuestAddr>(rd_ptr(mo));
    ASSERT_EQ(hr(MfIface::VideoProcessor, vp, VpSetMode, {list + 32}), S_OK_HR);  // DXVA2_VideoProcProgressiveDevice
    frame(333333, 2);
    // The fields stay woven: rows near 51 and near (200 - 16) * 255 / 219 =
    // 214 (the window's scaling filter blends neighbouring rows a little).
    std::tie(lo, hi) = column();
    EXPECT_LT(lo, 70);
    EXPECT_GT(hi, 195);
    (void)clk->host_stop(marshaler);
    clk->host_shutdown(marshaler);
    ASSERT_EQ(hr(MfIface::MediaSink, sink, SinkShutdown), S_OK_HR);
    mgr.runtime().task_free(list);
    rel(vp);
    rel(tsrc);
    rel(clock);
    rel(h);
    rel(ss);
    rel(dc);
    rel(sink);
}

/// No video window: frames are mixed (GetCurrentImage has them) but nothing is presented.
TEST_P(EvrSinkTest, NoWindowPresentsNothing) {
    GuestAddr o = out_ptr();
    ASSERT_EQ(mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), o), S_OK_HR);
    const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(o));
    o = out_ptr();
    ASSERT_EQ(hr(MfIface::MediaSink, sink, GetStreamSinkByIndex, {0, o}), S_OK_HR);
    const GuestAddr ss = static_cast<GuestAddr>(rd_ptr(o));
    o = out_ptr();
    ASSERT_EQ(hr(MfIface::StreamSink, ss, SsGetMediaTypeHandler, {o}), S_OK_HR);
    const GuestAddr h = static_cast<GuestAddr>(rd_ptr(o));
    const GuestAddr t = video_type(MFVideoFormat_NV12, 176, 144, true, 1, true);
    ASSERT_EQ(hr(MfIface::MediaTypeHandler, h, HSetCurrent, {t}), S_OK_HR);
    rel(t);
    o = out_ptr();
    ASSERT_EQ(mf_create_presentation_clock(mgr, marshaler, o), S_OK_HR);
    const GuestAddr clock = static_cast<GuestAddr>(rd_ptr(o));
    auto clk = mgr.table().find_as<MfPresentationClockObject>(clock);
    o = out_ptr();
    ASSERT_EQ(mf_create_system_time_source(mgr, marshaler, o), S_OK_HR);
    const GuestAddr tsrc = static_cast<GuestAddr>(rd_ptr(o));
    ASSERT_EQ(clk->host_set_time_source(marshaler, tsrc), S_OK_HR);
    ASSERT_EQ(hr(MfIface::MediaSink, sink, SetPresentationClock, {clock}), S_OK_HR);
    ASSERT_EQ(clk->host_start(marshaler, 0), S_OK_HR);
    const GuestAddr s = nv12_sample(176, 144, 0);
    ASSERT_EQ(hr(MfIface::StreamSink, ss, SsProcessSample, {s}), S_OK_HR);
    rel(s);
    GuestAddr dc = 0;
    ASSERT_EQ(svc(MfIface::MediaSink, sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, &dc), S_OK_HR);
    const GuestAddr bih = filled(40, 0);
    (void)memory.write_u32(bih, 40);
    const GuestAddr dib = out_ptr(), cb = alloc(4), tsp = alloc(8);
    ASSERT_TRUE(eventually([&] { return hr(MfIface::VideoDisplayControl, dc, DcImage, {bih, dib, cb, tsp}) == S_OK_HR; }));
    EXPECT_EQ(static_cast<i32>(rd32(bih + 4)), 176);  // no destination: the picture's own size
    EXPECT_EQ(presented_count(), 0u);
    (void)clk->host_stop(marshaler);
    clk->host_shutdown(marshaler);
    ASSERT_EQ(hr(MfIface::MediaSink, sink, SinkShutdown), S_OK_HR);
    rel(tsrc);
    rel(clock);
    rel(h);
    rel(ss);
    rel(dc);
    rel(sink);
}

/// No display device (== Sink identity on winoracle): the default
/// presenter cannot be made.
TEST_P(EvrSinkTest, NoDisplayDeviceRowsReplay) {
    mgr.runtime().services.display_size = nullptr;
    sec = "Sink identity";
    GuestAddr o = out_ptr();
    T("MFCreateVideoRenderer(IMFMediaSink)", mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), o));
    const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(o));
    GuestAddr c = filled(4, 0xCC);
    u32 hc = hr(MfIface::MediaSink, sink, GetCharacteristics, {c});
    T("EVR sink GetCharacteristics", hc, fmt("0x%x", rd32(c)));
    c = filled(4, 0xCC);
    hc = hr(MfIface::MediaSink, sink, GetStreamSinkCount, {c});
    T("EVR sink GetStreamSinkCount", hc, rd32(c) == 0xCCCCCCCCu ? "unchanged" : std::to_string(rd32(c)));
    GuestAddr x = 0;
    EXPECT_EQ(svc(MfIface::MediaSink, sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, &x), 0x80070057u);
    EXPECT_EQ(svc(MfIface::MediaSink, sink, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoPositionMapper, &x), S_OK_HR);
    rel(x);
    EXPECT_EQ(svc(MfIface::MediaSink, sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFVideoMixerControl, &x), 0x80070057u);
    EXPECT_EQ(svc(MfIface::MediaSink, sink, ms::MF_RATE_CONTROL_SERVICE, ms::IID_IMFRateSupport, &x), S_OK_HR);
    rel(x);
    EXPECT_EQ(svc(MfIface::MediaSink, sink, ms::MR_AUDIO_POLICY_SERVICE, ms::IID_IMFAudioPolicy, &x), 0xc00d36bau);
    (void)hr(MfIface::MediaSink, sink, SinkShutdown);
    rel(sink);
}

INSTANTIATE_TEST_SUITE_P(Abi, EvrSinkTest, ::testing::Values(true, false),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace

namespace {

/// == EVR quality and processor (winoracle-gpu, the probe's 336x288
/// window; tools/oracle_probe/mf_m6_renderer_sections.c
/// section_evr_quality_processor): the sink's IMFQualityAdvise untyped,
/// typed and after Shutdown, and MR_VIDEO_MIXER_SERVICE IMFVideoProcessor
/// untyped and typed. Not replayed yet: the typed
/// GetAvailableVideoProcessorModes row and its "mode N" / "mode N
/// GetVideoProcessorCaps" rows (the display driver's DXVA2 devices; Vitreo
/// refuses them loudly until the device it reports is decided).
/// mf_m6_session_probe "== EVR processor modes" (winoracle-gpu; probe
/// section_evr_processor_modes): the typed mixer's IMFVideoProcessor after
/// SetVideoProcessorMode for each mode, row for row.
TEST_P(EvrSinkTest, ProcessorModesRowsReplay) {
    sec = "EVR processor modes";
    std::vector<std::string> got;
    auto put = [&](const std::string& name, u32 h, const std::string& rest = "") {
        got.push_back(name + " -> " + fmt("%08x", h) + (rest.empty() ? "" : " " + rest));
    };
    auto fx = [&](u32 raw) { return fmt("%d+%u/65536", static_cast<i16>(raw >> 16), raw & 0xFFFF); };
    auto range = [&](GuestAddr r) {
        return fmt("min %s max %s def %s step %s", fx(rd32(r)).c_str(), fx(rd32(r + 4)).c_str(), fx(rd32(r + 8)).c_str(),
                   fx(rd32(r + 12)).c_str());
    };
    const GuestAddr o = out_ptr();
    put("pm MFCreateVideoRendererActivate", mf_create_video_renderer_activate(mgr, marshaler, kWindow, o));
    const GuestAddr act = static_cast<GuestAddr>(rd_ptr(o));
    const GuestAddr so = out_ptr();
    put("pm ActivateObject", hr(MfIface::Activate, act, ActivateObject, {put_guid(ms::IID_IMFMediaSink), so}));
    const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(so));
    const GuestAddr ss = out_ptr();
    (void)hr(MfIface::MediaSink, sink, GetStreamSinkByIndex, {0, ss});
    const GuestAddr stream = static_cast<GuestAddr>(rd_ptr(ss));
    const GuestAddr ho = out_ptr();
    (void)hr(MfIface::StreamSink, stream, SsGetMediaTypeHandler, {ho});
    const GuestAddr h = static_cast<GuestAddr>(rd_ptr(ho));
    put("pm SetCurrentMediaType NV12 176x144",
        hr(MfIface::MediaTypeHandler, h, HSetCurrent, {video_type(mft::MFVideoFormat_NV12, 176, 144, true, 1, true)}));
    GuestAddr vp = 0;
    put("pm MR_VIDEO_MIXER_SERVICE IMFVideoProcessor",
        svc(MfIface::MediaSink, sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFVideoProcessor, &vp));
    ASSERT_NE(vp, 0u);
    const GuestAddr n = filled(4, 0), mo = out_ptr();
    const u32 hm = hr(MfIface::VideoProcessor, vp, VpModes, {n, mo});
    put("pm GetAvailableVideoProcessorModes", hm, fmt("count %u", rd32(n)));
    const GuestAddr list = static_cast<GuestAddr>(rd_ptr(mo));
    put("pm SetVideoProcessorMode(bogus)",
        hr(MfIface::VideoProcessor, vp, VpSetMode, {put_guid(mf_guid(0x1b2c3d4e, 0x5f60, 0x4718, 0x89, 0x9a, 0xab, 0xbc, 0xcd, 0xde, 0xef, 0xf0))}));
    put("pm SetVideoProcessorMode(NULL)", hr(MfIface::VideoProcessor, vp, VpSetMode, {0}));
    put("pm SetVideoProcessorMode(GUID_NULL)", hr(MfIface::VideoProcessor, vp, VpSetMode, {put_guid(MfGuid{})}));
    auto fixed = [](i16 v, u16 f) { return (static_cast<u32>(static_cast<u16>(v)) << 16) | f; };
    auto one = [&](u32 raw) {
        const GuestAddr a = filled(16, 0);
        (void)memory.write_u32(a, raw);
        return a;
    };
    auto amp1 = [&](u32 slot, u32 raw) {  // DXVA2_ProcAmpValues with member @p slot set
        const GuestAddr a = filled(16, 0);
        (void)memory.write_u32(a + 4 * slot, raw);
        return a;
    };
    auto get_filter = [&](const std::string& name, u32 k) {
        const GuestAddr f = filled(4, 0xCC);
        put(name, hr(MfIface::VideoProcessor, vp, VpGetFilter, {k, f}), fx(rd32(f)));
    };
    auto all_values = [&](const std::string& name) {
        const GuestAddr v = filled(16, 0xCC);
        const u32 y = hr(MfIface::VideoProcessor, vp, VpAmpValues, {0xF, v});
        put(name, y, fmt("b %s c %s h %s s %s", fx(rd32(v)).c_str(), fx(rd32(v + 4)).c_str(), fx(rd32(v + 8)).c_str(),
                         fx(rd32(v + 12)).c_str()));
    };
    // Before any mode (plan pass 25 item 4, recorded on winoracle-gpu).
    put("pm before mode SetProcAmpValues(Brightness, 10)", hr(MfIface::VideoProcessor, vp, VpSetAmp, {1, amp1(0, fixed(10, 0))}));
    put("pm before mode SetFilteringValue(1, 0)", hr(MfIface::VideoProcessor, vp, VpSetFilter, {1, one(0)}));
    put("pm before mode SetFilteringValue(7, 1)", hr(MfIface::VideoProcessor, vp, VpSetFilter, {7, one(fixed(1, 0))}));
    get_filter("pm before mode GetFilteringValue(1)", 1);
    put("pm before mode SetProcAmpValues(Brightness, 0)", hr(MfIface::VideoProcessor, vp, VpSetAmp, {1, amp1(0, 0)}));
    put("pm before mode SetProcAmpValues(Contrast, 1)", hr(MfIface::VideoProcessor, vp, VpSetAmp, {2, amp1(1, fixed(1, 0))}));
    put("pm before mode SetProcAmpValues(Contrast, 0)", hr(MfIface::VideoProcessor, vp, VpSetAmp, {2, amp1(1, 0)}));
    put("pm before mode SetProcAmpValues(Contrast, -1)", hr(MfIface::VideoProcessor, vp, VpSetAmp, {2, amp1(1, fixed(-1, 0))}));
    all_values("pm before mode GetProcAmpValues(all) after sets");
    put("pm before mode SetFilteringValue(1, 0.5)", hr(MfIface::VideoProcessor, vp, VpSetFilter, {1, one(fixed(0, 0x8000))}));
    put("pm before mode SetFilteringValue(1, -1)", hr(MfIface::VideoProcessor, vp, VpSetFilter, {1, one(fixed(-1, 0))}));
    put("pm before mode SetFilteringValue(99, 0)", hr(MfIface::VideoProcessor, vp, VpSetFilter, {99, one(0)}));
    put("pm before mode SetFilteringValue(0, 0)", hr(MfIface::VideoProcessor, vp, VpSetFilter, {0, one(0)}));
    get_filter("pm before mode GetFilteringValue(1) after sets", 1);
    get_filter("pm before mode GetFilteringValue(13)", 13);
    {
        const GuestAddr lo = filled(8, 0);
        put("pm GetAvailableVideoProcessorModes(NULL, list)", hr(MfIface::VideoProcessor, vp, VpModes, {0, lo}));
        got.push_back(std::string("pm GetAvailableVideoProcessorModes(NULL, list) list: ") + (rd_ptr(lo) ? "set" : "NULL"));
        const GuestAddr cnt = filled(4, 0);
        put("pm GetAvailableVideoProcessorModes(count, NULL)", hr(MfIface::VideoProcessor, vp, VpModes, {cnt, 0}));
        got.push_back("pm GetAvailableVideoProcessorModes(count, NULL) count: " + std::to_string(rd32(cnt)));
    }
    put("pm GetVideoProcessorMode(NULL)", hr(MfIface::VideoProcessor, vp, VpGetMode, {0}));
    put("pm GetProcAmpValues(all, NULL)", hr(MfIface::VideoProcessor, vp, VpAmpValues, {0xF, 0}));
    put("pm SetProcAmpValues(all, NULL) before mode", hr(MfIface::VideoProcessor, vp, VpSetAmp, {0xF, 0}));
    put("pm GetFilteringValue(1, NULL)", hr(MfIface::VideoProcessor, vp, VpGetFilter, {1, 0}));
    put("pm SetFilteringValue(1, NULL)", hr(MfIface::VideoProcessor, vp, VpSetFilter, {1, 0}));
    put("pm GetProcAmpRange(Brightness, NULL)", hr(MfIface::VideoProcessor, vp, VpAmpRange, {1, 0}));
    put("pm GetFilteringRange(1, NULL)", hr(MfIface::VideoProcessor, vp, VpFilterRange, {1, 0}));
    // GetVideoProcessorCaps with a NULL GUID or caps pointer faults on
    // Windows (recorded "exception c0000005"); Vitreo answers E_POINTER (a
    // fault is not a contract) and the rows are skipped.
    EXPECT_EQ(hr(MfIface::VideoProcessor, vp, VpCaps, {0, filled(40, 0)}), E_POINTER_HR);
    if (list) EXPECT_EQ(hr(MfIface::VideoProcessor, vp, VpCaps, {list, 0}), E_POINTER_HR);
    {
        const GuestAddr g = filled(16, 0);
        const u32 x = hr(MfIface::VideoProcessor, vp, VpGetMode, {g});
        MfGuid cur{};
        (void)MfAttributeStore::read_guid(marshaler, g, cur);
        put("pm before mode GetVideoProcessorMode", x, cur == MfGuid{} ? std::string("GUID_NULL") : guid_text(cur));
    }
    for (u32 i = 0; list && i < rd32(n); ++i) {
        const std::string tag = fmt("pm mode %u", i);
        put(tag + " SetVideoProcessorMode", hr(MfIface::VideoProcessor, vp, VpSetMode, {list + 16 * i}));
        const GuestAddr g = filled(16, 0);
        const u32 x = hr(MfIface::VideoProcessor, vp, VpGetMode, {g});
        MfGuid cur{};
        (void)MfAttributeStore::read_guid(marshaler, g, cur);
        put(tag + " GetVideoProcessorMode", x, guid_text(cur));
        for (u32 amp = 1; amp <= 8; amp <<= 1) {
            const GuestAddr r = filled(16, 0);
            const u32 y = hr(MfIface::VideoProcessor, vp, VpAmpRange, {amp, r});
            put(fmt("%s GetProcAmpRange(%u)", tag.c_str(), amp), y, range(r));
        }
        auto values = [&](u32 flags, const std::string& name) {
            const GuestAddr v = filled(16, 0);
            const u32 y = hr(MfIface::VideoProcessor, vp, VpAmpValues, {flags, v});
            if (flags == 0xF)
                put(name, y, fmt("b %s c %s h %s s %s", fx(rd32(v)).c_str(), fx(rd32(v + 4)).c_str(), fx(rd32(v + 8)).c_str(),
                                 fx(rd32(v + 12)).c_str()));
            else
                put(name, y, fx(rd32(v)));
        };
        values(0xF, tag + " GetProcAmpValues(all)");
        GuestAddr w = filled(16, 0);
        (void)memory.write_u32(w, fixed(10, 0));
        (void)memory.write_u32(w + 4, fixed(1, 0x8000));
        (void)memory.write_u32(w + 8, fixed(5, 0));
        (void)memory.write_u32(w + 12, fixed(2, 0));
        put(tag + " SetProcAmpValues(all, b 10 c 1.5 h 5 s 2)", hr(MfIface::VideoProcessor, vp, VpSetAmp, {0xF, w}));
        values(0xF, tag + " GetProcAmpValues(all) after");
        w = filled(16, 0);
        (void)memory.write_u32(w, fixed(1000, 0));
        put(tag + " SetProcAmpValues(Brightness, 1000)", hr(MfIface::VideoProcessor, vp, VpSetAmp, {1, w}));
        values(1, tag + " GetProcAmpValues(Brightness) after 1000");
        put(tag + " SetProcAmpValues(0x10, values)", hr(MfIface::VideoProcessor, vp, VpSetAmp, {0x10, w}));
        put(tag + " SetProcAmpValues(all, NULL)", hr(MfIface::VideoProcessor, vp, VpSetAmp, {0xF, 0}));
        for (u32 k = 1; k <= 13; ++k) {
            const GuestAddr r = filled(16, 0), f = filled(4, 0);
            const u32 y = hr(MfIface::VideoProcessor, vp, VpFilterRange, {k, r});
            put(fmt("%s GetFilteringRange(%u)", tag.c_str(), k), y, range(r));
            put(fmt("%s GetFilteringValue(%u)", tag.c_str(), k), hr(MfIface::VideoProcessor, vp, VpGetFilter, {k, f}), fx(rd32(f)));
            const GuestAddr mx = filled(4, 0);
            (void)memory.write_u32(mx, rd32(r + 4));
            put(fmt("%s SetFilteringValue(%u, max)", tag.c_str(), k), hr(MfIface::VideoProcessor, vp, VpSetFilter, {k, mx}));
            const GuestAddr f2 = filled(4, 0);
            put(fmt("%s GetFilteringValue(%u) after", tag.c_str(), k), hr(MfIface::VideoProcessor, vp, VpGetFilter, {k, f2}),
                fx(rd32(f2)));
        }
    }
    if (list && rd32(n)) {
        for (u32 k = 1; k <= 12; ++k) get_filter(fmt("pm after modes GetFilteringValue(%u)", k), k);
        for (u32 i = 0; i < rd32(n); ++i) {
            const std::string tag = fmt("pm again mode %u", i);
            put(tag + " SetVideoProcessorMode", hr(MfIface::VideoProcessor, vp, VpSetMode, {list + 16 * i}));
            const GuestAddr caps = filled(40, 0);
            const u32 y = hr(MfIface::VideoProcessor, vp, VpCaps, {list + 16 * i, caps});
            put(tag + " caps", y,
                fmt("noise %x detail %x procamp %x ops %x", rd32(caps + 32), rd32(caps + 36), rd32(caps + 24), rd32(caps + 28)));
            for (u32 k = 1; k <= 12; ++k) get_filter(fmt("%s GetFilteringValue(%u)", tag.c_str(), k), k);
            all_values(tag + " GetProcAmpValues(all)");
            put(tag + " SetFilteringValue(7, 1)", hr(MfIface::VideoProcessor, vp, VpSetFilter, {7, one(fixed(1, 0))}));
            put(tag + " SetFilteringValue(7, 0.5)", hr(MfIface::VideoProcessor, vp, VpSetFilter, {7, one(fixed(0, 0x8000))}));
            put(tag + " SetFilteringValue(7, 0)", hr(MfIface::VideoProcessor, vp, VpSetFilter, {7, one(0)}));
            get_filter(tag + " GetFilteringValue(7) after sets", 7);
            put(tag + " SetFilteringValue(1, 0.5)", hr(MfIface::VideoProcessor, vp, VpSetFilter, {1, one(fixed(0, 0x8000))}));
            get_filter(tag + " GetFilteringValue(1) after 0.5", 1);
        }
    }
    mgr.runtime().task_free(list);
    rel(vp);
    rel(h);
    rel(stream);
    put("pm Shutdown", hr(MfIface::MediaSink, sink, SinkShutdown));
    rel(sink);
    (void)hr(MfIface::Activate, act, ShutdownObject);
    rel(act);
    std::vector<std::string> want;
    for (const auto& l : rec.section(sec))
        if (l.rfind("pm probe window", 0) != 0 && l.find(": exception c0000005") == std::string::npos) want.push_back(l);
    const usize k = std::min(want.size(), got.size());
    for (usize i = 0; i < k; ++i) ASSERT_EQ(got[i], want[i]) << "row " << i;
    EXPECT_EQ(got.size(), want.size());
}

TEST_P(EvrSinkTest, QualityAndProcessorRowsReplay) {
    sec = "EVR quality and processor";
    // IMFQualityAdvise 3-7; IMFVideoProcessor (evr9.h).
    enum : u32 { QaSetDrop = 3, QaSetLevel, QaGetDrop, QaGetLevel, QaDropTime };
    constexpr MfGuid kLimits = mf_guid(0xdfcd8e4d, 0x30b5, 0x4567, 0xac, 0xaa, 0x8e, 0xb5, 0xb7, 0x85, 0x3d, 0xc9);
    const GuestAddr o = out_ptr();
    T("eq MFCreateVideoRendererActivate", mf_create_video_renderer_activate(mgr, marshaler, kWindow, o));
    const GuestAddr act = static_cast<GuestAddr>(rd_ptr(o));
    const GuestAddr so = out_ptr();
    T("eq ActivateObject", hr(MfIface::Activate, act, ActivateObject, {put_guid(ms::IID_IMFMediaSink), so}));
    const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(so));
    auto drop_time = [&](GuestAddr qa, i64 v) {
        const u64 b = static_cast<u64>(v);
        return is64 ? hr(MfIface::QualityAdvise, qa, QaDropTime, {b})
                    : hr(MfIface::QualityAdvise, qa, QaDropTime, {b & 0xFFFFFFFFull, b >> 32});
    };
    auto advise = [&](const std::string& tag) {
        auto [h, qa] = qi(MfIface::MediaSink, sink, ms::IID_IMFQualityAdvise);
        T(tag + " QI IMFQualityAdvise", h);
        auto [h2, q2] = qi(MfIface::MediaSink, sink, ms::IID_IMFQualityAdvise2);
        T(tag + " QI IMFQualityAdvise2", h2);
        rel(q2);
        auto [h3, q3] = qi(MfIface::MediaSink, sink, kLimits);
        T(tag + " QI IMFQualityAdviseLimits", h3);
        rel(q3);
        if (h != S_OK_HR) return;
        GuestAddr v = filled(4, 0xCC);
        u32 x = hr(MfIface::QualityAdvise, qa, QaGetDrop, {v});
        T(tag + " GetDropMode", x, std::to_string(x == S_OK_HR ? rd32(v) : rd32(v) & 0xFF));
        v = filled(4, 0xCC);
        x = hr(MfIface::QualityAdvise, qa, QaGetLevel, {v});
        T(tag + " GetQualityLevel", x, std::to_string(x == S_OK_HR ? rd32(v) : rd32(v) & 0xFF));
        T(tag + " GetDropMode(NULL)", hr(MfIface::QualityAdvise, qa, QaGetDrop, {0}));
        T(tag + " GetQualityLevel(NULL)", hr(MfIface::QualityAdvise, qa, QaGetLevel, {0}));
        for (u32 i = 0; i <= 6; ++i) {
            x = hr(MfIface::QualityAdvise, qa, QaSetDrop, {i});
            v = filled(4, 0xCC);
            (void)hr(MfIface::QualityAdvise, qa, QaGetDrop, {v});
            T(fmt("%s SetDropMode(%u)", tag.c_str(), i), x, fmt("now %u", rd32(v) & (rd32(v) == 0xCCCCCCCCu ? 0xFFu : ~0u)));
        }
        (void)hr(MfIface::QualityAdvise, qa, QaSetDrop, {0});
        for (u32 i = 0; i <= 6; ++i) {
            x = hr(MfIface::QualityAdvise, qa, QaSetLevel, {i});
            v = filled(4, 0xCC);
            (void)hr(MfIface::QualityAdvise, qa, QaGetLevel, {v});
            T(fmt("%s SetQualityLevel(%u)", tag.c_str(), i), x, fmt("now %u", rd32(v) & (rd32(v) == 0xCCCCCCCCu ? 0xFFu : ~0u)));
        }
        (void)hr(MfIface::QualityAdvise, qa, QaSetLevel, {0});
        T(tag + " DropTime(0)", drop_time(qa, 0));
        T(tag + " DropTime(1 s)", drop_time(qa, 10000000));
        T(tag + " DropTime(-1)", drop_time(qa, -1));
        rel(qa);
    };
    auto range_text = [&](GuestAddr r) {
        return fmt("min %d max %d def %d step %d", static_cast<i32>(rd32(r)), static_cast<i32>(rd32(r + 4)),
                   static_cast<i32>(rd32(r + 8)), static_cast<i32>(rd32(r + 12)));
    };
    auto processor = [&](const std::string& tag, bool typed) {
        GuestAddr vp = 0;
        T(tag + " MR_VIDEO_MIXER_SERVICE IMFVideoProcessor",
          svc(MfIface::MediaSink, sink, ms::MR_VIDEO_MIXER_SERVICE, ms::IID_IMFVideoProcessor, &vp));
        if (!vp) return;
        if (!typed) {
            const GuestAddr n = filled(4, 0xCC), mo = out_ptr();
            T(tag + " GetAvailableVideoProcessorModes", hr(MfIface::VideoProcessor, vp, VpModes, {n, mo}),
              fmt("count %u", rd32(n) & 0xFFFF));
        } else {
            // The modes and their caps (DXVA2_VideoProcessorCaps, dxva2api.h).
            const GuestAddr n = filled(4, 0xCC), mo = out_ptr();
            T(tag + " GetAvailableVideoProcessorModes", hr(MfIface::VideoProcessor, vp, VpModes, {n, mo}), fmt("count %u", rd32(n)));
            const GuestAddr list = static_cast<GuestAddr>(rd_ptr(mo));
            for (u32 i = 0; list && i < rd32(n); ++i) {
                MfGuid g{};
                (void)MfAttributeStore::read_guid(marshaler, list + 16 * i, g);
                F(fmt("%s mode %u", tag.c_str(), i), guid_text(g));
                const GuestAddr caps = filled(40, 0xCC);
                const u32 x = hr(MfIface::VideoProcessor, vp, VpCaps, {list + 16 * i, caps});
                T(fmt("%s mode %u GetVideoProcessorCaps", tag.c_str(), i), x,
                  fmt("devcaps %08x pool %u fwd %u ops %08x deint %08x amp %08x filter %08x", rd32(caps), rd32(caps + 4),
                      rd32(caps + 8), rd32(caps + 28), rd32(caps + 20), rd32(caps + 24), rd32(caps + 32)));
            }
            mgr.runtime().task_free(list);
        }
        T(tag + " GetAvailableVideoProcessorModes(NULL)", hr(MfIface::VideoProcessor, vp, VpModes, {0, 0}));
        const GuestAddr g = filled(16, 0);
        const u32 hm = hr(MfIface::VideoProcessor, vp, VpGetMode, {g});
        T(tag + " GetVideoProcessorMode", hm, rd64(g) == 0 && rd64(g + 8) == 0 ? "GUID_NULL" : "other");
        T(tag + " GetProcAmpRange(Brightness, NULL)", hr(MfIface::VideoProcessor, vp, VpAmpRange, {1, 0}));
        for (u32 amp = 1; amp <= 8; amp <<= 1) {
            const GuestAddr r = filled(16, 0);
            const u32 x = hr(MfIface::VideoProcessor, vp, VpAmpRange, {amp, r});
            T(fmt("%s GetProcAmpRange(%u)", tag.c_str(), amp), x, range_text(r));
        }
        {
            const GuestAddr v = filled(16, 0);
            const u32 x = hr(MfIface::VideoProcessor, vp, VpAmpValues, {0xF, v});
            T(tag + " GetProcAmpValues(all)", x,
              fmt("b %d c %d h %d s %d", static_cast<i32>(rd32(v)), static_cast<i32>(rd32(v + 4)), static_cast<i32>(rd32(v + 8)),
                  static_cast<i32>(rd32(v + 12))));
            T(tag + " SetProcAmpValues(0, values)", hr(MfIface::VideoProcessor, vp, VpSetAmp, {0, v}));
        }
        {
            const GuestAddr r = filled(16, 0), f = filled(4, 0);
            T(tag + " GetFilteringRange(NoiseFilterLumaLevel)", hr(MfIface::VideoProcessor, vp, VpFilterRange, {1, r}), range_text(r));
            T(tag + " GetFilteringValue(NoiseFilterLumaLevel)", hr(MfIface::VideoProcessor, vp, VpGetFilter, {1, f}),
              std::to_string(static_cast<i32>(rd32(f))));
            T(tag + " GetFilteringRange(99)", hr(MfIface::VideoProcessor, vp, VpFilterRange, {99, r}));
        }
        GuestAddr bg = filled(4, 0);
        u32 x = hr(MfIface::VideoProcessor, vp, VpGetBg, {bg});
        T(tag + " GetBackgroundColor", x, fmt("%08x", rd32(bg)));
        T(tag + " SetBackgroundColor(00ff0000)", hr(MfIface::VideoProcessor, vp, VpSetBg, {0x00ff0000}));
        bg = filled(4, 0);
        x = hr(MfIface::VideoProcessor, vp, VpGetBg, {bg});
        T(tag + " GetBackgroundColor after set", x, fmt("%08x", rd32(bg)));
        rel(vp);
    };
    advise("eq untyped");
    processor("eq untyped", false);
    const GuestAddr ss = out_ptr();
    (void)hr(MfIface::MediaSink, sink, GetStreamSinkByIndex, {0, ss});
    const GuestAddr stream = static_cast<GuestAddr>(rd_ptr(ss));
    const GuestAddr ho = out_ptr();
    (void)hr(MfIface::StreamSink, stream, SsGetMediaTypeHandler, {ho});
    const GuestAddr h = static_cast<GuestAddr>(rd_ptr(ho));
    T("eq SetCurrentMediaType NV12 176x144",
      hr(MfIface::MediaTypeHandler, h, HSetCurrent, {video_type(mft::MFVideoFormat_NV12, 176, 144, true, 1, true)}));
    advise("eq typed");
    processor("eq typed", true);
    rel(h);
    rel(stream);
    T("eq Shutdown", hr(MfIface::MediaSink, sink, SinkShutdown));
    advise("eq after Shutdown");
    rel(sink);
    (void)hr(MfIface::Activate, act, ShutdownObject);
    rel(act);
}

}  // namespace
