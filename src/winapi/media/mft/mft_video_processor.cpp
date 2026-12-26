// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_video_processor.hpp"

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mfplat.hpp"
#include "winapi/media/mft/mft_companions.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <utility>
#include <sstream>
#include <string>

namespace vitreo::winapi::inline mft {

using namespace mft;
using vitreo::media::PixelFormat;

namespace {

constexpr u32 kMfEInvalidRequest = 0xC00D36B2u;    // mferror.h MF_E_INVALIDREQUEST
constexpr u32 kMfEUnsupportedFormat = 0xC00D3E98u;  // MF_E_UNSUPPORTED_FORMAT

// mfidl.h IIDs of IMFVideoProcessorControl and ...2 (the ...3 cell answers both).
constexpr MfGuid kIidControl = mf_guid(0xa3f675d5, 0x6119, 0x4f7f, 0xa1, 0x00, 0x1d, 0x8b, 0x28, 0x0f, 0x0e, 0xfb);
constexpr MfGuid kIidControl2 = mf_guid(0xbde633d3, 0xe1dc, 0x4a7f, 0xa6, 0x93, 0xbb, 0xae, 0x39, 0x9c, 0x4a, 0x20);
// mftransform.h MFT_SUPPORT_3DVIDEO; mfidl.h MF_XVP_DISABLE_FRC; mfapi.h MF_MT_VIDEO_3D.
constexpr MfGuid kMftSupport3DVideo = mf_guid(0x093f81b1, 0x4f2e, 0x4631, 0x81, 0x68, 0x79, 0x34, 0x03, 0x2a, 0x01, 0xd3);
constexpr MfGuid kXvpDisableFrc = mf_guid(0x2c0afa19, 0x7a97, 0x4d5a, 0x9e, 0xe8, 0x16, 0xd4, 0xfc, 0x51, 0x8d, 0x8c);
constexpr MfGuid kMtVideo3D = mf_guid(0xcb5e88cf, 0x7b5b, 0x476b, 0x85, 0xaa, 0x1c, 0xa5, 0xae, 0x18, 0x75, 0x55);
// "VP attrs {77f0bacb-17a8-4a50-9a7d-a5cc09d39d44} -> 00000000 u32=1": a key no SDK header names.
constexpr MfGuid kVpUnnamedAttr = mf_guid(0x77f0bacb, 0x17a8, 0x4a50, 0x9a, 0x7d, 0xa5, 0xcc, 0x09, 0xd3, 0x9d, 0x44);

enum : u32 {
    kGetStreamLimits = 3, kGetStreamCount, kGetStreamIDs, kDeleteInputStream = 11, kAddInputStreams,
};
enum : u32 {
    kSetBorderColor = 3, kSetSourceRectangle, kSetDestinationRectangle, kSetMirror, kSetRotation, kSetConstrictionSize,
    kSetRotationOverride, kEnableHardwareEffects, kGetSupportedHardwareEffects, kGetNaturalOutputType,
    kEnableSphericalVideoProcessing, kSetSphericalVideoProperties, kSetOutputDevice,
};
enum : u32 { kRtRegisterThreadsEx = 3, kRtUnregisterThreads, kRtSetWorkQueueEx };

struct Cap {
    MfGuid in;
    u32 hr;
    std::vector<MfGuid> list, same, scaled;
};

std::vector<MfGuid> names(const char* s) {
    std::vector<MfGuid> r;
    std::istringstream is(s);
    std::string n;
    while (is >> n)
        if (auto g = mft_subtype_from_name(n)) r.push_back(*g);
    return r;
}

/// The recorded capabilities ("== VP types", "== VP conversions").
const std::vector<Cap>& caps() {
    static const std::vector<Cap> v = [] {
        struct Raw {
            const char* in;
            u32 hr;
            const char* list;
            const char* same;
            const char* scaled;
        };
        static constexpr Raw kRaw[] = {
#include "winapi/media/mft/mft_video_processor_caps.inc"
        };
        std::vector<Cap> r;
        for (const auto& e : kRaw) {
            auto g = mft_subtype_from_name(e.in);
            if (!g) continue;
            r.push_back({*g, e.hr, names(e.list), names(e.same), names(e.scaled)});
        }
        return r;
    }();
    return v;
}

const Cap* cap_of(const MfGuid& in) {
    for (const auto& c : caps())
        if (c.in == in) return &c;
    return nullptr;
}

bool contains(const std::vector<MfGuid>& v, const MfGuid& g) { return std::find(v.begin(), v.end(), g) != v.end(); }

mfconv::Items partial_type(const MfGuid& sub) {
    // "VP unconfigured in 0 count -> 2": major and subtype only.
    mfconv::Items t;
    mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
    mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, sub);
    return t;
}

/// Releases a guest reference when it goes out of scope (declared before a
/// lock_guard, it runs after the lock is released).
struct ReleaseAfter {
    MfRuntime& rt;
    Marshaler& m;
    GuestAddr obj{0};
    ~ReleaseAfter() {
        if (obj != 0) (void)rt.release(m, obj);
    }
};

/// The DXGI_FORMAT of a D3D11 video format the GPU pass reads and writes
/// (Learn "Video Processor MFT", DXGI_FORMAT), 0 for every other format.
u32 dxgi_video_format(PixelFormat f) {
    switch (f) {
        case PixelFormat::NV12: return mfdxgi::kDxgiFormatNV12;
        case PixelFormat::P010: return mfdxgi::kDxgiFormatP010;
        case PixelFormat::YUY2: return 107;          // DXGI_FORMAT_YUY2
        case PixelFormat::AYUV: return 100;          // DXGI_FORMAT_AYUV
        case PixelFormat::RGB32: return 88;          // DXGI_FORMAT_B8G8R8X8_UNORM
        case PixelFormat::ARGB32: return mfdxgi::kDxgiFormatB8G8R8A8Unorm;
        case PixelFormat::A2R10G10B10: return 24;    // DXGI_FORMAT_R10G10B10A2_UNORM
        case PixelFormat::A16B16G16R16F: return 10;  // DXGI_FORMAT_R16G16B16A16_FLOAT
        default: return 0;
    }
}

/// @p t as a top-down picture with minimum-pitch rows: the contiguous
/// layout of a texture's subresource (Learn DXGI_FORMAT NV12).
MftVideoType texture_layout(const MftVideoType& t) {
    MftVideoType r = t;
    const u64 pitch = vitreo::media::pixel_min_pitch(t.format, t.width);
    r.stride = static_cast<i32>(pitch);
    r.image_size = static_cast<u32>(mft_image_size(t.format, t.width, t.height, static_cast<u32>(pitch)));
    return r;
}

u8 matrix_index(vitreo::media::ColorSpec::Matrix m) { return static_cast<u8>(m); }

i64 round_div(i64 a, i64 b) { return a >= 0 ? (a + b / 2) / b : -((-a + b / 2) / b); }

/// Bob: rebuilds the rows of the field not shown from the shown field's
/// neighbours (8-bit samples averaged; wider packed samples repeated).
void bob(const MftVideoType& t, std::vector<u8>& bytes, bool keep_bottom) {
    vitreo::media::PixelImage im;
    if (!mft_picture_view(t, bytes.data(), bytes.size(), im)) return;
    const auto& info = vitreo::media::pixel_format_info(t.format);
    const bool avg8 = info.bits == 8 && t.format != PixelFormat::Y41T && t.format != PixelFormat::Y42T;
    for (u32 p = 0; p < info.planes; ++p) {
        const u32 rows = vitreo::media::pixel_plane_rows(t.format, p, t.height);
        const u64 row_bytes = p == 0 ? vitreo::media::pixel_min_pitch(t.format, t.width)
                                     : static_cast<u64>(std::llabs(im.pitch[p]));
        for (u32 r = keep_bottom ? 0 : 1; r < rows; r += 2) {
            u8* dst = im.plane[p] + static_cast<i64>(r) * im.pitch[p];
            const i64 above = static_cast<i64>(r) - 1, below = static_cast<i64>(r) + 1;
            const u8* a = above >= 0 ? im.plane[p] + above * im.pitch[p] : nullptr;
            const u8* b = below < static_cast<i64>(rows) ? im.plane[p] + below * im.pitch[p] : nullptr;
            if (!a) a = b;
            if (!b) b = a;
            if (!a) continue;
            for (u64 i = 0; i < row_bytes; ++i) dst[i] = avg8 ? static_cast<u8>((a[i] + b[i] + 1) / 2) : a[i];
        }
    }
}

}  // namespace

