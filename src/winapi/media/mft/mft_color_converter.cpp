// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_color_converter.hpp"

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mfplat.hpp"
#include "winapi/media/mft/mft_companions.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"

#include <cstring>

namespace vitreo::winapi::inline mft {

using namespace mft;
using vitreo::media::PixelFormat;

namespace {

constexpr u32 kMfETransformPropertyVariantTypeWrong = 0xC00D6D67u;  // mferror.h

// wmcodecdsp.h MFPKEY_COLORCONV_*: {dc9100be-1228-416c-9948-6f38f479654f} pid 1..7.
constexpr MfGuid kColorConvFmtid = mf_guid(0xdc9100be, 0x1228, 0x416c, 0x99, 0x48, 0x6f, 0x38, 0xf4, 0x79, 0x65, 0x4f);
constexpr u16 kPvEmpty = 0, kPvI4 = 3;
enum : u32 { kPsGetCount = 3, kPsGetAt, kPsGetValue, kPsSetValue, kPsCommit };
enum : u32 { kCcSetMode = 3, kCcSetFullCroppingParam };
enum : u32 { kRtRegisterThreads = 3, kRtUnregisterThreads, kRtSetWorkQueue };

constexpr u32 fcc(char a, char b, char c, char d) {
    return static_cast<u32>(static_cast<u8>(a)) | (static_cast<u32>(static_cast<u8>(b)) << 8) |
           (static_cast<u32>(static_cast<u8>(c)) << 16) | (static_cast<u32>(static_cast<u8>(d)) << 24);
}
MfGuid base(u32 d) { return mfguid::base_with(d); }
// uuids.h MEDIASUBTYPE_RGB8.
constexpr MfGuid kDsRgb8 = mf_guid(0xe436eb7a, 0x524f, 0x11ce, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);

/// "CC unconfigured input types: YV12 YUY2 UYVY AYUV NV12 RGB32 RGB565 I420
/// IYUV YVYU RGB24 RGB555 {e436eb7a-...} fourcc-V216 fourcc-V410 NV11 Y41P
/// Y41T Y42T fourcc-YVU9 -> c00d36b9 count=20"; the output list is the first
/// 16 ("unconfigured output types: ... NV11 -> c00d36b9 count=16") and names
/// MFVideoFormat_RGB8 in place of the DirectShow GUID once an input is set
/// ("after NV12 output types: ... RGB555 RGB8 fourcc-V216 ...").
std::vector<MfGuid> listed_subtypes(bool input, bool after_input) {
    std::vector<MfGuid> v = {base(fcc('Y', 'V', '1', '2')), base(fcc('Y', 'U', 'Y', '2')), base(fcc('U', 'Y', 'V', 'Y')),
                             base(fcc('A', 'Y', 'U', 'V')), base(fcc('N', 'V', '1', '2')), base(22),
                             base(23),                      base(fcc('I', '4', '2', '0')), base(fcc('I', 'Y', 'U', 'V')),
                             base(fcc('Y', 'V', 'Y', 'U')), base(20),                      base(24),
                             after_input ? base(41) : kDsRgb8, base(fcc('V', '2', '1', '6')), base(fcc('V', '4', '1', '0')),
                             base(fcc('N', 'V', '1', '1'))};
    if (input) {
        v.push_back(base(fcc('Y', '4', '1', 'P')));
        v.push_back(base(fcc('Y', '4', '1', 'T')));
        v.push_back(base(fcc('Y', '4', '2', 'T')));
        v.push_back(base(fcc('Y', 'V', 'U', '9')));
    }
    return v;
}

/// A subtype the object accepts: a listed one, or the MF / DirectShow twin
/// of a listed RGB subtype ("CC same NV12-> ... RGB8:ok" and
/// "{e436eb7a-...}:ok" are both accepted).
bool accepted(bool input, const MfGuid& s) {
    for (const auto& g : listed_subtypes(input, false))
        if (g == s || mft_directshow_subtype(g) == s || g == mft_directshow_subtype(s)) return true;
    return s == base(41);
}

mfconv::Items partial_type(const MfGuid& sub) {
    // "CC unconfigured in 0 count -> 4": major, FIXED_SIZE_SAMPLES 1, ALL_SAMPLES_INDEPENDENT 1, subtype.
    mfconv::Items t;
    mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
    mfconv::put_u32(t, mfguid::MF_MT_FIXED_SIZE_SAMPLES, 1);
    mfconv::put_u32(t, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
    mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, sub);
    return t;
}

std::vector<u8> palette_blob(const vitreo::media::PixelPalette& p) {
    std::vector<u8> b(1024);
    std::memcpy(b.data(), p.data(), 1024);
    return b;
}

}  // namespace

// ---- object ---------------------------------------------------------------------------------

MfColorConverterMft::MfColorConverterMft(MfPlatManager& mgr)
    : MfTransformObject(mgr.runtime()), m_mgr(mgr), m_dmo(mgr.runtime(), *this) {}

MfColorConverterMft::~MfColorConverterMft() = default;

u32 MfColorConverterMft::create(MfPlatManager& mgr, Marshaler& m, const MfGuid& iid, GuestAddr out) {
    if (out == 0) return kEPointer;
    auto obj = std::make_shared<MfColorConverterMft>(mgr);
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
    const GuestAddr ret = *face == MfIface::Transform ? cell : mgr.table().cell_for(m, obj, *face);
    (void)m.write_ptr(out, ret);
    return ret ? kSOk : kEOutOfMemory;
}

const vitreo::media::PixelPalette& MfColorConverterMft::default_palette() {
    static const vitreo::media::PixelPalette p = [] {
        vitreo::media::PixelPalette r{};
        u32 i = 0;
        for (u32 R = 0; R < 6; ++R)
            for (u32 G = 0; G < 6; ++G)
                for (u32 B = 0; B < 6; ++B) r[i++] = (B * 51) | ((G * 51) << 8) | ((R * 51) << 16);
        for (u32 k = 1; i < 256; ++k, ++i) {
            const u32 v = k * 255 / 41;
            r[i] = v | (v << 8) | (v << 16);
        }
        return r;
    }();
    return p;
}

const std::vector<MfIface>& MfColorConverterMft::companions() const {
    // "CC QI IID_IMediaObject / IID_IPropertyStore / IID_IMFRealTimeClient /
    // {e6a49e22-...} (IWMColorConvProps) / IID_IMFGetService -> 00000000"; every
    // other recorded interface 80004002.
    static const std::vector<MfIface> v = {MfIface::MediaObject, MfIface::PropertyStore, MfIface::RealTimeClient,
                                           MfIface::WMColorConvProps, MfIface::GetService};
    return v;
}

u64 MfColorConverterMft::call_companion(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::MediaObject: return m_dmo.call(slot, m);
        case MfIface::PropertyStore: return call_property_store(slot, m);
        case MfIface::WMColorConvProps: return call_color_conv_props(slot, m);
        case MfIface::RealTimeClient: return call_realtime(slot, m);
        case MfIface::GetService: return mft_get_service_call(MftServices::RateControlByQuery, m_mgr.table(), slot, m);
        default: return kENotImpl;
    }
}

