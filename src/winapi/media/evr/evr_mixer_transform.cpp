// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/evr/evr_mixer_transform.hpp"

#include "media/codec/pixel_convert.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_d3d9_samples.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_image_layout.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"
#include "vitreo/graphics_iids.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vitreo::winapi::inline evr {

namespace {

using mfsession::IID_IDirect3DDeviceManager9;
using mfsession::kMF_E_INVALIDSTREAMNUMBER;
using mfsession::kMF_E_NOT_INITIALIZED;
using mfsession::MR_BUFFER_SERVICE;

// IMFTransform slots (mftransform.h).
enum : u32 {
    kGetStreamLimits = 3, kGetStreamCount, kGetStreamIDs, kGetInputStreamInfo, kGetOutputStreamInfo,
    kGetAttributes, kGetInputStreamAttributes, kGetOutputStreamAttributes, kDeleteInputStream,
    kAddInputStreams, kGetInputAvailableType, kGetOutputAvailableType, kSetInputType, kSetOutputType,
    kGetInputCurrentType, kGetOutputCurrentType, kGetInputStatus, kGetOutputStatus, kSetOutputBounds,
    kProcessEvent, kProcessMessage, kProcessInput, kProcessOutput,
};

// A reference stream and up to 15 substreams (Learn "Enhanced Video
// Renderer"; recorded "GetStreamLimits -> 00000000 in 1..16 out 1..1").
constexpr u32 kMaxInputs = 16;
// IDirect3DSurface9 slots (d3d9.h): GetDesc 12, LockRect 13, UnlockRect 14.
constexpr u32 kSurfGetDesc = 12, kSurfLockRect = 13, kSurfUnlockRect = 14;
// D3DLOCK_READONLY (d3d9types.h).
constexpr u32 kD3DLOCK_READONLY = 0x10;
// D3DFMT_A2R10G10B10 (d3d9types.h): A in bits 30-31, R 20-29, G 10-19, B 0-9.
constexpr u32 kD3dfmtA2R10G10B10 = 35;
// MFVideoInterlace_Progressive (mfobjects.h).
constexpr u32 kInterlaceProgressive = 2;
// Unrecorded choice: whole samples, one per buffer, a fixed size (surfaces).
constexpr u32 kStreamFlags = kMftInputStreamWholeSamples | kMftInputStreamSingleSamplePerBuffer |
                             kMftInputStreamFixedSampleSize;

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

MfGuid video_subtype(u32 data1) {
    return mf_guid(data1, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71);
}

struct Scratch {
    MfRuntime& rt;
    GuestAddr at;
    Scratch(MfRuntime& r, u32 n) : rt(r), at(r.task_alloc(n)) {}
    ~Scratch() { rt.task_free(at); }
};

u32 vcall(MfRuntime& rt, Marshaler& m, GuestAddr obj, u32 slot, std::vector<u64> rest) {
    rest.insert(rest.begin(), obj);
    return rt.call(m, obj, slot, rest.data(), rest.size());
}

/// The shown part of a frame (Learn "Video Media Types: Picture Aspect
/// Ratio"): pan-and-scan when enabled, else the minimum display aperture,
/// else the geometric aperture, else the whole frame.
vitreo::media::PixelRect display_area(const mfconv::Items& items, const MftVideoType& vt) {
    const vitreo::media::PixelRect whole{0, 0, static_cast<i32>(vt.width), static_cast<i32>(vt.height)};
    auto usable = [&](const std::optional<vitreo::media::PixelRect>& r) {
        return r && r->left >= 0 && r->top >= 0 && r->width() > 0 && r->height() > 0 && r->right <= whole.right &&
               r->bottom <= whole.bottom;
    };
    const auto pse = mfconv::get_u32(items, mfguid::MF_MT_PAN_SCAN_ENABLED);
    if (pse && *pse != 0 && usable(vt.pan_scan)) return *vt.pan_scan;
    if (usable(vt.min_aperture)) return *vt.min_aperture;
    if (usable(vt.geo_aperture)) return *vt.geo_aperture;
    return whole;
}

/// Nearest-neighbour scale of @p in to @p w x @p h.
EvrMixPicture scale(const EvrMixPicture& in, i32 w, i32 h) {
    if (in.w == w && in.h == h) return in;
    EvrMixPicture out;
    out.w = w;
    out.h = h;
    out.px.assign(static_cast<usize>(w) * static_cast<usize>(h) * 4, 0);
    for (i32 y = 0; y < h; ++y) {
        const i32 sy = static_cast<i32>((static_cast<i64>(y) * in.h) / h);
        for (i32 x = 0; x < w; ++x) {
            const i32 sx = static_cast<i32>((static_cast<i64>(x) * in.w) / w);
            std::memcpy(out.px.data() + (static_cast<usize>(y) * static_cast<usize>(w) + static_cast<usize>(x)) * 4,
                        in.px.data() + (static_cast<usize>(sy) * static_cast<usize>(in.w) + static_cast<usize>(sx)) * 4, 4);
        }
    }
    return out;
}

}  // namespace

EvrMixerTransform::EvrMixerTransform(MfPlatManager& mgr, Hooks hooks)
    : m_mgr(mgr), m_rt(mgr.runtime()), m_hooks(std::move(hooks)) {
    m_streams[0] = Stream{};
}