// ---- object ---------------------------------------------------------------------------------

MfVideoProcessorMft::MfVideoProcessorMft(MfPlatManager& mgr)
    : MfTransformObject(mgr.runtime()), m_mgr(mgr), m_d3d(std::make_shared<MftD3DOutput>(mgr)) {}
MfVideoProcessorMft::~MfVideoProcessorMft() = default;

u32 MfVideoProcessorMft::create(MfPlatManager& mgr, Marshaler& m, const MfGuid& iid, GuestAddr out) {
    if (out == 0) return kEPointer;
    auto obj = std::make_shared<MfVideoProcessorMft>(mgr);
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
    const GuestAddr ret = *face == MfIface::Transform ? cell : mgr.table().cell_for(m, obj, *face);
    (void)m.write_ptr(out, ret);
    return ret ? kSOk : kEOutOfMemory;
}

std::optional<MfIface> MfVideoProcessorMft::query(const MfGuid& iid) const {
    // "VP QI IID_IMFVideoProcessorControl / {bde633d3-...} (2) / {2424b3f2-...} (3) -> 00000000".
    if (iid == kIidControl || iid == kIidControl2) return MfIface::VideoProcessorControl3;
    return MfTransformObject::query(iid);
}

void MfVideoProcessorMft::ensure_attributes(Marshaler& m) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (m_attrs) return;
    m_attrs = std::make_shared<MfAttributeObject>(rt());
    // "VP attrs count -> 00000000 3": MFT_SUPPORT_3DVIDEO 1, MF_SA_D3D11_AWARE 1, {77f0bacb-...} 1.
    m_attrs->attrs.set_u32(m, kMftSupport3DVideo, 1);
    m_attrs->attrs.set_u32(m, MF_SA_D3D11_AWARE, 1);
    m_attrs->attrs.set_u32(m, kVpUnnamedAttr, 1);
    m_attrs_cell = rt().table.create(m, m_attrs, MfIface::Attributes);
}

void MfVideoProcessorMft::on_final_release(Marshaler& m) {
    GuestAddr attrs = 0, held = 0;
    std::shared_ptr<MfAttributeObject> out_attrs;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        attrs = m_attrs_cell;
        m_attrs_cell = 0;
        out_attrs = std::move(m_out_attrs);
        held = drop_held_locked();
    }
    m_d3d->detach(m);  // outstanding samples stay valid
    if (held) (void)rt().release(m, held);
    if (out_attrs) (void)rt().table.release_object(m, out_attrs);
    if (attrs) (void)rt().release(m, attrs);
}

const std::vector<MfIface>& MfVideoProcessorMft::companions() const {
    // "VP QI IID_IMFRealTimeClientEx / IID_IMFGetService -> 00000000"; IMediaObject,
    // IPropertyStore, IMFRealTimeClient and the rest 80004002.
    static const std::vector<MfIface> v = {MfIface::VideoProcessorControl3, MfIface::RealTimeClientEx, MfIface::GetService};
    return v;
}

u64 MfVideoProcessorMft::call_companion(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::VideoProcessorControl3: return call_control(slot, m);
        case MfIface::GetService: return mft_get_service_call(MftServices::NoServices, m_mgr.table(), slot, m);
        case MfIface::RealTimeClientEx:
            // Not recorded beyond the QI: the decoders' recorded IMFRealTimeClientEx rules
            // (mft_companions.hpp).
            switch (slot) {
                case kRtRegisterThreadsEx: {
                    const GuestAddr pt = m.arg_ptr(1);
                    if (pt == 0) return kEPointer;
                    return m.read_u32(pt).value_or(0) == 0 || m.arg_ptr(2) == 0 ? kEInvalidArg : kSOk;
                }
                case kRtUnregisterThreads: return kSOk;
                case kRtSetWorkQueueEx: return kENotImpl;
                default: return kENotImpl;
            }
        default: return kENotImpl;
    }
}

std::optional<u64> MfVideoProcessorMft::call_stream_shape(u32 slot, Marshaler& m) {
    switch (slot) {
        case kGetStreamLimits:
            // "VP GetStreamLimits -> 00000000 in=1..4 out=1..1".
            for (usize i = 1; i <= 4; ++i)
                if (m.arg_ptr(i) == 0) return kEPointer;
            (void)m.write_u32(m.arg_ptr(1), 1);
            (void)m.write_u32(m.arg_ptr(2), 4);
            (void)m.write_u32(m.arg_ptr(3), 1);
            (void)m.write_u32(m.arg_ptr(4), 1);
            return kSOk;
        case kGetStreamIDs:
            // "VP GetStreamIDs -> 00000000": stream 0 in and out.
            if (m.arg32(1) < 1 || m.arg32(3) < 1) return kMfEBufferTooSmall;
            if (m.arg_ptr(2) == 0 || m.arg_ptr(4) == 0) return kEPointer;
            (void)m.write_u32(m.arg_ptr(2), 0);
            (void)m.write_u32(m.arg_ptr(4), 0);
            return kSOk;
        case kAddInputStreams: return kMfEInvalidStreamNumber;  // "AddInputStreams(1) -> c00d36b3"
        case kDeleteInputStream: return kMfEInvalidRequest;     // "DeleteInputStream(0) -> c00d36b2"
        default: return std::nullopt;
    }
}

// ---- types ----------------------------------------------------------------------------------

u32 MfVideoProcessorMft::check_type_locked(bool input, const mfconv::Items& t, MftVideoType& vt) const {
    const auto major = mfconv::get_guid(t, mfguid::MF_MT_MAJOR_TYPE);
    const auto sub = mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE);
    if (!major || *major != mfguid::MFMediaType_Video || !sub) return kMfEInvalidMediaType;  // "audio major -> c00d36b4"
    if (input) {
        const Cap* c = cap_of(*sub);
        if (!c || c->hr != kSOk) return kMfEInvalidMediaType;  // "SetInputType(420O 176x144) -> c00d36b4"
    } else {
        bool any = false;
        for (const auto& c : caps()) any = any || contains(c.same, *sub) || contains(c.scaled, *sub);
        if (!any) return kMfEInvalidMediaType;
    }
    const auto size = mfconv::get_u64(t, mfguid::MF_MT_FRAME_SIZE);
    if (!size) return kMfEAttributeNotFound;  // "SetInputType(NV12 without frame size) -> c00d36e6"
    const auto f = mft_pixel_format_of(*sub);
    if (!f) return kMfEInvalidMediaType;
    // "size 175x143 NV12 in -> c00d36b4", "1x1 -> c00d36b4", "2x2 -> 00000000".
    const auto& info = vitreo::media::pixel_format_info(*f);
    if ((*size >> 32) % info.chroma_div_x != 0 || static_cast<u32>(*size) % info.chroma_div_y != 0) return kMfEInvalidMediaType;
    const u32 hr = mft_parse_video_type(t, vt);
    if (hr == kEInvalidArg) return kMfEInvalidMediaType;
    return hr;
}