// ---- types ----------------------------------------------------------------------------------

std::vector<mfconv::Items> MfColorConverterMft::input_list_locked() const {
    std::vector<mfconv::Items> r;
    for (const auto& g : listed_subtypes(true, false)) r.push_back(partial_type(g));
    return r;
}

std::vector<mfconv::Items> MfColorConverterMft::output_list_locked() const {
    std::vector<mfconv::Items> r;
    if (!m_in) {
        for (const auto& g : listed_subtypes(false, false)) r.push_back(partial_type(g));
        return r;
    }
    // "CC after NV12 out 0 count -> 11": the input's frame size, rate (as
    // 10^7 / AvgTimePerFrame: "u64=10000000,333333" for 30/1), aspect ratio
    // and interlace mode; the subtype's default stride and image size; the
    // whole frame as MF_MT_GEOMETRIC_APERTURE; RGB8 with a palette
    // ("out 12 count -> 12 ... MF_MT_PALETTE -> blob len=1024").
    const MftVideoType& in = m_in_vt;
    for (const auto& g : listed_subtypes(false, true)) {
        const auto f = mft_pixel_format_of(g);
        mfconv::Items t;
        mfconv::put_pair(t, mfguid::MF_MT_FRAME_SIZE, in.width, in.height);
        mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        const auto stride = mft_default_stride(g, *f, in.width);
        if (stride) mfconv::put_u32(t, mfguid::MF_MT_DEFAULT_STRIDE, *stride);
        mfconv::put_blob(t, mfguid::MF_MT_GEOMETRIC_APERTURE,
                         mft_video_area({0, 0, static_cast<i32>(in.width), static_cast<i32>(in.height)}));
        if (*f == PixelFormat::RGB8) mfconv::put_blob(t, mfguid::MF_MT_PALETTE, palette_blob(default_palette()));
        mfconv::put_u32(t, mfguid::MF_MT_FIXED_SIZE_SAMPLES, 1);
        if (in.frame_rate && in.frame_rate->second != 0) {
            const u64 avg = mfconv::frame_rate_to_average_time(in.frame_rate->first, in.frame_rate->second);
            if (avg != 0) mfconv::put_pair(t, mfguid::MF_MT_FRAME_RATE, 10'000'000u, static_cast<u32>(avg));
        }
        if (in.pixel_aspect) mfconv::put_pair(t, mfguid::MF_MT_PIXEL_ASPECT_RATIO, in.pixel_aspect->first, in.pixel_aspect->second);
        mfconv::put_u32(t, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        const u32 abs_stride = stride ? *stride : static_cast<u32>(vitreo::media::pixel_min_pitch(*f, in.width));
        mfconv::put_u32(t, mfguid::MF_MT_SAMPLE_SIZE, static_cast<u32>(mft_image_size(*f, in.width, in.height, abs_stride)));
        if (in.interlace_mode) mfconv::put_u32(t, mfguid::MF_MT_INTERLACE_MODE, in.interlace_mode);
        mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, g);
        r.push_back(std::move(t));
    }
    return r;
}