std::vector<u32> EvrMixerTransform::stream_ids() const {
    std::lock_guard<std::mutex> lock(m_mu);
    std::vector<u32> ids;
    for (const auto& [id, s] : m_streams) ids.push_back(id);
    return ids;
}

GuestAddr EvrMixerTransform::device_manager() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_manager;
}

bool EvrMixerTransform::output_typed() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_out.has_value();
}

bool EvrMixerTransform::reference_typed() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_streams.at(0).type.has_value();
}

void EvrMixerTransform::reference_size(i32& w, i32& h, u32& par_n, u32& par_d) const {
    std::lock_guard<std::mutex> lock(m_mu);
    const Stream& s = m_streams.at(0);
    w = s.type ? s.area.width() : 0;
    h = s.type ? s.area.height() : 0;
    const auto par = s.vt.pixel_aspect.value_or(std::make_pair(1u, 1u));
    par_n = par.first ? par.first : 1;
    par_d = par.second ? par.second : 1;
}

void EvrMixerTransform::flush_locked(std::vector<GuestAddr>& drop) {
    for (auto& [id, s] : m_streams) {
        if (s.pending) drop.push_back(s.pending);
        s.pending = 0;
    }
}

void EvrMixerTransform::release_all(Marshaler& m) {
    std::vector<GuestAddr> drop;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        flush_locked(drop);
        if (m_manager) drop.push_back(m_manager);
        m_manager = 0;
        for (auto& [id, s] : m_streams) {
            if (s.attrs_cell) drop.push_back(s.attrs_cell);
            s.attrs_cell = 0;
        }
    }
    for (GuestAddr p : drop) (void)m_rt.release(m, p);
}

u64 EvrMixerTransform::call(u32 slot, Marshaler& m) {
    const u32 id = m.arg32(1);
    switch (slot) {
        case kGetStreamLimits:
        case kGetStreamCount:
        case kGetStreamIDs:
        case kDeleteInputStream:
        case kAddInputStreams:
            return stream_shape(slot, m);
        case kGetInputStreamInfo: {
            {
                std::lock_guard<std::mutex> lock(m_mu);
                if (!m_streams.count(id)) return kMF_E_INVALIDSTREAMNUMBER;
            }
            const GuestAddr out = m.arg_ptr(2);
            if (out == 0) return kEPointer;
            // MFT_INPUT_STREAM_INFO (mftransform.h): hnsMaxLatency 0,
            // dwFlags 8, cbSize 12, cbMaxLookahead 16, cbAlignment 20. Untyped
            // too (recorded "initialize call: GetInputStreamInfo(0) 00000000").
            (void)m.write_u64(out, 0);
            (void)m.write_u32(out + 8, kStreamFlags);
            (void)m.write_u32(out + 12, 0);
            (void)m.write_u32(out + 16, 0);
            (void)m.write_u32(out + 20, 0);
            return kSOk;
        }
        case kGetOutputStreamInfo: {
            if (id != 0) return kMF_E_INVALIDSTREAMNUMBER;
            const GuestAddr out = m.arg_ptr(2);
            if (out == 0) return kEPointer;
            // MFT_OUTPUT_STREAM_INFO: dwFlags, cbSize, cbAlignment; the
            // caller (the presenter) provides the surface samples (Learn "How
            // to Write an EVR Presenter": the presenter allocates them).
            (void)m.write_u32(out, kStreamFlags);
            (void)m.write_u32(out + 4, 0);
            (void)m.write_u32(out + 8, 0);
            return kSOk;
        }
        case kGetAttributes:
            if (m.arg_ptr(1) == 0) return kEPointer;
            return m_hooks.attributes ? m_hooks.attributes(m, m.arg_ptr(1)) : kENotImpl;
        case kGetInputStreamAttributes: {
            const GuestAddr out = m.arg_ptr(2);
            if (out == 0) return kEPointer;
            GuestAddr cell = 0;
            {
                std::lock_guard<std::mutex> lock(m_mu);
                auto it = m_streams.find(id);
                if (it == m_streams.end()) return kMF_E_INVALIDSTREAMNUMBER;
                if (it->second.attrs_cell == 0) {
                    // The stream's own store, the same one every call
                    // (recorded "set type call: GetInputStreamAttributes(0) 00000000").
                    auto obj = std::make_shared<MfAttributeObject>(m_rt);
                    it->second.attrs_cell = m_rt.table.create(m, obj, MfIface::Attributes);
                    if (it->second.attrs_cell == 0) return kEOutOfMemory;
                }
                cell = it->second.attrs_cell;
                (void)m_rt.table.add_ref(cell);
            }
            if (m.write_ptr(out, cell).is_err()) {
                (void)m_rt.release(m, cell);
                return kEPointer;
            }
            return kSOk;
        }
        case kGetOutputStreamAttributes:
            // Optional (Learn IMFTransform::GetOutputStreamAttributes); no row.
            if (id != 0) return kMF_E_INVALIDSTREAMNUMBER;
            return kENotImpl;
        case kGetInputAvailableType: {
            // Recorded "GetInputAvailableType(0,0) no device -> 80004001": the
            // mixer takes what the decoder offers, it lists nothing.
            std::lock_guard<std::mutex> lock(m_mu);
            if (!m_streams.count(id)) return kMF_E_INVALIDSTREAMNUMBER;
            return kENotImpl;
        }
        case kGetOutputAvailableType: {
            if (id != 0) return kMF_E_INVALIDSTREAMNUMBER;
            if (m.arg_ptr(3) == 0) return kEPointer;
            std::vector<mfconv::Items> list;
            {
                std::lock_guard<std::mutex> lock(m_mu);
                if (const u32 hr = output_types_locked(list); failed(hr)) return hr;
            }
            const u32 index = m.arg32(2);
            if (index >= list.size()) return kMfENoMoreTypes;  // "[4]c00d36b9"
            return publish_type(m, list[index], m.arg_ptr(3));
        }
        case kSetInputType: return set_input_type(m, id, m.arg_ptr(2), m.arg32(3));
        case kSetOutputType:
            if (id != 0) return kMF_E_INVALIDSTREAMNUMBER;
            return set_output_type(m, m.arg_ptr(2), m.arg32(3));
        case kGetInputCurrentType:
        case kGetOutputCurrentType: {
            const GuestAddr out = m.arg_ptr(2);
            mfconv::Items t;
            {
                std::lock_guard<std::mutex> lock(m_mu);
                if (slot == kGetInputCurrentType) {
                    auto it = m_streams.find(id);
                    if (it == m_streams.end()) return kMF_E_INVALIDSTREAMNUMBER;
                    if (out == 0) return kEPointer;
                    if (!it->second.type) return kMfETransformTypeNotSet;
                    t = *it->second.type;
                } else {
                    if (id != 0) return kMF_E_INVALIDSTREAMNUMBER;
                    if (out == 0) return kEPointer;
                    if (!m_out) return kMfETransformTypeNotSet;
                    t = *m_out;
                }
            }
            return publish_type(m, t, out);
        }
        case kGetInputStatus: {
            const GuestAddr out = m.arg_ptr(2);
            std::lock_guard<std::mutex> lock(m_mu);
            auto it = m_streams.find(id);
            if (it == m_streams.end()) return kMF_E_INVALIDSTREAMNUMBER;
            if (out == 0) return kEPointer;
            // The reference stream holds one sample until ProcessOutput.
            (void)m.write_u32(out, it->second.pending ? 0 : kMftInputStatusAcceptData);
            return kSOk;
        }
        case kGetOutputStatus: {
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return kEPointer;
            std::lock_guard<std::mutex> lock(m_mu);
            (void)m.write_u32(out, (m_out && m_streams.at(0).pending) ? kMftOutputStatusSampleReady : 0);
            return kSOk;
        }
        case kSetOutputBounds:  // optional (Learn); the mixer has no bounds
        case kProcessEvent:     // no in-band events (Learn: E_NOTIMPL allowed)
            return kENotImpl;
        case kProcessMessage:
            return process_message(m, m.arg32(1), m.cpu_is_64bit() ? m.arg(2) : (m.arg(2) & 0xFFFFFFFFu));
        case kProcessInput: return process_input(m, id, m.arg_ptr(2), m.arg32(3));
        case kProcessOutput: return process_output(m, m.arg32(1), m.arg32(2), m.arg_ptr(3), m.arg_ptr(4));
        default: return kENotImpl;
    }
}