bool MfVideoProcessorMft::pair_ok_locked(const MftVideoType& in, const MftVideoType& out) const {
    const Cap* c = cap_of(in.subtype);
    if (!c) return false;
    const bool scaled = in.width != out.width || in.height != out.height;
    return contains(scaled ? c->scaled : c->same, out.subtype);
}

u32 MfVideoProcessorMft::publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out) {
    auto obj = std::make_shared<MfMediaTypeObject>(rt());
    for (const auto& it : items) obj->attrs.set(m, it);
    return m_mgr.publish(m, obj, MfIface::MediaType, out);
}

u32 MfVideoProcessorMft::get_available_type(Marshaler& m, bool input, u32 index, GuestAddr out) {
    MfGuid sub{};
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (input) {
            // "VP unconfigured input types: L8 L16 ... Y42T -> c00d36b9 count=36".
            if (index >= caps().size()) return kMfENoMoreTypes;
            sub = caps()[index].in;
        } else {
            // "unconfigured output types: -> c00d36b9 count=0"; after an input its recorded list
            // ("after NV12 output types: NV12 YUY2 ... D16 -> c00d36b9 count=21").
            const Cap* c = m_in ? cap_of(m_in_vt.subtype) : nullptr;
            if (!c || index >= c->list.size()) return kMfENoMoreTypes;
            sub = c->list[index];
        }
    }
    return publish_type(m, partial_type(sub), out);
}

u32 MfVideoProcessorMft::get_current_type(Marshaler& m, bool input, GuestAddr out) {
    mfconv::Items t;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        const auto& cur = input ? m_in : m_out;
        if (!cur) return kMfETransformTypeNotSet;
        t = *cur;
    }
    return publish_type(m, t, out);
}

u32 MfVideoProcessorMft::set_type(Marshaler& m, bool input, GuestAddr type, u32 flags) {
    if ((flags & ~kMftSetTypeTestOnly) != 0) return kEInvalidArg;
    const bool test = (flags & kMftSetTypeTestOnly) != 0;
    std::optional<mfconv::Items> items;
    if (type != 0) {
        u32 hr = kSOk;
        items = m_mgr.types().read_type(m, type, hr);
        if (!items) return hr;
    }
    ReleaseAfter drop{rt(), m};
    std::lock_guard<std::mutex> lock(m_mu);
    auto& cur = input ? m_in : m_out;
    if (!items) {
        // "SetInputType(NULL) unconfigured -> 00000000", "configured -> 00000000"; the output stays.
        if (!test) {
            cur.reset();
            if (input) drop.obj = drop_held_locked();
        }
        return kSOk;
    }
    MftVideoType vt;
    u32 hr = check_type_locked(input, *items, vt);
    if (hr != kSOk) return hr;
    if (input && m_out && !pair_ok_locked(vt, m_out_vt)) return kMfEInvalidMediaType;
    if (!input && m_in && !pair_ok_locked(m_in_vt, vt)) return kMfEInvalidMediaType;  // "VP same L8-> ... L16:c00d36b4"
    // "SetInputType(NV12) TEST_ONLY -> 00000000", "GetInputCurrentType after TEST_ONLY -> c00d6d60".
    if (test) return kSOk;
    cur = std::move(items);
    (input ? m_in_vt : m_out_vt) = vt;
    if (input) drop.obj = drop_held_locked();
    return kSOk;
}

// ---- stream info, status, attributes, messages ---------------------------------------------------

u32 MfVideoProcessorMft::get_input_stream_info(Marshaler&, MftInputStreamInfo& out) {
    std::lock_guard<std::mutex> lock(m_mu);
    // "unconfigured GetInputStreamInfo -> 00000000 latency=0 flags=0 size=0 lookahead=0 align=0";
    // "NV12->RGB32 ... size=38016 ... align=0".
    out.size = m_in ? m_in_vt.image_size : 0;
    return kSOk;
}

u32 MfVideoProcessorMft::get_output_stream_info(Marshaler&, MftOutputStreamInfo& out) {
    std::lock_guard<std::mutex> lock(m_mu);
    // "GetOutputStreamInfo -> 00000000 flags=0 size=101376 align=0": caller-allocated samples.
    out.size = m_out ? m_out_vt.image_size : 0;
    // D3D11 mode (Learn-only until mf_m4_d3d_video_probe): "Direct3D-Aware MFTs" -- the MFT
    // provides texture samples; cbSize stays the output type's image size.
    if (d3d_textures_locked()) out.flags |= kMftOutputStreamProvidesSamples;
    return kSOk;
}

u32 MfVideoProcessorMft::get_attributes(Marshaler& m, GuestAddr out) {
    ensure_attributes(m);
    GuestAddr cell = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        cell = m_attrs_cell;
    }
    if (cell == 0) return kEOutOfMemory;
    rt().add_ref(m, cell);  // "VP GetAttributes -> 00000000", the same store every call
    (void)m.write_ptr(out, cell);
    return kSOk;
}

u32 MfVideoProcessorMft::get_output_stream_attributes(Marshaler& m, GuestAddr out) {
    // "VP GetOutputStreamAttributes(0) count -> 00000000 0".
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

u32 MfVideoProcessorMft::get_input_status(Marshaler& m, GuestAddr flags) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_in) return kMfETransformTypeNotSet;  // "unconfigured GetInputStatus -> c00d6d60 0"
    (void)m.write_u32(flags, m_held ? 0u : kMftInputStatusAcceptData);
    return kSOk;
}

u32 MfVideoProcessorMft::get_output_status(Marshaler& m, GuestAddr flags) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_in || !m_out) return kMfETransformTypeNotSet;  // "unconfigured GetOutputStatus -> c00d6d60 0"
    const bool ready = m_held && (m_held->passthrough ? !m_held->done : !m_held->slots.empty());
    (void)m.write_u32(flags, ready ? kMftOutputStatusSampleReady : 0u);
    return kSOk;
}

u32 MfVideoProcessorMft::set_output_bounds(i64, i64) { return kENotImpl; }
u32 MfVideoProcessorMft::process_event(Marshaler&, GuestAddr) { return kENotImpl; }

bool MfVideoProcessorMft::deep_input_locked() const {
    return m_in && vitreo::media::pixel_format_info(m_in_vt.format).bits > 8;
}

u32 MfVideoProcessorMft::process_message(Marshaler& m, u32 message, u64 param) {
    if (message == kMftMessageSetD3DManager) return set_d3d_manager(m, static_cast<GuestAddr>(param));
    ReleaseAfter drop{rt(), m};
    std::lock_guard<std::mutex> lock(m_mu);
    switch (message) {
        case kMftMessageNotifyBeginStreaming:
            // "unconfigured ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0) -> 00000001",
            // "P010->ARGB32 ... BEGIN_STREAMING -> 00000001", "NV12->RGB32 ... -> 00000000".
            return !m_in || !m_out || deep_input_locked() ? kSFalse : kSOk;
        case kMftMessageCommandFlush:
            drop.obj = drop_held_locked();  // "COMMAND_FLUSH -> 00000000", "after flush out -> c00d6d72"
            m_grid = false;
            m_d3d->cancel_waits();  // a ProcessOutput waiting for a free sample re-checks
            return kSOk;
        case kMftMessageCommandDrain:
            return kSOk;  // "drain out -> 00000000 ... bc=22": the held input is still delivered
        default:
            return kSOk;
    }
}