u32 MfColorConverterMft::check_type_locked(bool input, const mfconv::Items& t, MftVideoType& vt) const {
    const auto major = mfconv::get_guid(t, mfguid::MF_MT_MAJOR_TYPE);
    const auto sub = mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE);
    // "SetInputType(audio major) -> c00d36b4"; an unlisted subtype: "CC same NV12-> ... ARGB32" absent
    // from the lists, so refused as the MFT refuses every subtype it does not list.
    if (!major || *major != mfguid::MFMediaType_Video || !sub || !accepted(input, *sub)) return kMfEInvalidMediaType;
    // "SetInputType(NV12 without frame size) -> 80070057".
    const auto size = mfconv::get_u64(t, mfguid::MF_MT_FRAME_SIZE);
    if (!size) return kEInvalidArg;
    // "size 175x143 NV12 in -> 80070057", "1x1 -> 80070057", "2x2 -> 00000000";
    // "RGB32 out (175x143) -> 00000000": the chroma grid must divide the frame.
    if (const auto f = mft_pixel_format_of(*sub)) {
        const auto& info = vitreo::media::pixel_format_info(*f);
        if ((*size >> 32) % info.chroma_div_x != 0 || static_cast<u32>(*size) % info.chroma_div_y != 0) return kEInvalidArg;
    }
    u32 hr = mft_parse_video_type(t, vt);
    if (hr != kSOk) return hr;
    const auto& info = vitreo::media::pixel_format_info(vt.format);
    if (info.palette && !vt.has_palette) vt.palette = default_palette(), vt.has_palette = true;
    // "change input to NV12 352x288 with output set -> c00d36b4",
    // "NV12->RGB32 352x288 SetOutputType -> c00d36b4": one frame size.
    const MftVideoType* other = input ? (m_out ? &m_out_vt : nullptr) : (m_in ? &m_in_vt : nullptr);
    if (other && (other->width != vt.width || other->height != vt.height)) return kMfEInvalidMediaType;
    return kSOk;
}

u32 MfColorConverterMft::publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out) {
    auto obj = std::make_shared<MfMediaTypeObject>(rt());
    for (const auto& it : items) obj->attrs.set(m, it);
    return m_mgr.publish(m, obj, MfIface::MediaType, out);
}

u32 MfColorConverterMft::get_available_type(Marshaler& m, bool input, u32 index, GuestAddr out) {
    std::vector<mfconv::Items> list;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        list = input ? input_list_locked() : output_list_locked();
    }
    if (index >= list.size()) return kMfENoMoreTypes;  // "-> c00d36b9 count=20" / "count=16"
    return publish_type(m, list[index], out);
}

u32 MfColorConverterMft::get_current_type(Marshaler& m, bool input, GuestAddr out) {
    mfconv::Items t;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        const auto& cur = input ? m_in : m_out;
        if (!cur) return kMfETransformTypeNotSet;  // "unconfigured GetInputCurrentType -> c00d6d60"
        t = *cur;
    }
    return publish_type(m, t, out);
}

