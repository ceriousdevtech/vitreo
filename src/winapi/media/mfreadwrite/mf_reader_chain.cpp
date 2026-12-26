// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_reader_chain.cpp
/// @brief the Source Reader's transform chains: choosing a decoder and the
/// converters for SetCurrentMediaType, AddTransformForStream, and moving
/// samples through the chain (ProcessInput / ProcessOutput, stream changes,
/// drain, flush).
///
/// Contract sources: Learn "Source Reader" (decoders found with MFTEnumEx;
/// the video processor with MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING /
/// ENABLE_ADVANCED_VIDEO_PROCESSING; MF_READWRITE_DISABLE_CONVERTERS),
/// IMFSourceReader::SetCurrentMediaType (MF_E_INVALIDMEDIATYPE,
/// MF_E_INVALIDREQUEST, MF_E_TOPO_CODEC_NOT_FOUND), IMFSourceReaderEx
/// (AddTransformForStream, RemoveAllTransformsForStream: "with the
/// exception of the decoder"), MFCompareFullToPartialMediaType, "Basic MFT
/// Processing Model" (ProcessOutput, MFT_OUTPUT_STREAM_PROVIDES_SAMPLES,
/// MF_E_TRANSFORM_NEED_MORE_INPUT, MF_E_TRANSFORM_STREAM_CHANGE, "Handling
/// Stream Changes", draining, flushing), mftransform.h
/// (MFT_OUTPUT_DATA_BUFFER, MFT_OUTPUT_STREAM_INFO); the recorded rows
/// "== Reader types", "== Reader converters" and "== Reader more" each
/// rule cites.

#include "winapi/media/mfreadwrite/mf_source_reader.hpp"

#include "winapi/media/mfplat/mf_activate.hpp"
#include "winapi/media/mfplat/mf_dxgi_buffer.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_image_layout.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_transform_enum.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"
#include "winapi/media/mft/mft_type_negotiation.hpp"

#include <algorithm>