u64 EvrMixerTransform::stream_shape(u32 slot, Marshaler& m) {
    switch (slot) {
        case kGetStreamLimits:
            for (usize i = 1; i <= 4; ++i)
                if (m.arg_ptr(i) == 0) return kEPointer;
            (void)m.write_u32(m.arg_ptr(1), 1);
            (void)m.write_u32(m.arg_ptr(2), kMaxInputs);
            (void)m.write_u32(m.arg_ptr(3), 1);
            (void)m.write_u32(m.arg_ptr(4), 1);
            return kSOk;
        case kGetStreamCount: {
            if (m.arg_ptr(1) == 0 || m.arg_ptr(2) == 0) return kEPointer;
            std::lock_guard<std::mutex> lock(m_mu);
            (void)m.write_u32(m.arg_ptr(1), static_cast<u32>(m_streams.size()));
            (void)m.write_u32(m.arg_ptr(2), 1);
            return kSOk;
        }
        case kGetStreamIDs: {
            // GetStreamIDs(dwInputIDArraySize, pdwInputIDs, dwOutputIDArraySize, pdwOutputIDs).
            std::lock_guard<std::mutex> lock(m_mu);
            if (m.arg32(1) < m_streams.size() || m.arg32(3) < 1) return kMfEBufferTooSmall;
            if (m.arg_ptr(2) == 0 || m.arg_ptr(4) == 0) return kEPointer;
            u32 i = 0;
            for (const auto& [id, s] : m_streams) (void)m.write_u32(m.arg_ptr(2) + 4 * i++, id);
            (void)m.write_u32(m.arg_ptr(4), 0);
            return kSOk;
        }
        case kAddInputStreams: {
            // AddInputStreams(cStreams, adwStreamIDs).
            const u32 n = m.arg32(1);
            const GuestAddr ids = m.arg_ptr(2);
            if (ids == 0) return kEPointer;
            std::vector<u32> add;
            for (u32 i = 0; i < n; ++i) add.push_back(m.read_u32(ids + 4 * i).value_or(0));
            {
                std::lock_guard<std::mutex> lock(m_mu);
                if (m_streams.size() + n > kMaxInputs) return kEInvalidArg;
                for (usize i = 0; i < add.size(); ++i) {
                    if (m_streams.count(add[i]) || std::count(add.begin(), add.end(), add[i]) != 1) return kEInvalidArg;
                }
                for (u32 a : add) m_streams[a] = Stream{};
            }
            if (m_hooks.stream)
                for (u32 a : add) m_hooks.stream(a, true);
            return kSOk;
        }
        case kDeleteInputStream: {
            const u32 id = m.arg32(1);
            GuestAddr drop = 0, attrs = 0;
            {
                std::lock_guard<std::mutex> lock(m_mu);
                // Recorded "DeleteInputStream(0) -> c00d36b3": the reference
                // stream stays.
                auto it = m_streams.find(id);
                if (id == 0 || it == m_streams.end()) return kMF_E_INVALIDSTREAMNUMBER;
                drop = it->second.pending;
                attrs = it->second.attrs_cell;
                m_streams.erase(it);
            }
            (void)m_rt.release(m, drop);
            (void)m_rt.release(m, attrs);
            if (m_hooks.stream) m_hooks.stream(id, false);
            return kSOk;
        }
        default: return kENotImpl;
    }
}