u32 MfColorConverterMft::set_type(Marshaler& m, bool input, GuestAddr type, u32 flags) {
    if ((flags & ~kMftSetTypeTestOnly) != 0) return kEInvalidArg;
    std::optional<mfconv::Items> items;
    if (type != 0) {
        u32 hr = kSOk;
        items = m_mgr.types().read_type(m, type, hr);
        if (!items) return hr;
    }
    std::lock_guard<std::mutex> lock(m_mu);
    auto& cur = input ? m_in : m_out;
    if (!items) {
        // "SetInputType(NULL) unconfigured -> c00d36b4", "SetInputType(NULL) configured -> 00000000"
        // (the output stays: "output after SetInputType(NULL) -> 00000000").
        if (!cur) return kMfEInvalidMediaType;
        cur.reset();
        if (input) m_held.reset();
        return kSOk;
    }
    MftVideoType vt;
    const u32 hr = check_type_locked(input, *items, vt);
    if (hr != kSOk) return hr;
    // "NV12->RGB32 176x144 output current count -> 00000000 10": the output type gains
    // MF_MT_FIXED_SIZE_SAMPLES 1.
    if (!input) mfconv::put_u32(*items, mfguid::MF_MT_FIXED_SIZE_SAMPLES, 1);
    // TEST_ONLY sets the type too: "SetInputType(NV12) TEST_ONLY -> 00000000",
    // "GetInputCurrentType after TEST_ONLY -> 00000000".
    cur = std::move(items);
    (input ? m_in_vt : m_out_vt) = vt;
    // "change input to YUY2 with output set -> 00000000", "output after input change -> 00000000".
    return kSOk;
}

// ---- stream info, status, messages ----------------------------------------------------------

u32 MfColorConverterMft::get_input_stream_info(Marshaler&, MftInputStreamInfo& out) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_in) return kMfETransformTypeNotSet;  // "unconfigured GetInputStreamInfo -> c00d6d60"
    out.size = m_in_vt.image_size;              // "latency=0 flags=0 size=38016 lookahead=0 align=1"
    out.alignment = 1;
    return kSOk;
}

u32 MfColorConverterMft::get_output_stream_info(Marshaler&, MftOutputStreamInfo& out) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_out) return kMfETransformTypeNotSet;  // "352x288 GetOutputStreamInfo -> c00d6d60"
    out.size = m_out_vt.image_size;              // "flags=0 size=101376 align=1": caller-allocated samples
    out.alignment = 1;
    return kSOk;
}

u32 MfColorConverterMft::get_attributes(Marshaler&, GuestAddr) { return kENotImpl; }  // "CC GetAttributes -> 80004001"
u32 MfColorConverterMft::get_output_stream_attributes(Marshaler&, GuestAddr) { return kENotImpl; }

u32 MfColorConverterMft::get_input_status(Marshaler& m, GuestAddr flags) {
    std::lock_guard<std::mutex> lock(m_mu);
    // "unconfigured GetInputStatus -> 00000000 MFT_INPUT_STATUS_ACCEPT_DATA".
    (void)m.write_u32(flags, m_held ? 0u : kMftInputStatusAcceptData);
    return kSOk;
}

u32 MfColorConverterMft::get_output_status(Marshaler&, GuestAddr) { return kENotImpl; }  // "GetOutputStatus -> 80004001 0"
u32 MfColorConverterMft::set_output_bounds(i64, i64) { return kENotImpl; }
u32 MfColorConverterMft::process_event(Marshaler&, GuestAddr) { return kENotImpl; }

u32 MfColorConverterMft::process_message(Marshaler&, u32 message, u64 param) {
    std::lock_guard<std::mutex> lock(m_mu);
    switch (message) {
        case kMftMessageCommandFlush:
            m_held.reset();  // "COMMAND_FLUSH -> 00000000", "after flush out -> c00d6d72"
            m_drained = false;
            return kSOk;
        case kMftMessageCommandDrain:
            // "drain out -> 00000000 ... bc=22": the held input is still converted.
            // Without an output type it stays held ("352x288 drain out -> c00d6d60") but
            // the next input replaces it ("352x288 in after drain -> 00000000").
            m_drained = m_held.has_value();
            return kSOk;
        case kMftMessageSetD3DManager:
            return param == 0 ? kSOk : kENotImpl;  // not Direct3D aware (Learn MFT_MESSAGE_SET_D3D_MANAGER)
        default:
            return kSOk;  // "unconfigured ProcessMessage(..., 0) -> 00000000" for every message
    }
}