// ---- streaming ------------------------------------------------------------------------------

bool MfVideoProcessorMft::frc_disabled_locked() const {
    return m_attrs && m_attrs->attrs.get_u32(kXvpDisableFrc).value_or(0) != 0;
}

u64 MfVideoProcessorMft::period_num_locked() const {
    const auto r = m_out_vt.frame_rate ? m_out_vt.frame_rate : m_in_vt.frame_rate;
    return r && r->first ? 10'000'000ull * r->second : 0;
}
u64 MfVideoProcessorMft::period_den_locked() const {
    const auto r = m_out_vt.frame_rate ? m_out_vt.frame_rate : m_in_vt.frame_rate;
    return r && r->first ? r->first : 1;
}

u32 MfVideoProcessorMft::process_input(Marshaler& m, GuestAddr sample, u32) {
    bool d3d = false, interlaced_type = false;
    u32 interlace_mode = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_in) return kMfETransformTypeNotSet;  // "unconfigured ProcessInput -> c00d6d60"
        if (sample == 0) return kEPointer;
        if (m_held) return kMfENotAccepting;  // "in 2 again before output -> c00d36b5"
        d3d = d3d_textures_locked() && dxgi_video_format(m_in_vt.format) != 0;
        interlaced_type = m_in_vt.interlaced;
        interlace_mode = m_in_vt.interlace_mode;
    }
    // MFSampleExtension_Interlaced / _BottomFieldFirst (Learn "Video Processor MFT": per-sample interlacing).
    const MftSampleFields fields = mft_sample_fields(rt(), m, sample, interlaced_type, interlace_mode);
    // D3D11 mode: a progressive input in a texture of the device is converted
    // on the GPU, its payload never read on the CPU; the sample is held.
    GuestAddr tex = 0;
    u32 sub = 0;
    const bool interlaced_in = fields.interlaced;
    const bool gpu = d3d && !interlaced_in && input_texture(m, sample, tex, sub);
    MftInputSample in;
    const u32 rhr = mft_read_input_sample(rt(), m, sample, in, !gpu);
    if (rhr != kSOk) return rhr;
    if (gpu) rt().add_ref(m, sample);
    ReleaseAfter undo{rt(), m, gpu ? sample : 0};
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_in) return kMfETransformTypeNotSet;
    if (m_held) return kMfENotAccepting;
    if (!gpu && in.bytes.size() < m_in_vt.image_size) return kEInvalidArg;
    Held h;
    h.bytes = std::move(in.bytes);
    if (gpu) {
        h.gpu_sample = std::exchange(undo.obj, 0);
        h.src_texture = tex;
        h.src_sub = sub;
    }
    h.interlaced = fields.interlaced;
    h.bottom_first = fields.bottom_first;
    const u64 pn = period_num_locked(), pd = period_den_locked();
    const i64 in_period = m_in_vt.frame_rate && m_in_vt.frame_rate->first
                              ? static_cast<i64>(10'000'000ull * m_in_vt.frame_rate->second / m_in_vt.frame_rate->first)
                              : static_cast<i64>(pn / pd);
    h.has_time = in.time.has_value();
    h.time = in.time.value_or(m_last_end);
    h.duration = in.duration.value_or(in_period);
    m_last_end = h.time + h.duration;
    if (frc_disabled_locked() || pn == 0) {
        // "30->60 DISABLE_FRC=1 after in 2 out -> ... time=666666 dur=333333": times pass through.
        h.passthrough = true;
    } else {
        if (!m_grid) {
            m_grid = true;
            m_origin = h.time;
            m_next_slot = 0;
        }
        // Slot k (time origin + k * pn / pd) is owed when its centre is within the input:
        // (2k + 1) * pn <= 2 * pd * (t + d - origin).
        const __int128 end = static_cast<__int128>(h.time + h.duration - m_origin);
        while (static_cast<__int128>(2 * m_next_slot + 1) * pn <= 2 * static_cast<__int128>(pd) * end) h.slots.push_back(m_next_slot++);
    }
    m_held = std::move(h);
    return kSOk;
}

u32 MfVideoProcessorMft::render_locked(const Held& h, u64 slot, std::vector<u8>& picture) const {
    // An input read back from its texture is in the texture's contiguous layout.
    return render_view_locked(h, slot, h.bytes, h.gpu_sample != 0 ? texture_layout(m_in_vt) : m_in_vt, m_out_vt,
                              picture);
}

u32 MfVideoProcessorMft::render_view_locked(const Held& h, u64 slot, std::vector<u8> src_bytes,
                                            const MftVideoType& in_vt, const MftVideoType& out_vt,
                                            std::vector<u8>& picture) const {
    if (h.interlaced && in_vt.height > 1) {
        // Which field this output shows: the first while the slot centre is in the input's first half.
        bool second = false;
        if (!h.passthrough) {
            const u64 pn = period_num_locked(), pd = period_den_locked();
            const __int128 centre2 = static_cast<__int128>(2 * slot + 1) * pn;  // 2 * pd * (centre - origin)
            const __int128 mid2 = 2 * static_cast<__int128>(pd) * (h.time - m_origin) + static_cast<__int128>(pd) * h.duration;
            second = centre2 > mid2;
        }
        const bool show_bottom = h.bottom_first != second;
        bob(in_vt, src_bytes, show_bottom);
    }
    vitreo::media::PixelImage src, dst;
    if (!mft_picture_view(in_vt, src_bytes.data(), src_bytes.size(), src)) return kEInvalidArg;
    picture.assign(out_vt.image_size, 0);
    if (!mft_picture_view(out_vt, picture.data(), picture.size(), dst)) return kEInvalidArg;
    vitreo::media::ConvertParams p;
    convert_params_locked(p);
    return vitreo::media::convert_image(src, dst, p) ? kSOk : kEFail;
}