u32 EvrMixerTransform::publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out) {
    auto obj = std::make_shared<MfMediaTypeObject>(m_rt);
    for (const auto& it : items) obj->attrs.set(m, it);
    return m_mgr.publish(m, obj, MfIface::MediaType, out);
}

u32 EvrMixerTransform::set_input_type(Marshaler& m, u32 id, GuestAddr type, u32 flags) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_streams.count(id)) return kMF_E_INVALIDSTREAMNUMBER;
        // Recorded "SetInputType(NV12[, TEST_ONLY]) no device -> c00d36b6".
        if (m_manager == 0) return kMF_E_NOT_INITIALIZED;
    }
    if ((flags & ~kMftSetTypeTestOnly) != 0) return kEInvalidArg;
    const bool test = (flags & kMftSetTypeTestOnly) != 0;
    if (type == 0) {
        // Learn IMFTransform::SetInputType: NULL clears the type.
        if (test) return kSOk;
        GuestAddr drop = 0;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            Stream& s = m_streams.at(id);
            s.type.reset();
            drop = s.pending;
            s.pending = 0;
            s.last = EvrMixPicture{};
            if (id == 0) m_out.reset();
        }
        (void)m_rt.release(m, drop);
        return kSOk;
    }
    u32 hr = kSOk;
    auto items = m_mgr.types().read_type(m, type, hr);
    if (!items) return failed(hr) ? hr : kMfEInvalidMediaType;
    const auto major = mfconv::get_guid(*items, mfguid::MF_MT_MAJOR_TYPE);
    if (!major || *major != mfguid::MFMediaType_Video) return kMfEInvalidMediaType;
    // "type steps": the base NV12 type c00d36b4, + MF_MT_ALL_SAMPLES_INDEPENDENT S_OK.
    const auto ind = mfconv::get_u32(*items, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT);
    if (!ind || *ind == 0) return kMfEInvalidMediaType;
    MftVideoType vt;
    if (failed(mft_parse_video_type(*items, vt))) return kMfEInvalidMediaType;
    const auto& info = vitreo::media::pixel_format_info(vt.format);
    if (vt.width % info.chroma_div_x != 0 || vt.height % info.chroma_div_y != 0) return kMfEInvalidMediaType;
    std::lock_guard<std::mutex> lock(m_mu);
    // Substreams mix onto the reference picture: it needs its type first
    // (Learn "Enhanced Video Renderer").
    if (id != 0 && !m_streams.at(0).type) return kMfEInvalidMediaType;
    if (test) return kSOk;
    Stream& s = m_streams.at(id);
    s.area = display_area(*items, vt);
    s.vt = vt;
    s.type = std::move(items);
    s.last = EvrMixPicture{};
    // A new reference type invalidates the output type (Learn "EVR Media
    // Type Negotiation": the presenter negotiates again on
    // MFVP_MESSAGE_INVALIDATEMEDIATYPE).
    if (id == 0) m_out.reset();
    return kSOk;
}

u32 EvrMixerTransform::output_types_locked(std::vector<mfconv::Items>& out) const {
    const Stream& ref = m_streams.at(0);
    if (!ref.type) return kMfETransformTypeNotSet;  // "GetOutputAvailableType(0,0) no device -> c00d6d60"
    // Recorded "mixer output types MFVideoFormat_RGB32(176x144),
    // MFVideoFormat_NV12,MFVideoFormat_YUY2,base-tag-35,[4]c00d36b9".
    const u32 subs[4] = {kD3dfmtX8R8G8B8, kFourccNV12, kFourccYUY2, kD3dfmtA2R10G10B10};
    const auto par = ref.vt.pixel_aspect.value_or(std::make_pair(1u, 1u));
    for (u32 d1 : subs) {
        mfconv::Items t;
        mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, video_subtype(d1));
        mfconv::put_pair(t, mfguid::MF_MT_FRAME_SIZE, static_cast<u32>(ref.area.width()), static_cast<u32>(ref.area.height()));
        mfconv::put_pair(t, mfguid::MF_MT_PIXEL_ASPECT_RATIO, par.first ? par.first : 1, par.second ? par.second : 1);
        mfconv::put_u32(t, mfguid::MF_MT_INTERLACE_MODE, kInterlaceProgressive);
        mfconv::put_u32(t, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        mfconv::put_u32(t, mfguid::MF_MT_FIXED_SIZE_SAMPLES, 1);
        out.push_back(std::move(t));
    }
    return kSOk;
}