// ---- streaming ------------------------------------------------------------------------------

u32 MfColorConverterMft::convert_locked(std::vector<u8>& picture) const {
    vitreo::media::PixelImage src, dst;
    if (!mft_picture_view(m_in_vt, const_cast<u8*>(m_held->bytes.data()), m_held->bytes.size(), src)) return kEInvalidArg;
    picture.assign(m_out_vt.image_size, 0);
    if (!mft_picture_view(m_out_vt, picture.data(), picture.size(), dst)) return kEInvalidArg;
    vitreo::media::ConvertParams p;
    p.in = m_in_vt.color;
    p.out = m_out_vt.color;
    p.palette_in = m_in_vt.has_palette ? &m_in_vt.palette : nullptr;
    p.palette_out = m_out_vt.has_palette ? &m_out_vt.palette : nullptr;
    // IWMColorConvProps::SetMode(1): interlaced, chroma per field (Learn).
    p.interlaced = m_in_vt.interlaced || m_mode == 1;
    return vitreo::media::convert_image(src, dst, p) ? kSOk : kEFail;
}

u32 MfColorConverterMft::process_input(Marshaler& m, GuestAddr sample, u32) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_in) return kMfETransformTypeNotSet;  // "unconfigured ProcessInput -> c00d6d60"
        if (sample == 0) return kEPointer;
        if (m_held && !m_drained) return kMfENotAccepting;  // "in 2 again before output -> c00d36b5"
    }
    MftInputSample in;
    const u32 rhr = mft_read_input_sample(rt(), m, sample, in);  // guest calls, no lock held
    if (rhr != kSOk) return rhr;
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_in) return kMfETransformTypeNotSet;
    if (m_held && !m_drained) return kMfENotAccepting;
    m_drained = false;
    // A payload shorter than one picture of the input type cannot be converted.
    if (in.bytes.size() < m_in_vt.image_size) return kEInvalidArg;
    m_held = Held{std::move(in.bytes), in.time, in.duration, 0};
    return kSOk;
}

u32 MfColorConverterMft::process_output(Marshaler& m, u32, MftOutputBuffer& b, GuestAddr status) {
    if (status == 0) return kEPointer;
    std::vector<u8> picture;
    MftVideoType out_vt;
    std::optional<i64> time, duration;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_held) return kMfETransformNeedMoreInput;  // "unconfigured ProcessOutput -> c00d6d72"
        if (!m_out) return kMfETransformTypeNotSet;       // "352x288 after in 0 out -> c00d6d60"
        if (b.sample == 0) return kEInvalidArg;           // caller-allocated output ("flags=0")
        const u32 hr = convert_locked(picture);
        if (hr != kSOk) return hr;
        out_vt = m_out_vt;
        time = m_held->time;
        duration = m_held->duration;
    }
    MftOutputTarget target;
    u32 hr = MftOutputTarget::open(rt(), m, b.sample, target);
    if (hr != kSOk) return hr;
    hr = mft_write_picture(m, target, out_vt, picture);  // "16-byte buffer out -> 80070057": the input stays held
    // "time=0 dur=333333 ... attrs=CleanPoint"; without input times "time=none dur=0".
    if (hr == kSOk) hr = target.set_time(m, time, duration.value_or(0));
    if (hr == kSOk) hr = target.set_u32_attribute(m, MFSampleExtension_CleanPoint, 1);
    target.close(m);
    if (hr != kSOk) return hr;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        m_held.reset();
        m_drained = false;
    }
    b.status = 0;
    b.events = 0;
    write_output_buffer(m, b);
    (void)m.write_u32(status, 0);
    return kSOk;
}

// ---- IPropertyStore / IWMColorConvProps / IMFRealTimeClient -----------------------------------