void MfVideoProcessorMft::convert_params_locked(vitreo::media::ConvertParams& p) const {

    const auto& iinfo = vitreo::media::pixel_format_info(m_in_vt.format);
    const i32 W = static_cast<i32>(m_in_vt.width), H = static_cast<i32>(m_in_vt.height);
    // Source rectangle: SetSourceRectangle, else the input's MF_MT_MINIMUM_DISPLAY_APERTURE (then
    // GEOMETRIC, PAN_SCAN), clamped to the frame ("source out of range out -> ... bc=90"); an empty
    // one is the whole frame ("source inverted out -> ... bc=90"); rounded outward to the chroma
    // grid (Learn SetSourceRectangle).
    vitreo::media::PixelRect sr{0, 0, W, H};
    std::optional<vitreo::media::PixelRect> want = m_src_rect;
    if (!want) want = m_in_vt.min_aperture ? m_in_vt.min_aperture : m_in_vt.geo_aperture ? m_in_vt.geo_aperture : m_in_vt.pan_scan;
    if (want) {
        vitreo::media::PixelRect r{std::max(want->left, 0), std::max(want->top, 0), std::min(want->right, W), std::min(want->bottom, H)};
        if (r.width() > 0 && r.height() > 0) sr = r;
    }
    const i32 dx = iinfo.chroma_div_x, dy = iinfo.chroma_div_y;
    sr.left = (sr.left + dx - 1) / dx * dx;
    sr.top = (sr.top + dy - 1) / dy * dy;
    sr.right = std::min((sr.right + dx - 1) / dx * dx, W);
    sr.bottom = std::min((sr.bottom + dy - 1) / dy * dy, H);
    if (sr.width() <= 0 || sr.height() <= 0) sr = {0, 0, W, H};
    // Rotation: MF_MT_VIDEO_ROTATION (or SetRotationOverride) under ROTATION_NORMAL
    // ("rotated input NORMAL out -> ... bc=amb", "NONE out -> ... bc=0 corner=border").
    u32 rot = 0;
    if (m_rotation_mode == 1) rot = m_rotation_override ? m_rotation_override : m_in_vt.rotation;
    if (rot != 90 && rot != 180 && rot != 270) rot = 0;
    // Destination: SetDestinationRectangle or the whole output, the picture fitted inside with its
    // display aspect kept ("destination bottom half out -> ... bc=0 corner=border", "PAR 2:1 out ->
    // ... corner=border", "source 1,0,175,144 out -> ... corner=border").
    const i32 OW = static_cast<i32>(m_out_vt.width), OH = static_cast<i32>(m_out_vt.height);
    vitreo::media::PixelRect dr{0, 0, OW, OH};
    if (m_dst_rect) {
        vitreo::media::PixelRect r{std::max(m_dst_rect->left, 0), std::max(m_dst_rect->top, 0), std::min(m_dst_rect->right, OW),
                           std::min(m_dst_rect->bottom, OH)};
        if (r.width() > 0 && r.height() > 0) dr = r;
    }
    const auto ipar = m_in_vt.pixel_aspect.value_or(std::make_pair(1u, 1u));
    const auto opar = m_out_vt.pixel_aspect.value_or(std::make_pair(1u, 1u));
    double sdw = static_cast<double>(sr.width()) * (ipar.second ? static_cast<double>(ipar.first) / ipar.second : 1.0);
    double sdh = sr.height();
    if (rot == 90 || rot == 270) std::swap(sdw, sdh);
    const double opx = opar.second ? static_cast<double>(opar.first) / opar.second : 1.0;
    const double ddw = dr.width() * opx, ddh = dr.height();
    const double scale = std::min(ddw / sdw, ddh / sdh);
    const auto& oinfo = vitreo::media::pixel_format_info(m_out_vt.format);
    const i32 odx = oinfo.chroma_div_x, ody = oinfo.chroma_div_y;
    i32 pw = static_cast<i32>(std::lround(sdw * scale / opx)), ph = static_cast<i32>(std::lround(sdh * scale));
    pw = std::clamp(pw, 1, dr.width());
    ph = std::clamp(ph, 1, dr.height());
    i32 ox = dr.left + (dr.width() - pw) / 2, oy = dr.top + (dr.height() - ph) / 2;
    ox = ox / odx * odx;
    oy = oy / ody * ody;
    p.in = m_in_vt.color;
    p.out = m_out_vt.color;
    p.src_rect = sr;
    p.dst_rect = {ox, oy, std::min(ox + pw, OW), std::min(oy + ph, OH)};
    p.rotation = rot;
    p.mirror_h = (m_mirror & 1) != 0;  // MF_VIDEO_PROCESSOR_MIRROR: MIRROR_HORIZONTAL 1, MIRROR_VERTICAL 2
    p.mirror_v = (m_mirror & 2) != 0;
    p.border_argb = m_border;
    p.palette_in = m_in_vt.has_palette ? &m_in_vt.palette : nullptr;
    p.palette_out = m_out_vt.has_palette ? &m_out_vt.palette : nullptr;
}

u32 MfVideoProcessorMft::process_output(Marshaler& m, u32, MftOutputBuffer& b, GuestAddr status) {
    if (status == 0) return kEPointer;
    {
        bool d3d = false;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            d3d = m_in && m_out && d3d_textures_locked();
        }
        if (d3d) return process_output_d3d(m, b, status);
    }
    std::vector<u8> picture;
    MftVideoType out_vt;
    i64 time = 0, duration = 0;
    bool frc = false, deep = false;
    ReleaseAfter drop{rt(), m};
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_in || !m_out) return kMfETransformTypeNotSet;  // "unconfigured ProcessOutput -> c00d6d60"
        if (!m_held || (m_held->passthrough ? m_held->done : m_held->slots.empty())) {
            drop.obj = drop_held_locked();
            return kMfETransformNeedMoreInput;  // "after in 0 out -> c00d6d72"
        }
        if (b.sample == 0) return kEInvalidArg;  // caller-allocated ("flags=0")
    }
    // A texture input held when D3D11 mode was left: read back once.
    if (const u32 rb = read_back_held(m); rb != kSOk) return rb;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_held || (m_held->passthrough ? m_held->done : m_held->slots.empty())) return kMfETransformNeedMoreInput;
        const u64 slot = m_held->passthrough ? 0 : m_held->slots.front();
        const u32 hr = render_locked(*m_held, slot, picture);
        if (hr != kSOk) return hr;
        out_vt = m_out_vt;
        if (m_held->passthrough) {
            time = m_held->time;
            duration = m_held->duration;
        } else {
            const u64 pn = period_num_locked(), pd = period_den_locked();
            // "30->60 after in 0 out -> ... time=166667 dur=166666": round(k * T), floor(T).
            time = m_origin + round_div(static_cast<i64>(slot * pn), static_cast<i64>(pd));
            duration = static_cast<i64>(pn / pd);
            frc = true;
        }
        deep = deep_input_locked();
        frc = frc && !m_held->interlaced && !deep;
    }
    MftOutputTarget target;
    u32 hr = MftOutputTarget::open(rt(), m, b.sample, target);
    if (hr != kSOk) return hr;
    // A surface's size is checked once locked (mft_write_picture).
    if (!target.has_buffer() || (!target.is_surface() && target.max_length() < out_vt.image_size)) {
        target.close(m);
        return kMfEBufferTooSmall;  // "16-byte buffer out -> c00d36b1": the frame stays owed
    }
    hr = mft_write_picture(m, target, out_vt, picture);
    if (hr == kSOk) hr = target.set_time(m, time, duration);
    // "attrs=CleanPoint,Interlaced" (progressive output); the >8-bit path sets none ("attrs=none").
    if (hr == kSOk && !deep) hr = target.set_u32_attribute(m, MFSampleExtension_CleanPoint, 1);
    if (hr == kSOk && !deep) hr = target.set_u32_attribute(m, MFSampleExtension_Interlaced, out_vt.interlaced ? 1u : 0u);
    target.close(m);
    if (hr != kSOk) return hr;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_held) {
            if (m_held->passthrough) m_held->done = true;
            else if (!m_held->slots.empty()) m_held->slots.erase(m_held->slots.begin());
        }
    }
    b.status = 0;
    b.events = 0;
    write_output_buffer(m, b);
    (void)m.write_u32(status, frc ? 1u : 0u);  // "status=0x1" on frame-rate-converted progressive output
    return kSOk;
}

// ---- IMFVideoProcessorControl / 2 / 3 ---------------------------------------------------------