u32 EvrMixerTransform::set_output_type(Marshaler& m, GuestAddr type, u32 flags) {
    if ((flags & ~kMftSetTypeTestOnly) != 0) return kEInvalidArg;
    const bool test = (flags & kMftSetTypeTestOnly) != 0;
    if (type == 0) {
        if (!test) {
            std::lock_guard<std::mutex> lock(m_mu);
            m_out.reset();
        }
        return kSOk;
    }
    u32 hr = kSOk;
    auto items = m_mgr.types().read_type(m, type, hr);
    if (!items) return failed(hr) ? hr : kMfEInvalidMediaType;
    const auto major = mfconv::get_guid(*items, mfguid::MF_MT_MAJOR_TYPE);
    const auto sub = mfconv::get_guid(*items, mfguid::MF_MT_SUBTYPE);
    const auto size = mfconv::get_u64(*items, mfguid::MF_MT_FRAME_SIZE);
    std::lock_guard<std::mutex> lock(m_mu);
    std::vector<mfconv::Items> list;
    if (const u32 h = output_types_locked(list); failed(h)) return h;
    if (!major || *major != mfguid::MFMediaType_Video || !sub || !size) return kMfEInvalidMediaType;
    bool listed = false;
    for (const auto& t : list) listed = listed || mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE) == sub;
    if (!listed) return kMfEInvalidMediaType;
    MftVideoType vt;
    if (sub->data1 == kD3dfmtA2R10G10B10) {
        vt.subtype = *sub;
        vt.width = static_cast<u32>(*size >> 32);
        vt.height = static_cast<u32>(*size);
        if (vt.width == 0 || vt.height == 0) return kMfEInvalidMediaType;
    } else if (failed(mft_parse_video_type(*items, vt))) {
        return kMfEInvalidMediaType;
    }
    if (test) return kSOk;
    m_out = std::move(items);
    m_out_vt = vt;
    m_out_d3dfmt = sub->data1;
    return kSOk;
}

u32 EvrMixerTransform::process_message(Marshaler& m, u32 msg, u64 param) {
    switch (msg) {
        case kMftMessageCommandFlush: {
            std::vector<GuestAddr> drop;
            {
                std::lock_guard<std::mutex> lock(m_mu);
                flush_locked(drop);
            }
            for (GuestAddr p : drop) (void)m_rt.release(m, p);
            return kSOk;
        }
        case kMftMessageSetD3DManager: {
            // ulParam: the IDirect3DDeviceManager9's IUnknown, or 0 to drop it
            // (recorded "ProcessMessage(SET_D3D_MANAGER, 0) -> 00000000").
            GuestAddr mgr9 = 0;
            if (param != 0) {
                Scratch s(m_rt, 24);
                if (!s.at || !MfAttributeStore::write_guid(m, s.at, IID_IDirect3DDeviceManager9)) return kEOutOfMemory;
                (void)m.write_ptr(s.at + 16, 0);
                if (const u32 hr = m_rt.query(m, static_cast<GuestAddr>(param), s.at, s.at + 16); failed(hr)) return hr;
                mgr9 = static_cast<GuestAddr>(m.read_ptr(s.at + 16).value_or(0));
                if (mgr9 == 0) return kENoInterface;
            }
            GuestAddr old = 0;
            {
                std::lock_guard<std::mutex> lock(m_mu);
                old = m_manager;
                m_manager = mgr9;
            }
            (void)m_rt.release(m, old);
            return kSOk;
        }
        case kMftMessageNotifyBeginStreaming: {
            // Recorded "ProcessMessage(BEGIN_STREAMING) -> c00d6d60" untyped.
            std::lock_guard<std::mutex> lock(m_mu);
            if (!m_streams.at(0).type) return kMfETransformTypeNotSet;
            m_streaming = true;
            return kSOk;
        }
        case kMftMessageNotifyEndStreaming: {
            std::lock_guard<std::mutex> lock(m_mu);
            m_streaming = false;
            return kSOk;
        }
        case kMftMessageCommandDrain:          // nothing is held besides the pending sample
        case kMftMessageNotifyEndOfStream:     // recorded "end of segment call: ... 00000000"
        case kMftMessageNotifyStartOfStream:   // recorded "1D sample call: ... 00000000"
        case kMftMessageNotifyReleaseResources:
        case kMftMessageNotifyReacquireResources:
        case kMftMessageNotifyEvent:
        case kMftMessageCommandTick:
            return kSOk;
        default:
            // MFT_MESSAGE_DROP_SAMPLES ("not used", Learn), markers and the
            // output stream state commands belong to asynchronous / multi-output MFTs.
            return kENotImpl;
    }
}