u64 MfColorConverterMft::call_property_store(u32 slot, Marshaler& m) {
    const u32 pv_size = m.cpu_is_64bit() ? 24 : 16;  // PROPVARIANT
    auto key_of = [&](GuestAddr at, MfGuid& g, u32& pid) {
        u8 raw[20];
        if (m.memory().read_bytes(at, raw, 20).is_err()) return false;
        std::memcpy(&g, raw, 16);
        std::memcpy(&pid, raw + 16, 4);
        return true;
    };
    auto write_pv = [&](GuestAddr at, u16 vt, i32 v) {
        std::vector<u8> pv(pv_size, 0);
        std::memcpy(pv.data(), &vt, 2);
        if (vt == kPvI4) std::memcpy(pv.data() + 8, &v, 4);
        (void)m.memory().write_bytes(at, pv.data(), pv_size);
    };
    switch (slot) {
        case kPsGetCount:
            if (m.arg_ptr(1) == 0) return kEPointer;
            (void)m.write_u32(m.arg_ptr(1), 7);  // "CC IPropertyStore GetCount -> 00000000 7"
            return kSOk;
        case kPsGetAt: {
            const u32 i = m.arg32(1);
            const GuestAddr out = m.arg_ptr(2);
            if (out == 0) return kEPointer;
            if (i >= 7) return kEInvalidArg;
            u8 raw[20];
            std::memcpy(raw, &kColorConvFmtid, 16);
            const u32 pid = i + 1;  // "IPropertyStore 0 {dc9100be-...} pid=1" .. "6 ... pid=7"
            std::memcpy(raw + 16, &pid, 4);
            (void)m.memory().write_bytes(out, raw, 20);
            return kSOk;
        }
        case kPsGetValue: {
            const GuestAddr k = m.arg_ptr(1), out = m.arg_ptr(2);
            if (k == 0 || out == 0) return kEPointer;
            MfGuid g;
            u32 pid = 0;
            if (!key_of(k, g, pid)) return kEPointer;
            if (g != kColorConvFmtid || pid < 1 || pid > 7) {
                write_pv(out, kPvEmpty, 0);
                return kMfETransformPropertyPidNotRecognized;
            }
            std::lock_guard<std::mutex> lock(m_mu);
            // "GetValue(MFPKEY_COLORCONV_MODE) -> 00000000 VT_I4 0", "..._SRCLEFT -> VT_I4 -1".
            write_pv(out, kPvI4, m_props[pid - 1]);
            return kSOk;
        }
        case kPsSetValue: {
            const GuestAddr k = m.arg_ptr(1), pv = m.arg_ptr(2);
            if (k == 0 || pv == 0) return kEPointer;
            MfGuid g;
            u32 pid = 0;
            if (!key_of(k, g, pid)) return kEPointer;
            u8 raw[12];
            if (m.memory().read_bytes(pv, raw, 12).is_err()) return kEPointer;
            u16 vt = 0;
            std::memcpy(&vt, raw, 2);
            if (g != kColorConvFmtid || pid < 1 || pid > 7) return kMfETransformPropertyPidNotRecognized;
            // "SetValue(SRCLEFT, VT_UI4 16) -> c00d6d67", "SetValue(MODE, VT_LPWSTR) -> c00d6d67".
            if (vt != kPvI4) return kMfETransformPropertyVariantTypeWrong;
            i32 v = 0;
            std::memcpy(&v, raw + 8, 4);
            std::lock_guard<std::mutex> lock(m_mu);
            m_props[pid - 1] = v;  // "SetValue(SRCLEFT, VT_I4 16) -> 00000000"
            return kSOk;
        }
        case kPsCommit:
            return kENotImpl;  // "CC Commit -> 80004001"
        default:
            return kENotImpl;
    }
}

u64 MfColorConverterMft::call_color_conv_props(u32 slot, Marshaler& m) {
    switch (slot) {
        case kCcSetMode: {
            // "SetMode(0) / (1) / (2) / (-1) -> 00000000".
            std::lock_guard<std::mutex> lock(m_mu);
            m_mode = static_cast<i32>(m.arg32(1));
            return kSOk;
        }
        case kCcSetFullCroppingParam: {
            std::array<i32, 6> v{};
            for (u32 i = 0; i < 6; ++i) v[i] = static_cast<i32>(m.arg32(1 + i));
            // "SetFullCroppingParam(-1,0,0,0,176,144) -> 80070057", "(0,0,0,0,0,0) -> 80070057",
            // "(0,0,0,0,500,500) -> 00000000".
            for (i32 x : v)
                if (x < 0) return kEInvalidArg;
            if (v[4] == 0 || v[5] == 0) return kEInvalidArg;
            std::lock_guard<std::mutex> lock(m_mu);
            m_crop = v;  // kept; the converted picture does not change ("crop src 16 out -> ... bc=90")
            return kSOk;
        }
        default:
            return kENotImpl;
    }
}