u32 MfVideoProcessorMft::natural_output_type(Marshaler& m, GuestAddr out) {
    mfconv::Items t;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_in) return kMfETransformTypeNotSet;
        // "VP GetNaturalOutputType -> 00000000 NV12 176x144", "natural output type count -> 10".
        mfconv::put_pair(t, mfguid::MF_MT_FRAME_SIZE, m_in_vt.width, m_in_vt.height);
        mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        mfconv::put_u32(t, mfguid::MF_MT_VIDEO_NOMINAL_RANGE, 1);
        mfconv::put_u32(t, MF_MT_VIDEO_ROTATION, 0);
        if (m_in_vt.frame_rate) mfconv::put_pair(t, mfguid::MF_MT_FRAME_RATE, m_in_vt.frame_rate->first, m_in_vt.frame_rate->second);
        const auto par = m_in_vt.pixel_aspect.value_or(std::make_pair(1u, 1u));
        mfconv::put_pair(t, mfguid::MF_MT_PIXEL_ASPECT_RATIO, par.first, par.second);
        mfconv::put_u32(t, kMtVideo3D, 0);
        mfconv::put_u32(t, mfguid::MF_MT_VIDEO_PRIMARIES, 2);  // MFVideoPrimaries_BT709
        mfconv::put_u32(t, mfguid::MF_MT_INTERLACE_MODE, 2);   // MFVideoInterlace_Progressive
        mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, mfguid::base_with(0x3231564E));  // FCC('NV12')
    }
    return publish_type(m, t, out);
}

u64 MfVideoProcessorMft::call_control(u32 slot, Marshaler& m) {
    // A processing change restarts the output timeline at the next input: in "== VP controls"
    // every output after a control call carries its input's own time ("source 0,0,88,72 out ->
    // ... time=666666", "mirror horizontal out -> ... time=1999998"), where uninterrupted
    // streaming keeps the frame-rate grid ("NV12->RGB32 ... after in 2 out -> ... time=666667").
    const u64 r = call_control_inner(slot, m);
    if (r == kSOk && slot >= kSetBorderColor && slot <= kSetRotationOverride) {
        std::lock_guard<std::mutex> lock(m_mu);
        m_grid = false;
    }
    return r;
}

u64 MfVideoProcessorMft::call_control_inner(u32 slot, Marshaler& m) {
    auto read_rect = [&](GuestAddr at, vitreo::media::PixelRect& r) {
        u8 raw[16];
        if (m.memory().read_bytes(at, raw, 16).is_err()) return false;
        std::memcpy(&r.left, raw, 4);
        std::memcpy(&r.top, raw + 4, 4);
        std::memcpy(&r.right, raw + 8, 4);
        std::memcpy(&r.bottom, raw + 12, 4);
        return true;
    };
    switch (slot) {
        case kSetBorderColor: {
            // "SetBorderColor(NULL) -> 00000000" (black), "(red) -> 00000000"; MFARGB: B, G, R, A bytes.
            const GuestAddr p = m.arg_ptr(1);
            u32 v = 0xFF000000u;
            if (p) {
                u8 c[4];
                if (m.memory().read_bytes(p, c, 4).is_err()) return kEPointer;
                v = static_cast<u32>(c[0]) | (static_cast<u32>(c[1]) << 8) | (static_cast<u32>(c[2]) << 16) | (static_cast<u32>(c[3]) << 24);
            }
            std::lock_guard<std::mutex> lock(m_mu);
            m_border = v;
            return kSOk;
        }
        case kSetSourceRectangle:
        case kSetDestinationRectangle: {
            // NULL: the whole frame ("SetSourceRectangle(NULL) -> 00000000").
            const GuestAddr p = m.arg_ptr(1);
            std::optional<vitreo::media::PixelRect> r;
            if (p) {
                vitreo::media::PixelRect x;
                if (!read_rect(p, x)) return kEPointer;
                r = x;
            }
            std::lock_guard<std::mutex> lock(m_mu);
            (slot == kSetSourceRectangle ? m_src_rect : m_dst_rect) = r;
            return kSOk;
        }
        case kSetMirror: {
            const u32 v = m.arg32(1);
            if (v > 3) return kSFalse;  // "SetMirror(7) -> 00000001"
            std::lock_guard<std::mutex> lock(m_mu);
            m_mirror = v;  // replaces the previous mirror ("mirror vertical out -> ... bc=amb mbc=amb")
            return kSOk;
        }
        case kSetRotation: {
            std::lock_guard<std::mutex> lock(m_mu);
            m_rotation_mode = m.arg32(1);  // "SetRotation(5) -> 00000000"; only ROTATION_NORMAL (1) rotates
            return kSOk;
        }
        case kSetConstrictionSize: {
            const GuestAddr p = m.arg_ptr(1);
            std::optional<std::pair<i32, i32>> c;
            if (p) {
                const i32 cx = static_cast<i32>(m.read_u32(p).value_or(0)), cy = static_cast<i32>(m.read_u32(p + 4).value_or(0));
                if (cx > 0 && cy > 0) c = std::make_pair(cx, cy);
            }
            std::lock_guard<std::mutex> lock(m_mu);
            m_constriction = c;  // kept; "constriction 88x72 out -> ... bc=90" (no visible change)
            return kSOk;
        }
        case kSetRotationOverride: {
            const u32 v = m.arg32(1);
            if (v != 0 && v != 90 && v != 180 && v != 270) return kEInvalidArg;  // "SetRotationOverride(45) -> 80070057"
            std::lock_guard<std::mutex> lock(m_mu);
            m_rotation_override = v;
            return kSOk;
        }
        case kEnableHardwareEffects:
            return kMfEInvalidRequest;  // "EnableHardwareEffects(TRUE / FALSE) -> c00d36b2"
        case kGetSupportedHardwareEffects:
            if (m.arg_ptr(1) == 0) return kEInvalidArg;  // "GetSupportedHardwareEffects(NULL) -> 80070057"
            return kMfEInvalidRequest;                    // "-> c00d36b2 0xcccc" (untouched)
        case kGetNaturalOutputType: {
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return kEPointer;  // Windows faults ("GetNaturalOutputType(NULL): exception c0000005")
            return natural_output_type(m, out);
        }
        case kEnableSphericalVideoProcessing:
            return kMfEUnsupportedFormat;  // "EnableSphericalVideoProcessing(TRUE / FALSE ...) -> c00d3e98"
        case kSetSphericalVideoProperties:
            return kSOk;  // "SetSphericalVideoProperties(0,0,0,1,90) -> 00000000"
        case kSetOutputDevice:
            return kSOk;  // "SetOutputDevice(NULL) -> 00000000"
        default:
            return kENotImpl;
    }
}

}  // namespace vitreo::winapi::mft