u32 EvrMixerTransform::sample_surface(Marshaler& m, GuestAddr sample, GuestAddr& surface) {
    surface = 0;
    MftOutputTarget t;
    if (const u32 hr = MftOutputTarget::open(m_rt, m, sample, t); failed(hr)) return hr;
    struct Closer {
        MftOutputTarget& t;
        Marshaler& m;
        ~Closer() { t.close(m); }
    } closer{t, m};
    if (!t.has_buffer()) return kEInvalidArg;
    const GuestAddr buffer = t.buffer();
    if (auto host = m_rt.table.find_as<MfD3D9SurfaceBuffer>(buffer)) {
        surface = host->surface();
        if (surface == 0) return kENoInterface;
        Scratch s(m_rt, 24);
        if (!s.at || !MfAttributeStore::write_guid(m, s.at, kIID_IDirect3DSurface9)) return kEOutOfMemory;
        (void)m.write_ptr(s.at + 16, 0);
        const u32 hr = m_rt.query(m, surface, s.at, s.at + 16);
        surface = static_cast<GuestAddr>(m.read_ptr(s.at + 16).value_or(0));
        return failed(hr) ? hr : (surface ? kSOk : kENoInterface);
    }
    // A system-memory 2D buffer: recorded "ProcessSample t=0 (2D buffer) ->
    // 80004001" (a 1D one: "-> 80004002", no IMFGetService on it).
    if (t.is_2d()) return kENotImpl;
    Scratch s(m_rt, 48);
    if (!s.at) return kEOutOfMemory;
    (void)MfAttributeStore::write_guid(m, s.at, MfObjectTable::iid(MfIface::GetService));
    (void)m.write_ptr(s.at + 40, 0);
    if (const u32 hr = m_rt.query(m, buffer, s.at, s.at + 40); failed(hr)) return hr;
    const GuestAddr gs = static_cast<GuestAddr>(m.read_ptr(s.at + 40).value_or(0));
    if (gs == 0) return kENoInterface;
    // MFGetService(buffer, MR_BUFFER_SERVICE, IID_IDirect3DSurface9) (Learn
    // "Supporting Direct3D 9 in a decoder": how the mixer reaches the surface).
    (void)MfAttributeStore::write_guid(m, s.at, MR_BUFFER_SERVICE);
    (void)MfAttributeStore::write_guid(m, s.at + 16, kIID_IDirect3DSurface9);
    (void)m.write_ptr(s.at + 32, 0);
    const u32 hr = vcall(m_rt, m, gs, 3, {s.at, s.at + 16, s.at + 32});
    (void)m_rt.release(m, gs);
    if (failed(hr)) return hr;
    surface = static_cast<GuestAddr>(m.read_ptr(s.at + 32).value_or(0));
    return surface ? kSOk : kENoInterface;
}

namespace {

/// GetDesc then LockRect of @p surface; the locked pitch / bits.
u32 lock_surface(MfRuntime& rt, Marshaler& m, GuestAddr surface, u32 flags, u32& w, u32& h, i32& pitch,
                 GuestAddr& bits) {
    Scratch s(rt, 64);
    if (!s.at) return kEOutOfMemory;
    // D3DSURFACE_DESC: Format 0, Type 4, Usage 8, Pool 12, MultiSampleType 16,
    // MultiSampleQuality 20, Width 24, Height 28.
    if (const u32 hr = vcall(rt, m, surface, kSurfGetDesc, {s.at}); failed(hr)) return hr;
    w = m.read_u32(s.at + 24).value_or(0);
    h = m.read_u32(s.at + 28).value_or(0);
    // D3DLOCKED_RECT: INT Pitch; void* pBits (pointer aligned).
    const GuestAddr lr = s.at + 32;
    (void)m.write_u32(lr, 0);
    (void)m.write_ptr(lr + (m.cpu_is_64bit() ? 8 : 4), 0);
    if (const u32 hr = vcall(rt, m, surface, kSurfLockRect, {lr, 0, flags}); failed(hr)) return hr;
    pitch = static_cast<i32>(m.read_u32(lr).value_or(0));
    bits = static_cast<GuestAddr>(m.read_ptr(lr + (m.cpu_is_64bit() ? 8 : 4)).value_or(0));
    if (bits == 0 || pitch <= 0) {
        (void)vcall(rt, m, surface, kSurfUnlockRect, {});
        return kEPointer;
    }
    return kSOk;
}

}  // namespace