u64 MfColorConverterMft::call_realtime(u32 slot, Marshaler& m) {
    // Not recorded for this object (only "CC QI IID_IMFRealTimeClient -> 00000000"): the
    // decoders' recorded IMFRealTimeClient rules (mft_companions.hpp), SetWorkQueue S_OK.
    switch (slot) {
        case kRtRegisterThreads:
            return m.arg32(1) == 0 || m.arg_ptr(2) == 0 ? kEInvalidArg : kSOk;
        case kRtUnregisterThreads:
        case kRtSetWorkQueue:
            return kSOk;
        default:
            return kENotImpl;
    }
}

// ---- MftDmoHost ---------------------------------------------------------------------------------

namespace {

mfconv::AmMediaType partial_am(const MfGuid& sub) {
    // "DMO GetInputType 5 -> ... {e436eb7e-...} fmt=GUID_NULL fixed=1 sample=0 cb=0".
    mfconv::AmMediaType am;
    am.major = mfguid::MFMediaType_Video;
    am.subtype = mft_directshow_subtype(sub);
    am.fixed_size = 1;
    return am;
}

}  // namespace

u32 MfColorConverterMft::dmo_types(bool input, std::vector<mfconv::AmMediaType>& r) {
    std::lock_guard<std::mutex> lock(m_mu);
    r.clear();
    if (input || !m_in) {
        // "GetOutputType 0 before input -> 00000000": the partial list.
        for (const auto& t : input ? input_list_locked() : output_list_locked())
            r.push_back(partial_am(mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{})));
        return kSOk;
    }
    // "DMO GetOutputType 5 -> ... {e436eb7e-...} fmt=VideoInfo fixed=1 sample=101376 cb=88 176x144
    // bits=32": MFInitAMMediaTypeFromMFMediaType of each listed type, bottom-up RGB (the
    // listed DEFAULT_STRIDE is left out).
    for (auto t : output_list_locked()) {
        mfconv::Items no_stride;
        for (const auto& it : t)
            if (it.key != mfguid::MF_MT_DEFAULT_STRIDE) no_stride.push_back(it);
        mfconv::AmMediaType am;
        const MfGuid sub = mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{});
        if (mfconv::am_from_items(no_stride, mfguid::FORMAT_VideoInfo, 0, am) != kSOk || am.format.size() < 88) {
            r.push_back(partial_am(sub));
            continue;
        }
        am.subtype = mft_directshow_subtype(am.subtype);
        // BITMAPINFOHEADER at VIDEOINFOHEADER + 48: biBitCount +14, biCompression +16, biSizeImage +20,
        // biClrUsed +32. Subtypes MFInitAMMediaTypeFromMFMediaType leaves without a bit count get
        // their image's bits per pixel ("GetOutputType 13 -> ... fourcc-V216 ... bits=32 size=101376").
        u8* bih = am.format.data() + 48;
        u16 bits = 0;
        std::memcpy(&bits, bih + 14, 2);
        const u32 size = mfconv::get_u32(t, mfguid::MF_MT_SAMPLE_SIZE).value_or(0);
        if (bits == 0 && m_in_vt.width && m_in_vt.height) {
            bits = static_cast<u16>(u64{size} * 8 / (u64{m_in_vt.width} * m_in_vt.height));
            std::memcpy(bih + 14, &bits, 2);
            std::memcpy(bih + 20, &size, 4);
            if (mfguid::is_base(sub)) std::memcpy(bih + 16, &sub.data1, 4);  // the FourCC
        }
        const auto f = mft_pixel_format_of(sub);
        if (f && (*f == PixelFormat::RGB565 || *f == PixelFormat::RGB555)) {
            // "GetOutputType 6 -> ... {e436eb7b-...} ... cb=100": BI_BITFIELDS and the three masks.
            const u32 masks565[3] = {0xF800, 0x07E0, 0x001F}, masks555[3] = {0x7C00, 0x03E0, 0x001F};
            const u32* mk = *f == PixelFormat::RGB565 ? masks565 : masks555;
            const u32 bitfields = 3;
            std::memcpy(bih + 16, &bitfields, 4);
            const usize at = am.format.size();
            am.format.resize(at + 12);
            std::memcpy(am.format.data() + at, mk, 12);
        } else if (f && *f == PixelFormat::RGB8) {
            // "GetOutputType 12 -> ... {e436eb7a-...} ... cb=1112": 256 RGBQUADs (MFPaletteEntry order).
            const u32 used = 256;
            std::memcpy(bih + 32, &used, 4);
            const auto& pal = default_palette();
            const usize at = am.format.size();
            am.format.resize(at + 1024);
            std::memcpy(am.format.data() + at, pal.data(), 1024);
        }
        r.push_back(std::move(am));
    }
    return kSOk;
}