namespace vitreo::winapi::inline mft {

// ---- D3D11 mode ---------------------------------------------------------------------------------
// Learn-only until mf_m4_d3d_video_probe: the recorded adapter refuses D3D11
// mode ("VP D3D SET_D3D_MANAGER -> 80004002"), so every rule below is the
// plan's provisional one (decision 10), cited to Learn.

GuestAddr MfVideoProcessorMft::drop_held_locked() {
    const GuestAddr s = m_held ? m_held->gpu_sample : 0;
    m_held.reset();
    return s;
}

bool MfVideoProcessorMft::d3d_textures_locked() const {
    return m_d3d->active() && m_out && dxgi_video_format(m_out_vt.format) != 0;
}

MfTextureDesc MfVideoProcessorMft::d3d_desc_locked() const {
    const auto attr = [&](const MfGuid& key) -> std::optional<u32> {
        if (m_out_attrs) {
            if (auto v = m_out_attrs->attrs.get_u32(key)) return v;
        }
        if (m_attrs) return m_attrs->attrs.get_u32(key);
        return std::nullopt;
    };
    MfTextureDesc d{};
    d.width = m_out_vt.width;
    d.height = m_out_vt.height;
    d.format = dxgi_video_format(m_out_vt.format);
    // Learn MF_SA_D3D11_BINDFLAGS: a video processor's default is
    // D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE. YUY2 cannot be a
    // render target (Learn "Format Support for Direct3D Feature Level 11.0
    // Hardware": no RENDER_TARGET for DXGI_FORMAT_YUY2), so its default is
    // SHADER_RESOURCE alone (provisional, decision 10).
    const u32 default_bind = d.format == 107 ? mfdxgi::kBindShaderResource
                                             : mfdxgi::kBindRenderTarget | mfdxgi::kBindShaderResource;
    d.bind_flags = attr(mfdxgi::MF_SA_D3D11_BINDFLAGS).value_or(default_bind);
    d.usage = attr(mfdxgi::MF_SA_D3D11_USAGE).value_or(mfdxgi::kUsageDefault);
    if (d.usage == mfdxgi::kUsageDynamic) d.usage = mfdxgi::kUsageDefault;  // as the decoders' outputs
    if (d.usage == mfdxgi::kUsageStaging) {
        d.cpu_access_flags = mfdxgi::kCpuAccessRead | mfdxgi::kCpuAccessWrite;
        d.bind_flags = 0;  // Learn D3D11_USAGE_STAGING: no bind flags
    }
    if (attr(mfdxgi::MF_SA_D3D11_SHARED).value_or(0) != 0) d.misc_flags = mfdxgi::kMiscSharedKeyedMutex;
    else if (attr(mfdxgi::MF_SA_D3D11_SHARED_WITHOUT_MUTEX).value_or(0) != 0) d.misc_flags = mfdxgi::kMiscShared;
    return d;
}

u32 MfVideoProcessorMft::set_d3d_manager(Marshaler& m, GuestAddr manager) {
    if (manager == 0) {
        // Leaves D3D11 mode; outstanding samples stay valid. A texture input
        // still held is read back when it is output.
        m_d3d->detach(m);
        return kSOk;
    }
    MfRuntime& r = rt();
    MfD3D11Bridge* bridge = r.services.d3d11.get();
    // Learn "Direct3D-Aware MFTs": QueryInterface(IMFDXGIDeviceManager),
    // OpenDeviceHandle, GetVideoService(ID3D11Device).
    const GuestAddr scratch = r.task_alloc(48);
    if (scratch == 0) return kEOutOfMemory;
    const GuestAddr riid = scratch, out = scratch + 16, handle = scratch + 32;
    (void)MfAttributeStore::write_guid(m, riid, mfdxgi::kIidIMFDXGIDeviceManager);
    (void)m.write_ptr(out, 0);
    u32 hr = r.query(m, manager, riid, out);
    const GuestAddr face = hr == kSOk ? static_cast<GuestAddr>(m.read_ptr(out).value_or(0)) : 0;
    if (face == 0) {
        r.task_free(scratch);
        return kENoInterface;  // not a DXGI device manager
    }
    (void)m.write_ptr(handle, 0);
    const u64 open_args[2] = {face, handle};
    hr = r.call(m, face, 6, open_args, 2);  // OpenDeviceHandle
    const u64 h = hr == kSOk ? m.read_ptr(handle).value_or(0) : 0;
    bool ours = false;
    if (hr == kSOk) {
        (void)MfAttributeStore::write_guid(m, riid, mfdxgi::kIidID3D11Device);
        (void)m.write_ptr(out, 0);
        const u64 g[4] = {face, h, riid, out};
        const GuestAddr dev = r.call(m, face, 4, g, 4) == kSOk ? static_cast<GuestAddr>(m.read_ptr(out).value_or(0)) : 0;
        ours = dev != 0 && bridge != nullptr && bridge->device_of(dev) != 0;
        if (dev != 0) (void)r.release(m, dev);
    }
    r.task_free(scratch);
    if (!ours) {
        if (hr == kSOk) {
            const u64 c[2] = {face, h};
            (void)r.call(m, face, 3, c, 2);  // CloseDeviceHandle
        }
        (void)r.release(m, face);
        if (hr != kSOk) return hr;
        // The recorded answer for a device without a Vitreo D3D11 owner
        // ("VP D3D SET_D3D_MANAGER -> 80004002").
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat!VideoProcessorMFT: MFT_MESSAGE_SET_D3D_MANAGER with a "
                                 "device that is not one of Vitreo's D3D11 devices\n");
        return kENoInterface;
    }
    m_d3d->attach(m, face, h);  // takes the QueryInterface reference and the handle
    return kSOk;
}

bool MfVideoProcessorMft::input_texture(Marshaler& m, GuestAddr sample, GuestAddr& texture, u32& sub) {
    texture = 0;
    sub = 0;
    MfRuntime& r = rt();
    MfD3D11Bridge* bridge = r.services.d3d11.get();
    if (bridge == nullptr) return false;
    const GuestAddr scratch = r.task_alloc(48);
    if (scratch == 0) return false;
    const GuestAddr riid = scratch, out = scratch + 16, idx = scratch + 32;
    bool ok = false;
    // IMFSample::GetBufferByIndex(0), QI IMFDXGIBuffer, GetResource(ID3D11Texture2D), GetSubresourceIndex.
    (void)m.write_ptr(out, 0);
    const u64 gb[3] = {sample, 0, out};
    if (r.call(m, sample, mft_slot(MfIface::Sample, "GetBufferByIndex"), gb, 3) == kSOk) {
        const GuestAddr buf = static_cast<GuestAddr>(m.read_ptr(out).value_or(0));
        (void)MfAttributeStore::write_guid(m, riid, mfdxgi::kIidIMFDXGIBuffer);
        (void)m.write_ptr(out, 0);
        const GuestAddr dx = buf != 0 && r.query(m, buf, riid, out) == kSOk
                                 ? static_cast<GuestAddr>(m.read_ptr(out).value_or(0))
                                 : 0;
        if (dx != 0) {
            (void)MfAttributeStore::write_guid(m, riid, mfdxgi::kIidID3D11Texture2D);
            (void)m.write_ptr(out, 0);
            const u64 gr[3] = {dx, riid, out};
            const GuestAddr res = r.call(m, dx, 3, gr, 3) == kSOk ? static_cast<GuestAddr>(m.read_ptr(out).value_or(0)) : 0;
            (void)m.write_u32(idx, 0);
            const u64 gs[2] = {dx, idx};
            const bool have_sub = r.call(m, dx, 4, gs, 2) == kSOk;
            if (res != 0 && have_sub && bridge->texture_of(res) != 0) {
                texture = bridge->texture_of(res);
                sub = m.read_u32(idx).value_or(0);
                ok = true;  // the sample, held by the caller, keeps its buffer and texture
            }
            if (res != 0) (void)r.release(m, res);
            (void)r.release(m, dx);
        }
        if (buf != 0) (void)r.release(m, buf);
    }
    r.task_free(scratch);
    return ok;
}