u32 EvrMixerTransform::read_surface(Marshaler& m, GuestAddr surface, const MftVideoType& vt,
                                    const vitreo::media::PixelRect& area, EvrMixPicture& out) {
    u32 sw = 0, sh = 0;
    i32 pitch = 0;
    GuestAddr bits = 0;
    if (const u32 hr = lock_surface(m_rt, m, surface, kD3DLOCK_READONLY, sw, sh, pitch, bits); failed(hr)) return hr;
    u32 result = kSOk;
    std::vector<u8> bytes;
    vitreo::media::PixelImage src, dst;
    u64 total = 0;
    if (sw < vt.width || sh < vt.height ||
        !vitreo::media::pixel_layout(vt.format, vt.width, vt.height, pitch, nullptr, src, &total)) {
        result = kEInvalidArg;
    } else {
        bytes.resize(total);
        if (m.memory().read_bytes(bits, bytes.data(), total).is_err() ||
            !vitreo::media::pixel_layout(vt.format, vt.width, vt.height, pitch, bytes.data(), src, &total))
            result = kEPointer;
    }
    (void)vcall(m_rt, m, surface, kSurfUnlockRect, {});
    if (failed(result)) return result;
    out.w = area.width();
    out.h = area.height();
    out.px.assign(static_cast<usize>(out.w) * static_cast<usize>(out.h) * 4, 0);
    if (!vitreo::media::pixel_layout(vitreo::media::PixelFormat::ARGB32, static_cast<u32>(out.w), static_cast<u32>(out.h),
                             static_cast<i64>(out.w) * 4, out.px.data(), dst, &total))
        return kEInvalidArg;
    vitreo::media::ConvertParams p;
    p.src_rect = area;
    p.in = vt.color;
    p.interlaced = vt.interlaced;
    p.palette_in = vt.has_palette ? &vt.palette : nullptr;
    if (!vitreo::media::convert_image(src, dst, p)) return kMfEInvalidMediaType;
    if (!vitreo::media::pixel_format_info(vt.format).alpha)
        for (usize i = 3; i < out.px.size(); i += 4) out.px[i] = 0xff;
    return kSOk;
}

u32 EvrMixerTransform::write_surface(Marshaler& m, GuestAddr surface, const EvrMixPicture& pic) {
    MftVideoType vt;
    u32 fmt = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        vt = m_out_vt;
        fmt = m_out_d3dfmt;
    }
    u32 sw = 0, sh = 0;
    i32 pitch = 0;
    GuestAddr bits = 0;
    if (const u32 hr = lock_surface(m_rt, m, surface, 0, sw, sh, pitch, bits); failed(hr)) return hr;
    u32 result = kSOk;
    const EvrMixPicture img = scale(pic, static_cast<i32>(vt.width), static_cast<i32>(vt.height));
    std::vector<u8> bytes;
    if (sw < vt.width || sh < vt.height) {
        result = kEInvalidArg;
    } else if (fmt == kD3dfmtA2R10G10B10) {
        if (static_cast<u64>(pitch) < static_cast<u64>(vt.width) * 4) {
            result = kEInvalidArg;
        } else {
            bytes.assign(static_cast<usize>(pitch) * vt.height, 0);
            for (u32 y = 0; y < vt.height; ++y)
                for (u32 x = 0; x < vt.width; ++x) {
                    const u8* s = img.px.data() + (static_cast<usize>(y) * vt.width + x) * 4;
                    auto ten = [](u8 v) { return (static_cast<u32>(v) << 2) | (v >> 6); };
                    const u32 v = (static_cast<u32>(s[3] >> 6) << 30) | (ten(s[2]) << 20) | (ten(s[1]) << 10) | ten(s[0]);
                    std::memcpy(bytes.data() + static_cast<usize>(y) * static_cast<usize>(pitch) + x * 4, &v, 4);
                }
        }
    } else {
        vitreo::media::PixelImage src, dst;
        u64 total = 0;
        if (!vitreo::media::pixel_layout(vt.format, vt.width, vt.height, pitch, nullptr, dst, &total)) {
            result = kEInvalidArg;
        } else {
            bytes.assign(total, 0);
            std::vector<u8> in = img.px;
            u64 in_total = 0;
            if (!vitreo::media::pixel_layout(vt.format, vt.width, vt.height, pitch, bytes.data(), dst, &total) ||
                !vitreo::media::pixel_layout(vitreo::media::PixelFormat::ARGB32, vt.width, vt.height, static_cast<i64>(vt.width) * 4,
                                     in.data(), src, &in_total)) {
                result = kEInvalidArg;
            } else {
                vitreo::media::ConvertParams p;
                p.out = vt.color;
                if (!vitreo::media::convert_image(src, dst, p)) result = kMfEInvalidMediaType;
            }
        }
    }
    if (!failed(result) && m.memory().write_bytes(bits, bytes.data(), bytes.size()).is_err()) result = kEPointer;
    (void)vcall(m_rt, m, surface, kSurfUnlockRect, {});
    return result;
}

u32 EvrMixerTransform::process_input(Marshaler& m, u32 id, GuestAddr sample, u32 flags) {
    MftVideoType vt;
    vitreo::media::PixelRect area;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_streams.find(id);
        if (it == m_streams.end()) return kMF_E_INVALIDSTREAMNUMBER;
        if (sample == 0) return kEPointer;
        if (flags != 0) return kEInvalidArg;  // Learn: dwFlags must be zero
        if (!it->second.type) return kMfETransformTypeNotSet;
        if (it->second.pending) return kMfENotAccepting;
        vt = it->second.vt;
        area = it->second.area;
    }
    GuestAddr surface = 0;
    if (const u32 hr = sample_surface(m, sample, surface); failed(hr)) return hr;
    if (id != 0) {
        // A substream's latest picture is read now and mixed into every
        // reference frame after it.
        EvrMixPicture pic;
        const u32 hr = read_surface(m, surface, vt, area, pic);
        (void)m_rt.release(m, surface);
        if (failed(hr)) return hr;
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_streams.find(id);
        if (it != m_streams.end()) it->second.last = std::move(pic);
        return kSOk;
    }
    (void)m_rt.release(m, surface);
    MftInputSample in;
    if (const u32 hr = mft_read_input_sample(m_rt, m, sample, in, false); failed(hr)) return hr;
    const MftSampleFields fields = mft_sample_fields(m_rt, m, sample, vt.interlaced, vt.interlace_mode);
    m_rt.add_ref(m, sample);
    std::lock_guard<std::mutex> lock(m_mu);
    Stream& s = m_streams.at(0);
    s.pending = sample;
    s.fields = fields;
    s.time = in.time;
    s.duration = in.duration;
    return kSOk;
}