u32 MfColorConverterMft::dmo_current(bool input, mfconv::AmMediaType& am) {
    std::lock_guard<std::mutex> lock(m_mu);
    const auto& cur = input ? m_in : m_out;
    if (!cur) return kDmoETypeNotSet;
    if (mfconv::am_from_items(*cur, mfguid::FORMAT_VideoInfo, 0, am) != kSOk) return kDmoETypeNotSet;
    return kSOk;
}

u32 MfColorConverterMft::dmo_set_type(Marshaler&, bool input, const mfconv::AmMediaType& am, bool) {
    mfconv::Items items;
    if (mfconv::items_from_am(am, items) != kSOk) return kDmoETypeNotAccepted;
    std::lock_guard<std::mutex> lock(m_mu);
    MftVideoType vt;
    if (check_type_locked(input, items, vt) != kSOk) return kDmoETypeNotAccepted;
    // DMO_SET_TYPEF_TEST_ONLY sets the type as well ("DMO GetInputCurrentType after TEST_ONLY -> 00000000").
    (input ? m_in : m_out) = std::move(items);
    (input ? m_in_vt : m_out_vt) = vt;
    return kSOk;
}

void MfColorConverterMft::dmo_clear_type(bool input) {
    std::lock_guard<std::mutex> lock(m_mu);
    // "SetInputType CLEAR -> 00000000", "GetOutputCurrentType after input CLEAR -> 00000000".
    (input ? m_in : m_out).reset();
    if (input) m_held.reset();
}

u32 MfColorConverterMft::dmo_size_info(bool input, u32& size, u32& lookahead, u32& alignment) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!(input ? m_in : m_out)) return kDmoETypeNotSet;  // "GetInputSizeInfo before set -> 80040203"
    size = (input ? m_in_vt : m_out_vt).image_size;       // "size=38016 lookahead=0 align=1"
    lookahead = 0;
    alignment = 1;
    return kSOk;
}

bool MfColorConverterMft::dmo_configured() {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_in && m_out;
}

bool MfColorConverterMft::dmo_accepting() {
    std::lock_guard<std::mutex> lock(m_mu);
    return !m_held;  // "DMO GetInputStatus -> 00000000 flags=0x1"
}

u32 MfColorConverterMft::dmo_input(Marshaler&, std::vector<u8> bytes, u32 flags, i64 time, i64 length) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_in || !m_out) return kDmoETypeNotSet;
    if (m_held) return kDmoENotAccepting;  // "ProcessInput again before output -> 80040204"
    if (bytes.size() < m_in_vt.image_size) return kEInvalidArg;
    Held h{std::move(bytes), std::nullopt, std::nullopt, flags};
    if (flags & kDmoInputDataBufferTime) h.time = time;
    if (flags & kDmoInputDataBufferTimeLength) h.duration = length;
    m_held = std::move(h);
    return kSOk;
}

u32 MfColorConverterMft::dmo_output(Marshaler&, u32 room, Output& out) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_held) return kSFalse;  // Learn: S_FALSE, nothing produced
    if (room < m_out_vt.image_size) return kEInvalidArg;
    std::vector<u8> picture;
    const u32 hr = convert_locked(picture);
    if (hr != kSOk) return hr;
    // "DMO ProcessOutput after 0 -> 00000000 status=0x0 flags=0x7 len=101376 time=0 len100=213333".
    out.bytes = std::move(picture);
    out.status = kDmoOutputDataBufferSyncPoint;
    if (m_held->time) out.status |= kDmoOutputDataBufferTime, out.time = *m_held->time;
    if (m_held->duration) out.status |= kDmoOutputDataBufferTimeLength, out.length = *m_held->duration;
    m_held.reset();
    return kSOk;
}

bool MfColorConverterMft::dmo_output_due() {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_held.has_value();
}

void MfColorConverterMft::dmo_flush() {
    std::lock_guard<std::mutex> lock(m_mu);
    m_held.reset();
}

void MfColorConverterMft::dmo_discontinuity() {}  // nothing is held across pictures

}  // namespace vitreo::winapi::mft