u32 MfVideoProcessorMft::read_back_held(Marshaler& m) {
    GuestAddr tex = 0;
    u32 sub = 0;
    MftVideoType in_vt;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_held || m_held->gpu_sample == 0 || !m_held->bytes.empty()) return kSOk;
        tex = m_held->src_texture;
        sub = m_held->src_sub;
        in_vt = texture_layout(m_in_vt);
    }
    MfRuntime& r = rt();
    MfD3D11Bridge* bridge = r.services.d3d11.get();
    if (bridge == nullptr || !r.services.heap_alloc) return kEUnexpected;
    const GuestAddr stage = r.services.heap_alloc(in_vt.image_size, 16);
    if (stage == 0) return kEOutOfMemory;
    std::vector<u8> bytes(in_vt.image_size);
    u32 hr = bridge->read_subresource(tex, sub, stage, static_cast<u32>(in_vt.stride));
    if (hr == kSOk && m.memory().read_bytes(stage, bytes.data(), bytes.size()).is_err()) hr = kEPointer;
    r.services.heap_free(stage);
    if (hr != kSOk) return hr;
    std::lock_guard<std::mutex> lock(m_mu);
    if (m_held && m_held->src_texture == tex && m_held->bytes.empty()) m_held->bytes = std::move(bytes);
    return kSOk;
}

u32 MfVideoProcessorMft::process_output_d3d(Marshaler& m, MftOutputBuffer& b, GuestAddr status) {
    // Learn ProcessOutput: "If the MFT provides samples, pSample ... set to NULL".
    if (b.sample != 0) return kEInvalidArg;
    u32 cap = 0;
    u64 generation;
    ReleaseAfter drop{rt(), m};
    {
        std::lock_guard<std::mutex> lock(m_mu);
        generation = m_d3d->wait_generation();
        if (!d3d_textures_locked()) return kEInvalidArg;
        const u32 min = m_attrs ? m_attrs->attrs.get_u32(mfdxgi::MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT).value_or(0) : 0;
        // The decoders' cap (mft_d3d_output.hpp): the VP keeps no reference
        // pictures, but one rule for every provided-sample MFT.
        cap = std::max(min, 1u) + 17;
        if (!m_held || (m_held->passthrough ? m_held->done : m_held->slots.empty())) {
            drop.obj = drop_held_locked();
            return kMfETransformNeedMoreInput;
        }
    }
    // Back-pressure: every sample is out -> wait, with no MF lock held, for a
    // release, a flush, SET_D3D_MANAGER(0) or the MFT's end.
    if (!m_d3d->wait_for_slot(cap, generation)) {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!d3d_textures_locked()) return kEInvalidArg;  // back to client samples (pSample was NULL)
        if (!m_held) return kMfETransformNeedMoreInput;  // flushed while waiting
    }
    MftD3DOutput::Picture p;
    u64 slot = 0;
    bool frc = false, deep = false;
    std::shared_ptr<Held> snap;
    MftVideoType in_vt, out_vt;
    vitreo::media::ConvertParams cp;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_held || (m_held->passthrough ? m_held->done : m_held->slots.empty())) return kMfETransformNeedMoreInput;
        slot = m_held->passthrough ? 0 : m_held->slots.front();
        p.desc = d3d_desc_locked();
        if (m_held->passthrough) {
            p.time = m_held->time;
            p.duration = m_held->duration;
        } else {
            const u64 pn = period_num_locked(), pd = period_den_locked();
            p.time = m_origin + round_div(static_cast<i64>(slot * pn), static_cast<i64>(pd));
            p.duration = static_cast<i64>(pn / pd);
            frc = true;
        }
        deep = deep_input_locked();
        frc = frc && !m_held->interlaced && !deep;
        if (!deep) {
            p.attributes = {{MFSampleExtension_CleanPoint, 1}, {MFSampleExtension_Interlaced, m_out_vt.interlaced ? 1u : 0u}};
        }
        snap = std::make_shared<Held>(*m_held);
        in_vt = m_in_vt;
        out_vt = m_out_vt;
        convert_params_locked(cp);
    }
    const MftVideoType tex_out = texture_layout(out_vt);
    p.cpu_pitch = static_cast<u32>(tex_out.stride);
    p.cpu_bytes = tex_out.image_size;
    if (snap->gpu_sample != 0) {
        p.render_gpu = [snap, cp, in_vt](Marshaler&, MfD3D11Bridge& bridge, GuestAddr device, GuestAddr texture) -> u32 {
            MfVideoConvert c{};
            c.src_texture = snap->src_texture;
            c.src_sub = snap->src_sub;
            c.dst_texture = texture;
            c.dst_sub = 0;
            const vitreo::media::PixelRect sr = cp.src_rect, dr = cp.dst_rect;
            const i32 s4[4] = {sr.left, sr.top, sr.right, sr.bottom};
            const i32 d4[4] = {dr.left, dr.top, dr.right, dr.bottom};
            std::memcpy(c.src_rect, s4, sizeof s4);
            std::memcpy(c.dst_rect, d4, sizeof d4);
            c.rotation = cp.rotation;
            c.mirror_h = cp.mirror_h;
            c.mirror_v = cp.mirror_v;
            c.border_argb = cp.border_argb;
            c.src_matrix = matrix_index(cp.in.matrix);
            c.dst_matrix = matrix_index(cp.out.matrix);
            c.src_full_range = cp.in.full_range;
            c.dst_full_range = cp.out.full_range;
            c.src_siting = cp.in.chroma_siting;
            c.dst_siting = cp.out.chroma_siting;
            (void)in_vt;
            return bridge.convert_video(device, c);
        };
    }
    // The CPU form: the input (read back from its texture when it is one)
    // converted into the texture's contiguous layout.
    p.render_cpu = [this, snap, slot, in_vt, tex_out](Marshaler& wm, GuestAddr dst, u32) -> u32 {
        std::vector<u8> src = snap->bytes;
        MftVideoType src_vt = in_vt;
        MfD3D11Bridge* bridge = rt().services.d3d11.get();
        if (snap->gpu_sample != 0 && src.empty()) {
            src_vt = texture_layout(in_vt);
            src.resize(src_vt.image_size);
            // Read through the output's staging memory first: it is at least
            // as large only when the formats match, so use a stage of its own.
            const GuestAddr stage = rt().services.heap_alloc ? rt().services.heap_alloc(src_vt.image_size, 16) : 0;
            if (stage == 0 || bridge == nullptr) return kEOutOfMemory;
            u32 hr = bridge->read_subresource(snap->src_texture, snap->src_sub, stage, static_cast<u32>(src_vt.stride));
            if (hr == kSOk && wm.memory().read_bytes(stage, src.data(), src.size()).is_err()) hr = kEPointer;
            rt().services.heap_free(stage);
            if (hr != kSOk) return hr;
        }
        std::vector<u8> picture;
        u32 hr = kSOk;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            hr = render_view_locked(*snap, slot, std::move(src), src_vt, tex_out, picture);
        }
        if (hr != kSOk) return hr;
        return wm.memory().write_bytes(dst, picture.data(), picture.size()).is_ok() ? kSOk : kEPointer;
    };
    GuestAddr sample = 0;
    const u32 hr = m_d3d->make_sample(m, p, sample);
    if (hr != kSOk) return hr;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_held) {
            if (m_held->passthrough) m_held->done = true;
            else if (!m_held->slots.empty()) m_held->slots.erase(m_held->slots.begin());
        }
    }
    b.sample = sample;
    b.status = 0;
    b.events = 0;
    write_output_buffer(m, b);
    // MFT_OUTPUT_DATA_BUFFER::pSample (x64 +8, x86 +4): the provided sample.
    (void)m.write_ptr(b.at + (m.cpu_is_64bit() ? 8 : 4), sample);
    (void)m.write_u32(status, frc ? 1u : 0u);
    return kSOk;
}

}  // namespace vitreo::winapi::mft