EvrMixPicture EvrMixerTransform::zoomed(EvrMixPicture pic) const {
    float r[4] = {0, 0, 1, 1};
    if (!m_hooks.zoom || !m_hooks.zoom(r) || !pic.valid()) return pic;
    const bool inside = r[0] >= 0 && r[1] >= 0 && r[2] <= 1 && r[3] <= 1 && r[0] < r[2] && r[1] < r[3];
    if (!inside || (r[0] == 0 && r[1] == 0 && r[2] == 1 && r[3] == 1)) return pic;
    const i32 l = static_cast<i32>(std::lround(r[0] * static_cast<float>(pic.w)));
    const i32 t = static_cast<i32>(std::lround(r[1] * static_cast<float>(pic.h)));
    const i32 rr = std::max(l + 1, static_cast<i32>(std::lround(r[2] * static_cast<float>(pic.w))));
    const i32 b = std::max(t + 1, static_cast<i32>(std::lround(r[3] * static_cast<float>(pic.h))));
    if (rr > pic.w || b > pic.h) return pic;
    EvrMixPicture out;
    out.w = rr - l;
    out.h = b - t;
    out.px.resize(static_cast<usize>(out.w) * static_cast<usize>(out.h) * 4);
    for (i32 y = 0; y < out.h; ++y)
        std::memcpy(out.px.data() + static_cast<usize>(y) * static_cast<usize>(out.w) * 4,
                    pic.px.data() + (static_cast<usize>(t + y) * static_cast<usize>(pic.w) + static_cast<usize>(l)) * 4,
                    static_cast<usize>(out.w) * 4);
    return out;
}

u32 EvrMixerTransform::process_output(Marshaler& m, u32 flags, u32 count, GuestAddr buffers, GuestAddr status) {
    (void)flags;
    if (count != 1) return kEInvalidArg;
    if (buffers == 0 || status == 0) return kEPointer;
    const bool is64 = m.cpu_is_64bit();
    const u32 stream = m.read_u32(buffers).value_or(0xFFFFFFFFu);
    const GuestAddr out_sample = static_cast<GuestAddr>(m.read_ptr(buffers + (is64 ? 8 : 4)).value_or(0));
    (void)m.write_u32(status, 0);
    if (stream != 0) return kMF_E_INVALIDSTREAMNUMBER;
    GuestAddr in_sample = 0;
    MftVideoType vt;
    vitreo::media::PixelRect area;
    std::optional<i64> time, duration;
    MftSampleFields fields;
    std::map<u32, EvrMixPicture> subs;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_out) return kMfETransformTypeNotSet;
        Stream& ref = m_streams.at(0);
        // Recorded "samples call: ProcessOutput(1) c00d6d72" after each frame.
        if (!ref.pending) return kMfETransformNeedMoreInput;
        if (out_sample == 0) return kEInvalidArg;  // the caller provides the surface sample
        in_sample = ref.pending;
        ref.pending = 0;
        vt = ref.vt;
        area = ref.area;
        time = ref.time;
        duration = ref.duration;
        fields = ref.fields;
        for (const auto& [id, s] : m_streams)
            if (id != 0 && s.last.valid()) subs[id] = s.last;
    }
    EvrMixPicture pic;
    GuestAddr surface = 0;
    u32 hr = sample_surface(m, in_sample, surface);
    if (!failed(hr)) {
        hr = read_surface(m, surface, vt, area, pic);
        (void)m_rt.release(m, surface);
    }
    (void)m_rt.release(m, in_sample);
    if (failed(hr)) return hr;
    pic.interlaced = fields.interlaced;
    pic.bottom_first = fields.bottom_first;
    if (m_hooks.compose) m_hooks.compose(pic, subs);
    pic = zoomed(std::move(pic));
    GuestAddr target = 0;
    if (hr = sample_surface(m, out_sample, target); failed(hr)) return hr;
    hr = write_surface(m, target, pic);
    (void)m_rt.release(m, target);
    if (failed(hr)) return hr;
    MftOutputTarget t;
    if (hr = MftOutputTarget::open(m_rt, m, out_sample, t); failed(hr)) return hr;
    hr = t.set_time(m, time, duration);
    t.close(m);
    if (failed(hr)) return hr;
    // dwStatus 0, pEvents untouched (no events).
    (void)m.write_u32(buffers + (is64 ? 16 : 8), 0);
    return kSOk;
}

}  // namespace vitreo::winapi::evr