namespace vitreo::winapi::inline mfreadwrite {

namespace {

using Item = MfAttributeStore::Item;
using Items = std::vector<Item>;
namespace g = mfguid;

constexpr u32 S_OK_ = 0;
constexpr u32 E_INVALIDARG_ = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_ = 0x8007000Eu;
constexpr u32 E_NOINTERFACE_ = 0x80004002u;
constexpr u32 kInvalidMediaType = mfsrc::kMfEInvalidMediaType;
constexpr u32 kCodecNotFound = mfsrc::kMfETopoCodecNotFound;
constexpr u32 kInvalidRequest = mfsrc::kMfEInvalidRequest;
constexpr u32 kUnexpected = 0xC00D36BBu;  // MF_E_UNEXPECTED (mferror.h)
constexpr u32 kNeedMoreInput = mfsrc::kMfETransformNeedMoreInput;
constexpr u32 kStreamChange = mfsrc::kMfETransformStreamChange;

// IMFTransform slots (mftransform.h).
constexpr u32 kGetOutputStreamInfo = 7, kSetInputType = 15, kSetOutputType = 16, kProcessMessage = 23;

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

class Scratch {
public:
    Scratch(MfRuntime& rt, u32 bytes) : m_rt(rt), m_at(rt.task_alloc(bytes)) {}
    ~Scratch() { m_rt.task_free(m_at); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    [[nodiscard]] GuestAddr at(u32 off = 0) const { return m_at == 0 ? 0 : m_at + off; }
    [[nodiscard]] bool ok() const { return m_at != 0; }

private:
    MfRuntime& m_rt;
    GuestAddr m_at;
};

u32 tcall(MfRuntime& rt, Marshaler& m, GuestAddr t, u32 slot, std::initializer_list<u64> rest) {
    std::vector<u64> a{t};
    a.insert(a.end(), rest.begin(), rest.end());
    return rt.call(m, t, slot, a.data(), a.size());
}

Items items_of(MfRuntime& rt, Marshaler& m, GuestAddr type) {
    u32 hr = 0;
    auto it = MfAttributeStore::read_any(rt, m, type, hr);
    return it ? *it : Items{};
}

std::optional<MfGuid> guid_of(const Items& it, const MfGuid& key) { return mfconv::get_guid(it, key); }

// put_u32, overlay, available_outputs, release_all, current_output,
// create_converter, Candidates, complete_audio, complete_video and
// is_uncompressed_audio are shared with the topology loader
// (mft_type_negotiation.hpp).
using mftneg::put_u32;
using mftneg::overlay;
using mftneg::available_outputs;
using mftneg::release_all;
using mftneg::current_output;
using mftneg::create_converter;
using Candidates = mftneg::Candidates;
using mftneg::complete_audio;
using mftneg::complete_video;
using mftneg::is_uncompressed_audio;

}  // namespace

// ---------------------------------------------------------------- types

GuestAddr MfSourceReaderObject::new_type(Marshaler& m, const Items& items) {
    auto t = std::make_shared<MfMediaTypeObject>(m_rt);
    t->attrs.assign(m, items);
    return m_rt.table.create(m, t, MfIface::MediaType);
}

GuestAddr MfSourceReaderObject::copy_type(Marshaler& m, GuestAddr type) {
    if (!type) return 0;
    return new_type(m, items_of(m_rt, m, type));
}

// ---------------------------------------------------------------- building

namespace {

/// A chain node over @p transform (adopts its reference).
std::optional<MfReaderNode> make_node(MfRuntime& rt, Marshaler& m, GuestAddr transform, const MfGuid& category, bool listed) {
    u32 hr = 0;
    auto drv = MftDriver::attach(rt, m, transform, hr);
    if (!drv) {
        (void)rt.release(m, transform);
        return std::nullopt;
    }
    MfReaderNode n;
    n.transform = transform;
    n.driver = std::move(drv);
    n.category = category;
    n.listed = listed;
    return n;
}

void release_node(MfRuntime& rt, Marshaler& m, MfReaderNode& n) {
    if (n.driver) {
        if (n.started) (void)n.driver->notify_end_streaming(m);
        n.driver->shutdown(m);
    }
    if (n.transform) (void)rt.release(m, n.transform);
    n = MfReaderNode{};
}

}  // namespace

void MfSourceReaderObject::chain_release(Marshaler& m, MfReaderStream& s) {
    for (auto& n : s.chain) release_node(m_rt, m, n);
    s.chain.clear();
}

/// D3D11 mode (Learn "Source Reader": MF_SOURCE_READER_D3D_MANAGER "enables
/// DXVA", "Supporting Direct3D 11 Video Decoding in Media Foundation"): the
/// reader's device manager is offered to a video transform before its types
/// are set (MFT_MESSAGE_SET_D3D_MANAGER, ulParam the manager's IUnknown). A
/// transform that refuses it runs in system memory. Recorded "== Reader D3D":
/// the decoder's outputs are D3D11 textures with DISABLE_DXVA too ("D3D_MANAGER+
/// DISABLE_DXVA MFVideoFormat_NV12 first sample: dxgi format=103 ..."), so the
/// manager goes to the decoder in every case; Vitreo never decodes on
/// ID3D11VideoDevice, which is what DXVA names.
static void offer_d3d_manager(MfRuntime& rt, Marshaler& m, GuestAddr transform, GuestAddr manager) {
    if (manager == 0 || transform == 0) return;
    (void)tcall(rt, m, transform, kProcessMessage, {kMftMessageSetD3DManager, manager});
}

u32 mf_reader_set_current_type(MfSourceReaderObject& r, Marshaler& m, MfReaderStream& s, GuestAddr type) {
    MfRuntime& rt = r.m_rt;
    if (type == 0) return E_INVALIDARG_;
    const Items req = items_of(rt, m, type);
    const auto major = guid_of(req, g::MF_MT_MAJOR_TYPE);
    if (!major || !(*major == s.major)) return kInvalidMediaType;
    const Items native = items_of(rt, m, s.native_current);
    const MfGuid native_sub = guid_of(native, g::MF_MT_SUBTYPE).value_or(MfGuid{});
    const bool video = s.major == g::MFMediaType_Video;

    const auto install = [&](std::vector<MfReaderNode> chain, GuestAddr last_out) {
        r.chain_release(m, s);
        s.chain = std::move(chain);
        if (s.current) (void)rt.release(m, s.current);
        s.current = r.copy_type(m, last_out);
        // A new chain starts on a key frame if the stream has already run.
        s.need_key = !s.chain.empty() && s.next_time != 0;
        for (auto& o : s.outputs)
            if (o.sample) (void)rt.release(m, o.sample);
        s.outputs.clear();
        s.end_queued = false;
    };

    // 1. The native type itself: no transform ("SetCurrentMediaType(...)" of a
    // native subtype; "PCM transforms: count=0 []" for pcm16.wav).
    if (mfconv::compare_full_to_partial(native, req)) {
        install({}, s.native_current);
        return S_OK_;
    }

    // 2. A decoder whose output list has the request.
    std::vector<MfReaderNode> chain;
    GuestAddr decoder = 0;
    std::vector<std::pair<GuestAddr, Items>> dec_outs;
    const MfGuid dec_cat = video ? mft::MFT_CATEGORY_VIDEO_DECODER : mft::MFT_CATEGORY_AUDIO_DECODER;
    bool uncompressed = !video && is_uncompressed_audio(native_sub);
    if (!uncompressed) {
        Candidates c(r.m_mgr, m, dec_cat, MftTypeInfo{s.major, native_sub}, r.m_hardware_transforms);
        for (usize i = 0; i < c.size(); ++i) {
            const GuestAddr t = c.activate(i);
            if (!t) continue;
            // DISABLE_DXVA: the decoder decodes in system memory ("D3D_MANAGER+
            // DISABLE_DXVA ... output stream info -> 00000000 flags=0x7") and
            // the reader copies its output into a texture (dxva_off_copy).
            if (video && !r.m_disable_dxva) offer_d3d_manager(rt, m, t, r.m_d3d_manager);
            if (failed(tcall(rt, m, t, kSetInputType, {0, s.native_current, 0}))) {
                (void)rt.release(m, t);
                continue;
            }
            auto outs = available_outputs(rt, m, t);
            for (auto& [ot, oi] : outs) {
                if (!mfconv::compare_full_to_partial(oi, req)) continue;
                if (failed(tcall(rt, m, t, kSetOutputType, {0, ot, 0}))) continue;
                auto node = make_node(rt, m, t, dec_cat, true);
                if (!node) {
                    release_all(rt, m, outs);
                    if (decoder) (void)rt.release(m, decoder);
                    return E_OUTOFMEMORY_;
                }
                chain.push_back(std::move(*node));
                const GuestAddr cur = current_output(rt, m, t);
                install(std::move(chain), cur ? cur : ot);
                if (cur) (void)rt.release(m, cur);
                release_all(rt, m, outs);
                if (decoder) (void)rt.release(m, decoder);
                return S_OK_;
            }
            if (!decoder) {
                decoder = t;
                dec_outs = std::move(outs);
            } else {
                release_all(rt, m, outs);
                (void)rt.release(m, t);
            }
        }
        // Recorded "R3 unknown compressed subtype: SetCurrentMediaType(NV12)
        // -> c00d5212": no decoder takes the native type.
        if (!decoder) return video || !uncompressed ? kCodecNotFound : kInvalidMediaType;
    }

    // 3. Converters: the Audio Resampler DSP after the decoder (or on the
    // native PCM / float stream), listed as MFT_CATEGORY_AUDIO_EFFECT ("a.m4a
    // PCM16 44100 transforms: count=2 [...DECODER...,...AUDIO_EFFECT...]");
    // the Video Processor MFT only with ENABLE_(ADVANCED_)VIDEO_PROCESSING, not
    // listed ("RGB32+VP transforms: count=1 [MFT_CATEGORY_VIDEO_DECODER/...]";
    // "SetCurrentMediaType(RGB32) -> c00d36b4" without it).
    const auto fail = [&](u32 hr) {
        release_all(rt, m, dec_outs);
        if (decoder) (void)rt.release(m, decoder);
        return hr;
    };
    if (r.m_disable_converters) return fail(kInvalidMediaType);
    if (video && !r.m_video_processing && !r.m_advanced_video_processing) return fail(kInvalidMediaType);

    // The intermediate type: audio, the decoder's first output type whatever
    // the request (mf_m5_fix2_probe "== Fix2 intermediate": "mp3_44s.mp3 PCM
    // 22050 6ch 16 transform 0 ... out: MFAudioFormat_Float", "aac_lc48.aac
    // PCM 44100 2ch 16 transform 0 ... out: MFAudioFormat_Float": the MP3 and
    // AAC decoders list Float first); video (unrecorded), NV12, else the
    // decoder's first output.
    GuestAddr inter = 0;
    Items inter_items;
    if (decoder) {
        if (video)
            for (auto& [ot, oi] : dec_outs)
                if (!inter && guid_of(oi, g::MF_MT_SUBTYPE) == g::MFVideoFormat_NV12) inter = ot, inter_items = oi;
        if (!inter && !dec_outs.empty()) inter = dec_outs[0].first, inter_items = dec_outs[0].second;
        if (!inter || failed(tcall(rt, m, decoder, kSetOutputType, {0, inter, 0}))) return fail(kInvalidMediaType);
        auto node = make_node(rt, m, decoder, dec_cat, true);
        decoder = 0;
        if (!node) return fail(E_OUTOFMEMORY_);
        chain.push_back(std::move(*node));
    } else {
        inter = s.native_current;
        inter_items = native;
    }
    const MfGuid conv_clsid = video ? mft::CLSID_VideoProcessorMFT : mft::CLSID_CResamplerMediaObject;
    const GuestAddr conv = create_converter(r.m_mgr, m, conv_clsid);
    const auto fail_chain = [&](u32 hr) {
        for (auto& n : chain) release_node(rt, m, n);
        return fail(hr);
    };
    if (!conv) return fail_chain(kInvalidMediaType);
    // "D3D_MANAGER+ADVANCED MFVideoFormat_RGB32 first sample: dxgi format=88
    // ... bind=0x28": the processor runs in D3D11 mode with ADVANCED.
    if (video && r.m_advanced_video_processing) offer_d3d_manager(rt, m, conv, r.m_d3d_manager);
    if (video && !r.m_advanced_video_processing) {
        // The processor ENABLE_VIDEO_PROCESSING inserts keeps the decoder's
        // times and durations (recorded mf_m7_probe "== M7 source reader":
        // "RGB32 read 1: ... time=1000000 duration=333332", the source's own
        // times, where a stand-alone processor re-times onto its frame-rate
        // grid): it runs with MF_XVP_DISABLE_FRC (IMFTransform::GetAttributes
        // slot 8, IMFAttributes::SetUINT32 slot 21).
        const GuestAddr pa = rt.task_alloc(8 + 16);
        if (pa != 0) {
            (void)m.write_ptr(pa, 0);
            if (tcall(rt, m, conv, 8, {pa}) == 0) {
                const GuestAddr attrs = static_cast<GuestAddr>(m.read_ptr(pa).value_or(0));
                if (attrs != 0) {
                    (void)MfAttributeStore::write_guid(m, pa + 8, mfsrc::MF_XVP_DISABLE_FRC);
                    (void)tcall(rt, m, attrs, 21, {pa + 8, 1});
                    (void)rt.release(m, attrs);
                }
            }
            rt.task_free(pa);
        }
    }
    if (failed(tcall(rt, m, conv, kSetInputType, {0, inter, 0}))) {
        (void)rt.release(m, conv);
        return fail_chain(kInvalidMediaType);
    }
    GuestAddr out_type = 0;
    if (video) {
        // The processor's own output list for the request's subtype (its
        // stride and image size), with the request on top.
        auto outs = available_outputs(rt, m, conv);
        for (auto& [ot, oi] : outs) {
            if (out_type || guid_of(oi, g::MF_MT_SUBTYPE) != guid_of(req, g::MF_MT_SUBTYPE)) continue;
            Items full = oi;
            for (const auto& k : {g::MF_MT_FRAME_SIZE, g::MF_MT_FRAME_RATE, g::MF_MT_PIXEL_ASPECT_RATIO})
                if (!mfconv::find(full, k))
                    if (const Item* x = mfconv::find(inter_items, k)) full.push_back(*x);
            overlay(full, req);
            complete_video(full);
            out_type = r.new_type(m, full);
        }
        release_all(rt, m, outs);
    } else {
        out_type = r.new_type(m, complete_audio(req, inter_items));
    }
    if (!out_type || failed(tcall(rt, m, conv, kSetOutputType, {0, out_type, 0}))) {
        if (out_type) (void)rt.release(m, out_type);
        (void)rt.release(m, conv);
        return fail_chain(kInvalidMediaType);
    }
    // Listed: the resampler, and the processor ENABLE_ADVANCED_VIDEO_PROCESSING
    // adds ("D3D_MANAGER+ADVANCED MFVideoFormat_RGB32 transforms: count=2
    // [...DECODER...,MFT_CATEGORY_VIDEO_PROCESSOR/GUID_NULL]"; without a D3D
    // manager unrecorded, the same by analogy); not the one ENABLE_VIDEO_PROCESSING
    // adds ("RGB32+VP transforms: count=1").
    auto node = make_node(rt, m, conv, video ? mft::MFT_CATEGORY_VIDEO_PROCESSOR : mft::MFT_CATEGORY_AUDIO_EFFECT,
                          !video || r.m_advanced_video_processing);
    if (!node) {
        (void)rt.release(m, out_type);
        return fail_chain(E_OUTOFMEMORY_);
    }
    chain.push_back(std::move(*node));
    // The reader's current type is the type it gave the resampler, not the
    // resampler's wave-format form of it (mf_m5_fix2_probe "pcm16.wav Float
    // 0 1ch current: ... mask=4 prefer=1 attrs=10" over "transform 0 ...
    // out: ... mask=4 prefer=- attrs=9"); the video processor's own.
    const GuestAddr cur = video ? current_output(rt, m, conv) : 0;
    install(std::move(chain), cur ? cur : out_type);
    if (cur) (void)rt.release(m, cur);
    (void)rt.release(m, out_type);
    release_all(rt, m, dec_outs);
    return S_OK_;
}

u32 mf_reader_add_transform(MfSourceReaderObject& r, Marshaler& m, MfReaderStream& s, GuestAddr unk) {
    MfRuntime& rt = r.m_rt;
    if (unk == 0) return E_INVALIDARG_;  // recorded "AddTransformForStream(0, NULL) -> 80070057"
    Scratch q(rt, 24);
    if (!q.ok()) return E_OUTOFMEMORY_;
    (void)MfAttributeStore::write_guid(m, q.at(), mft::IID_IMFTransform);
    (void)m.write_ptr(q.at(16), 0);
    if (failed(rt.query(m, unk, q.at(), q.at(16)))) {
        // An IMFActivate is refused (recorded "AddTransformForStream(
        // FIRST_VIDEO, video processor activate) -> c00d36b2" and
        // "(0, AUDIO_EFFECT activate) -> c00d36bb"; Learn documents
        // activates as accepted: the recorded refusals are kept).
        (void)MfAttributeStore::write_guid(m, q.at(), mfsrc::kIidIMFActivate);
        (void)m.write_ptr(q.at(16), 0);
        if (!failed(rt.query(m, unk, q.at(), q.at(16)))) {
            (void)rt.release(m, static_cast<GuestAddr>(m.read_ptr(q.at(16)).value_or(0)));
            return s.major == g::MFMediaType_Video ? kInvalidRequest : kUnexpected;
        }
        return E_NOINTERFACE_;
    }
    const GuestAddr t = static_cast<GuestAddr>(m.read_ptr(q.at(16)).value_or(0));
    // Added after the decoder, in place of the reader's own converters
    // (recorded "after AddTransform resampler transforms: count=1
    // [MFT_CATEGORY_AUDIO_DECODER/GUID_NULL]"), on the current output of the
    // chain ("AddTransformForStream(0, resampler) on native type -> c00d36b4":
    // the AAC native type is refused by the resampler).
    std::vector<MfReaderNode> keep;
    for (auto& n : s.chain) {
        if (n.category == mft::MFT_CATEGORY_VIDEO_DECODER || n.category == mft::MFT_CATEGORY_AUDIO_DECODER) keep.push_back(n);
        else release_node(rt, m, n);
    }
    s.chain = std::move(keep);
    // The decoder's output goes back to its listed type of the current
    // subtype, which the reader's converter had made unnecessary (recorded
    // "after AddTransform read 0 -> ... len=4096" after a PCM 44100 request:
    // PCM 48000 from the AAC decoder, whose output was Float while the
    // resampler was in place, mf_m5_fix2_probe "a.m4a PCM 44100 2ch 16
    // transform 0 ... out: MFAudioFormat_Float").
    if (!s.chain.empty() && s.current) {
        const GuestAddr dec = s.chain.back().transform;
        const auto want = guid_of(items_of(rt, m, s.current), g::MF_MT_SUBTYPE);
        auto outs = available_outputs(rt, m, dec);
        for (auto& [ot, oi] : outs)
            if (want && guid_of(oi, g::MF_MT_SUBTYPE) == *want) {
                (void)tcall(rt, m, dec, kSetOutputType, {0, ot, 0});
                break;
            }
        release_all(rt, m, outs);
    }
    GuestAddr in = s.chain.empty() ? 0 : current_output(rt, m, s.chain.back().transform);
    const GuestAddr in_type = in ? in : s.native_current;
    u32 hr = tcall(rt, m, t, kSetInputType, {0, in_type, 0});
    if (failed(hr)) {
        // The copy before the release: in_type may be the only reference.
        const GuestAddr copy = r.copy_type(m, in_type);
        if (in) (void)rt.release(m, in);
        (void)rt.release(m, t);
        if (s.current) (void)rt.release(m, s.current);
        s.current = copy;
        return kInvalidMediaType;
    }
    // The output: the input format itself when the transform takes it (an
    // effect that leaves the format alone; recorded "after AddTransform read
    // 0 -> ... dur=213333 len=4096": the decoder's PCM 48000 passes through),
    // else its first listed output of the current subtype.
    hr = tcall(rt, m, t, kSetOutputType, {0, in_type, 0});
    if (in) (void)rt.release(m, in);
    if (failed(hr)) {
        auto outs = available_outputs(rt, m, t);
        const Items cur = items_of(rt, m, s.current);
        GuestAddr chosen = 0;
        for (auto& [ot, oi] : outs)
            if (!chosen && guid_of(oi, g::MF_MT_SUBTYPE) == guid_of(cur, g::MF_MT_SUBTYPE)) chosen = ot;
        if (!chosen && !outs.empty()) chosen = outs[0].first;
        hr = chosen ? tcall(rt, m, t, kSetOutputType, {0, chosen, 0}) : kInvalidMediaType;
        release_all(rt, m, outs);
    }
    if (failed(hr)) {
        (void)rt.release(m, t);
        return kInvalidMediaType;
    }
    auto node = make_node(rt, m, t, s.major == g::MFMediaType_Video ? mft::MFT_CATEGORY_VIDEO_EFFECT : mft::MFT_CATEGORY_AUDIO_EFFECT,
                          false);
    if (!node) return E_OUTOFMEMORY_;
    s.chain.push_back(std::move(*node));
    const GuestAddr out = current_output(rt, m, t);
    if (out) {
        if (s.current) (void)rt.release(m, s.current);
        s.current = r.copy_type(m, out);
        (void)rt.release(m, out);
    }
    return S_OK_;
}

// ---------------------------------------------------------------- streaming

u32 MfSourceReaderObject::node_output(Marshaler& m, MfReaderStream& s, usize k, GuestAddr& sample, u32& status) {
    MfReaderNode& n = s.chain[k];
    sample = 0;
    status = 0;
    const bool is64 = m.cpu_is_64bit();
    Scratch sc(m_rt, 64);
    if (!sc.ok()) return E_OUTOFMEMORY_;
    // MFT_OUTPUT_STREAM_INFO {dwFlags, cbSize, cbAlignment}.
    if (failed(tcall(m_rt, m, n.transform, kGetOutputStreamInfo, {0, sc.at(48)}))) return kUnexpected;
    const u32 flags = m.read_u32(sc.at(48)).value_or(0);
    const u32 size = m.read_u32(sc.at(52)).value_or(0);
    const u32 align = m.read_u32(sc.at(56)).value_or(0);
    GuestAddr mine = 0;
    if (!(flags & (kMftOutputStreamProvidesSamples | kMftOutputStreamCanProvideSamples))) {
        // The client allocates (Learn "Basic MFT Processing Model"): cbSize
        // is the minimum.
        const u32 want = std::max<u32>(size, 1);
        Scratch o(m_rt, 16);
        if (!o.ok() || failed(m_mgr.samples().create(m, o.at()))) return E_OUTOFMEMORY_;
        mine = static_cast<GuestAddr>(m.read_ptr(o.at()).value_or(0));
        // A decoder's buffer is the one MFCreateMediaBufferFromMediaType makes
        // for its output type, the input's duration and cbSize (mf_m5_fix_probe
        // "== Fix reader buffers": "aac_lc48.aac Float read 0 ... max=376840"
        // for a 9813318 hns input, "a.m4a Float read 0 ... max=49152" = cbSize;
        // "== Fix type keys": "hevc.mp4 buffer 0 current=41472 max=41472", "2D
        // Lock2D -> 00000000 pitch=192" for 176x144 NV12). An audio converter's
        // (the Audio Resampler DSP: cbSize one block) is
        // MFCreateMediaBufferFromMediaType's for its output type and an input
        // duration, so one input gives one output: the longest input it has had
        // (mf_m5_fix3_probe "== Fix3 resampler buffers": "pcm16.wav Float ...
        // max=35304" for 1000000 hns of 44100 Hz stereo float, "a.m4a PCM 44100
        // mono 16 ... max=1890" for 213333 hns, "mp3_44s.mp3 Float 48000 read 1
        // ... max=190600" for the longer second input). Which earlier buffer
        // Windows' reader recycles is its sample pool's (aac_lc48.aac read 2
        // gets a buffer for its own shorter input).
        const bool audio_converter = s.major == g::MFMediaType_Audio && n.category == mft::MFT_CATEGORY_AUDIO_EFFECT;
        u32 bhr = E_OUTOFMEMORY_;
        if (n.category == mft::MFT_CATEGORY_AUDIO_DECODER || n.category == mft::MFT_CATEGORY_VIDEO_DECODER ||
            audio_converter) {
            const GuestAddr ot = current_output(m_rt, m, n.transform);
            if (ot) {
                if (!n.buffer_duration) n.buffer_duration = n.in_duration;
                else if (audio_converter) n.buffer_duration = std::max(*n.buffer_duration, n.in_duration);
                bhr = m_mgr.buffers().create_from_media_type(m, ot, *n.buffer_duration, size, align, o.at(8));
                (void)m_rt.release(m, ot);
            }
        } else {
            bhr = m_mgr.buffers().create_aligned(m, want, align ? align - 1 : 0, o.at(8));
        }
        if (failed(bhr)) {
            (void)m_rt.release(m, mine);
            return E_OUTOFMEMORY_;
        }
        const GuestAddr buf = static_cast<GuestAddr>(m.read_ptr(o.at(8)).value_or(0));
        if (auto so = m_mgr.samples().find(mine)) so->add_buffer(m, buf);
        (void)m_rt.release(m, buf);
    }
    // MFT_OUTPUT_DATA_BUFFER {dwStreamID, pSample, dwStatus, pEvents}.
    const GuestAddr odb = sc.at(0);
    const u32 ps = is64 ? 8 : 4;
    (void)m.write_u32(odb, 0);
    (void)m.write_ptr(odb + ps, mine);
    (void)m.write_u32(odb + 2 * ps, 0);
    (void)m.write_ptr(odb + 3 * ps, 0);
    (void)m.write_u32(sc.at(40), 0);
    const u32 hr = n.driver->process_output(m, 0, 1, odb, sc.at(40));
    const GuestAddr got = static_cast<GuestAddr>(m.read_ptr(odb + ps).value_or(0));
    const GuestAddr events = static_cast<GuestAddr>(m.read_ptr(odb + 3 * ps).value_or(0));
    status = m.read_u32(odb + 2 * ps).value_or(0);
    if (events) (void)m_rt.release(m, events);
    if (failed(hr) || got == 0) {
        if (got && got != mine) (void)m_rt.release(m, got);
        if (mine) (void)m_rt.release(m, mine);
        return failed(hr) ? hr : kNeedMoreInput;
    }
    if (mine && got != mine) (void)m_rt.release(m, mine);
    sample = got;
    return hr;
}

u32 MfSourceReaderObject::node_renegotiate(Marshaler& m, MfReaderStream& s, usize k) {
    // Learn "Handling Stream Changes": the new output type from
    // GetOutputAvailableType, the same subtype as before.
    MfReaderNode& n = s.chain[k];
    const GuestAddr before = current_output(m_rt, m, n.transform);
    const auto want = before ? guid_of(items_of(m_rt, m, before), g::MF_MT_SUBTYPE)
                             : guid_of(items_of(m_rt, m, s.current), g::MF_MT_SUBTYPE);
    if (before) (void)m_rt.release(m, before);
    auto outs = available_outputs(m_rt, m, n.transform);
    GuestAddr chosen = 0;
    for (auto& [ot, oi] : outs)
        if (!chosen && guid_of(oi, g::MF_MT_SUBTYPE) == want) chosen = ot;
    if (!chosen && !outs.empty()) chosen = outs[0].first;
    u32 hr = chosen ? tcall(m_rt, m, n.transform, kSetOutputType, {0, chosen, 0}) : kInvalidMediaType;
    release_all(m_rt, m, outs);
    if (failed(hr)) return hr;
    s.type_changed = true;
    const GuestAddr now = current_output(m_rt, m, n.transform);
    if (k + 1 == s.chain.size()) {
        if (now) {
            if (s.current) (void)m_rt.release(m, s.current);
            s.current = copy_type(m, now);
            (void)m_rt.release(m, now);
        }
        return S_OK_;
    }
    // The next node takes the new type; the video processor
    // ENABLE_VIDEO_PROCESSING added (unlisted) follows the new frame size
    // (recorded "v1080 RGB32 current after first read -> ... size=1920x1088"),
    // the one ENABLE_ADVANCED_VIDEO_PROCESSING added (listed) and an audio
    // converter keep their output ("D3D_MANAGER+ADVANCED MFVideoFormat_RGB32
    // first sample: dxgi format=88 176x144" after a 192x144 decoder change).
    MfReaderNode& next = s.chain[k + 1];
    const GuestAddr keep_out = current_output(m_rt, m, next.transform);
    const Items now_items = items_of(m_rt, m, now);
    hr = now ? tcall(m_rt, m, next.transform, kSetInputType, {0, now, 0}) : kInvalidMediaType;
    if (now) (void)m_rt.release(m, now);
    if (failed(hr)) {
        if (keep_out) (void)m_rt.release(m, keep_out);
        return hr;
    }
    if (s.major == g::MFMediaType_Video && !next.listed) {
        const Items cur = items_of(m_rt, m, keep_out ? keep_out : s.current);
        auto nouts = available_outputs(m_rt, m, next.transform);
        GuestAddr out_type = 0;
        for (auto& [ot, oi] : nouts) {
            if (out_type || guid_of(oi, g::MF_MT_SUBTYPE) != guid_of(cur, g::MF_MT_SUBTYPE)) continue;
            Items full = cur;
            for (const auto& key : {g::MF_MT_FRAME_SIZE, g::MF_MT_DEFAULT_STRIDE, g::MF_MT_SAMPLE_SIZE, g::MF_MT_FRAME_RATE})
                if (const Item* x = mfconv::find(oi, key)) overlay(full, {*x});
            if (const Item* x = mfconv::find(now_items, g::MF_MT_FRAME_SIZE)) overlay(full, {*x});
            complete_video(full);
            out_type = new_type(m, full);
        }
        release_all(m_rt, m, nouts);
        hr = out_type ? tcall(m_rt, m, next.transform, kSetOutputType, {0, out_type, 0}) : kInvalidMediaType;
        if (out_type) (void)m_rt.release(m, out_type);
    } else if (keep_out) {
        hr = tcall(m_rt, m, next.transform, kSetOutputType, {0, keep_out, 0});
    }
    if (keep_out) (void)m_rt.release(m, keep_out);
    if (failed(hr)) return hr;
    if (k + 2 == s.chain.size()) {
        const GuestAddr last = current_output(m_rt, m, next.transform);
        if (last) {
            if (s.current) (void)m_rt.release(m, s.current);
            s.current = copy_type(m, last);
            (void)m_rt.release(m, last);
        }
    }
    return S_OK_;
}

/// IMFTransform::GetAttributes (slot 8) / GetOutputStreamAttributes(0) (slot
/// 10), then IMFAttributes::SetUINT32 (slot 21).
static void set_transform_u32(MfRuntime& rt, Marshaler& m, GuestAddr t, bool output_stream, const MfGuid& key, u32 v) {
    const GuestAddr pa = rt.task_alloc(8 + 16);
    if (pa == 0) return;
    (void)m.write_ptr(pa, 0);
    const u32 hr = output_stream ? tcall(rt, m, t, 10, {0, pa}) : tcall(rt, m, t, 8, {pa});
    if (hr == 0) {
        const GuestAddr attrs = static_cast<GuestAddr>(m.read_ptr(pa).value_or(0));
        if (attrs != 0) {
            (void)MfAttributeStore::write_guid(m, pa + 8, key);
            (void)tcall(rt, m, attrs, 21, {pa + 8, v});
            (void)rt.release(m, attrs);
        }
    }
    rt.task_free(pa);
}

void MfSourceReaderObject::start_node(Marshaler& m, MfReaderStream& s, MfReaderNode& n) {
    // What the reader sets on its video transforms when the stream starts
    // (mf_m7_reader_decoder_probe, winoracle-gpu: absent "before read",
    // present "after read"): the decoder's MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT 6
    // ("no manager ... after read transform 0 attributes
    // MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT -> 00000000 u32=6"), and with a device
    // manager MF_SA_D3D11_BINDFLAGS D3D11_BIND_VIDEO_ENCODER on its output
    // stream ("D3D_MANAGER ... output stream attributes MF_SA_D3D11_BINDFLAGS
    // -> 00000000 u32=1024"; the decoder's array is then "array=24 ...
    // bind=0x600"). Windows sets the same two on the video processor in D3D11
    // mode ("D3D_MANAGER+ADVANCED MFVideoFormat_RGB32 after read transform 1
    // ...") and its texture stays "bind=0x28"; whether its processor reads
    // them is unrecorded, so Vitreo's processor is not given them.
    if (s.major == g::MFMediaType_Video && n.category == mft::MFT_CATEGORY_VIDEO_DECODER) {
        set_transform_u32(m_rt, m, n.transform, false, mfdxgi::MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT, 6);
        if (m_d3d_manager != 0)
            set_transform_u32(m_rt, m, n.transform, true, mfdxgi::MF_SA_D3D11_BINDFLAGS, mfdxgi::kBindVideoEncoder);
    }
    (void)n.driver->start(m);
    n.started = true;
}

u32 MfSourceReaderObject::dxva_off_copy(Marshaler& m, MfReaderStream& s, GuestAddr& sample) {
    auto so = m_mgr.samples().find(sample);
    if (!so || so->buffers().size() != 1) return S_OK_;
    if (m_mgr.table().find_as<MfDxgiBuffer>(so->buffers()[0])) return S_OK_;  // already a texture
    const GuestAddr ot = current_output(m_rt, m, s.chain.back().transform);
    if (!ot) return S_OK_;
    const Items t = items_of(m_rt, m, ot);
    (void)m_rt.release(m, ot);
    const MfGuid sub = guid_of(t, g::MF_MT_SUBTYPE).value_or(MfGuid{});
    if (!MftD3DOutput::texture_subtype(sub)) return S_OK_;  // other subtypes stay system memory
    u32 w = 0, h = 0;
    if (auto fs = mfconv::get_u64(t, g::MF_MT_FRAME_SIZE)) {
        w = static_cast<u32>(*fs >> 32);
        h = static_cast<u32>(*fs);
    }
    if (w == 0 || h == 0) return S_OK_;
    if (!m_copy_out) {
        // The reader's own handle on the manager's device (Learn
        // IMFDXGIDeviceManager::OpenDeviceHandle / GetVideoService).
        auto out = std::make_shared<MftD3DOutput>(m_mgr);
        const GuestAddr sc = m_rt.task_alloc(48);
        if (sc == 0) return E_OUTOFMEMORY_;
        u32 hr = kUnexpected;
        (void)MfAttributeStore::write_guid(m, sc, mfdxgi::kIidIMFDXGIDeviceManager);
        (void)m.write_ptr(sc + 16, 0);
        if (m_rt.query(m, m_d3d_manager, sc, sc + 16) == S_OK_) {
            const GuestAddr face = static_cast<GuestAddr>(m.read_ptr(sc + 16).value_or(0));
            (void)m.write_ptr(sc + 24, 0);
            if (face != 0 && tcall(m_rt, m, face, 6, {sc + 24}) == S_OK_) {  // OpenDeviceHandle
                const u64 handle = m.read_ptr(sc + 24).value_or(0);
                (void)MfAttributeStore::write_guid(m, sc, mfdxgi::kIidID3D11Device);
                (void)m.write_ptr(sc + 32, 0);
                const GuestAddr dev = tcall(m_rt, m, face, 4, {handle, sc, sc + 32}) == S_OK_  // GetVideoService
                                          ? static_cast<GuestAddr>(m.read_ptr(sc + 32).value_or(0))
                                          : 0;
                const bool ours = dev != 0 && m_rt.services.d3d11 && m_rt.services.d3d11->device_of(dev) != 0;
                if (dev) (void)m_rt.release(m, dev);
                if (ours) {
                    out->attach(m, face, handle);  // takes the QueryInterface reference and the handle
                    hr = S_OK_;
                } else {
                    (void)tcall(m_rt, m, face, 3, {handle});  // CloseDeviceHandle
                    (void)m_rt.release(m, face);
                }
            } else if (face != 0) {
                (void)m_rt.release(m, face);
            }
        }
        m_rt.task_free(sc);
        if (hr != S_OK_) return hr;
        m_copy_out = std::move(out);
    }
    // The decoder's buffer in contiguous form (IMFMediaBuffer::Lock, slot 3):
    // rows of w bytes, the chroma plane after the luma.
    const GuestAddr src_buf = so->buffers()[0];
    const u32 bps = sub == mft::MFVideoFormat_P010 ? 2 : 1;
    MftD3DOutput::Picture p;
    p.desc.width = w;
    p.desc.height = h;
    p.desc.format = bps == 2 ? mfdxgi::kDxgiFormatP010 : mfdxgi::kDxgiFormatNV12;
    p.desc.array_size = 1;
    p.desc.mip_levels = 1;
    p.desc.usage = mfdxgi::kUsageDefault;
    p.desc.bind_flags = mfdxgi::kBindVideoEncoder;  // "array=1 usage=0 bind=0x400"
    p.time = so->sample_time();
    p.duration = so->sample_duration();
    MfRuntime& rt = m_rt;
    p.render_cpu = [&rt, src_buf, w, h, bps](Marshaler& wm, GuestAddr dst, u32 pitch) -> u32 {
        const GuestAddr sc = rt.task_alloc(16);
        if (sc == 0) return E_OUTOFMEMORY_;
        u32 hr = tcall(rt, wm, src_buf, 3, {sc, 0, sc + 8});  // Lock(&p, NULL, &cur)
        if (hr == S_OK_) {
            const GuestAddr src = static_cast<GuestAddr>(wm.read_ptr(sc).value_or(0));
            const u32 cur = wm.read_u32(sc + 8).value_or(0);
            const u32 row = w * bps;
            const u32 rows = h + h / 2;
            if (src == 0 || cur < u64{row} * rows) {
                hr = kUnexpected;
            } else {
                std::vector<u8> line(row);
                for (u32 y = 0; y < rows && hr == S_OK_; ++y) {
                    if (wm.memory().read_bytes(src + u64{y} * row, line.data(), row).is_err() ||
                        wm.memory().write_bytes(dst + u64{y} * pitch, line.data(), row).is_err())
                        hr = kUnexpected;
                }
            }
            (void)tcall(rt, wm, src_buf, 4, {});  // Unlock
        }
        rt.task_free(sc);
        return hr;
    };
    GuestAddr made = 0;
    const u32 hr = m_copy_out->make_sample(m, p, made);
    if (hr != S_OK_) return hr;
    (void)m_rt.release(m, sample);
    sample = made;
    return S_OK_;
}

u32 MfSourceReaderObject::chain_feed(Marshaler& m, MfReaderStream& s, GuestAddr sample) {
    if (s.chain.empty()) {
        // A native sample is handed on with one buffer (recorded "== Reader
        // more": "video native read 0 -> ... len=3473 bufs=1", where the source
        // itself splits it, "== Source buffers"): IMFSample::
        // ConvertToContiguousBuffer, which replaces a sample's several buffers
        // with one (Learn IMFSample::ConvertToContiguousBuffer).
        {
            Scratch sc(m_rt, 16);
            if (sc.ok()) {
                (void)m.write_ptr(sc.at(), 0);
                const u64 a[2] = {sample, sc.at()};
                if (m_rt.call(m, sample, mft_slot(MfIface::Sample, "ConvertToContiguousBuffer"), a, 2) == S_OK_) {
                    const GuestAddr buf = static_cast<GuestAddr>(m.read_ptr(sc.at()).value_or(0));
                    if (buf) (void)m_rt.release(m, buf);
                }
            }
        }
        MfReaderOutput o;
        o.sample = sample;
        m_rt.add_ref(m, sample);
        if (auto so = m_mgr.samples().find(sample)) o.time = so->sample_time().value_or(0);
        push_output(s, o);
        return S_OK_;
    }
    MfReaderNode& n = s.chain[0];
    if (!n.started) start_node(m, s, n);
    if (auto so = m_mgr.samples().find(sample)) n.in_duration = so->sample_duration().value_or(n.in_duration);
    for (int tries = 0;; ++tries) {
        const u32 hr = n.driver->process_input(m, 0, sample);
        if (hr != mfsrc::kMfENotAccepting || tries > 64) {
            if (failed(hr)) return hr;
            break;
        }
        // Not accepting: its output first (Learn "Basic MFT Processing Model").
        const u32 p = chain_pull(m, s, 0);
        if (failed(p)) return p;
        if (n.driver->is_async()) (void)n.driver->wait_for_work(100);
    }
    n.fed = true;
    return chain_pull(m, s, 0);
}

u32 MfSourceReaderObject::chain_pull(Marshaler& m, MfReaderStream& s, usize k) {
    for (int guard = 0; guard < 4096; ++guard) {
        GuestAddr out = 0;
        u32 status = 0;
        u32 hr = node_output(m, s, k, out, status);
        if (hr == kNeedMoreInput) return S_OK_;
        if (hr == kStreamChange) {
            hr = node_renegotiate(m, s, k);
            if (failed(hr)) return hr;
            continue;
        }
        if (failed(hr)) return hr;
        if (k + 1 == s.chain.size()) {
            if (m_disable_dxva && m_d3d_manager != 0 && s.major == g::MFMediaType_Video) {
                hr = dxva_off_copy(m, s, out);
                if (failed(hr)) return hr;
            }
            MfReaderOutput o;
            o.sample = out;
            if (auto so = m_mgr.samples().find(out)) o.time = so->sample_time().value_or(0);
            else {
                // A guest sample: IMFSample::GetSampleTime (slot 35).
                Scratch t(m_rt, 8);
                if (t.ok() && !failed(tcall(m_rt, m, out, 35, {t.at()})))
                    o.time = static_cast<i64>(m.read_u64(t.at()).value_or(0));
            }
            push_output(s, o);
            continue;
        }
        MfReaderNode& next = s.chain[k + 1];
        if (!next.started) start_node(m, s, next);
        if (auto so = m_mgr.samples().find(out)) next.in_duration = so->sample_duration().value_or(next.in_duration);
        hr = next.driver->process_input(m, 0, out);
        (void)m_rt.release(m, out);
        if (failed(hr)) return hr;
        next.fed = true;
        hr = chain_pull(m, s, k + 1);
        if (failed(hr)) return hr;
    }
    return S_OK_;
}

u32 MfSourceReaderObject::chain_drain(Marshaler& m, MfReaderStream& s) {
    for (usize k = 0; k < s.chain.size(); ++k) {
        MfReaderNode& n = s.chain[k];
        if (!n.started) continue;
        u32 hr = n.driver->drain(m, 5000);
        if (failed(hr)) return hr;
        hr = chain_pull(m, s, k);
        if (failed(hr)) return hr;
        n.fed = false;
    }
    return S_OK_;
}

void MfSourceReaderObject::chain_flush(Marshaler& m, MfReaderStream& s) {
    bool decoder = false;
    for (auto& n : s.chain) {
        if (!n.started) continue;
        (void)n.driver->flush(m);
        decoder = decoder || (n.fed && n.category == mft::MFT_CATEGORY_VIDEO_DECODER);
        n.fed = false;
    }
    // A flushed video decoder restarts on a key frame (Learn "Basic MFT
    // Processing Model": after a flush the MFT has no reference frames).
    if (decoder) s.need_key = true;
}

}  // namespace vitreo::winapi::mfreadwrite
