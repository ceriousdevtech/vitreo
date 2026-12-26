// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_audio_decoder.hpp"

#include "media/codec/aac_config.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mfplat.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_media_object.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"

#include <algorithm>
#include <cstdio>

namespace vitreo::winapi::inline mft {

using namespace mft;

namespace {

// mmreg.h WAVE_FORMAT_RAW_AAC1: the AudioSpecificConfig-only AAC subtype
// ("AAC in 1 ... guid=base-tag-255").
constexpr MfGuid kRawAac1 = [] {
    MfGuid g = mfguid::MFAudioFormat_Base;
    g.data1 = 0x00FF;
    return g;
}();

constexpr u32 kHeaacWaveInfoTail = 12;  // HEAACWAVEINFO after WAVEFORMATEX: wPayloadType .. dwReserved2

// The MPEG-1 (11172-3) and MPEG-2 LSF (13818-3) sampling rates ("MPEG
// SetInputType TEST_ONLY 11025/1 / 8000/1 / 96000/2 -> c00d36b4").
bool mpeg_rate(u32 r) {
    return r == 48000 || r == 44100 || r == 32000 || r == 24000 || r == 22050 || r == 16000;
}

// KSAUDIO_SPEAKER_MONO / _STEREO ("mask=0x4", "mask=0x3").
u32 default_mask(u16 ch) { return ch == 1 ? 0x4u : ch == 2 ? 0x3u : mfconv::default_channel_mask(ch); }

struct NativeFormat {
    u32 rate{0};
    u16 channels{0};
    u32 mask{0};
};

}  // namespace

MfAudioDecoderMft::MfAudioDecoderMft(MfPlatManager& mgr, const MftAudioProfile& profile)
    : MfTransformObject(mgr.runtime()), m_mgr(mgr), m_profile(profile), m_core(profile), m_store(mgr.runtime()) {
    if (std::find(profile.companions.begin(), profile.companions.end(), MfIface::MediaObject) != profile.companions.end())
        m_dmo = std::make_unique<MftMediaObjectFace>(*this);
}

MfAudioDecoderMft::~MfAudioDecoderMft() = default;

u32 MfAudioDecoderMft::create(MfPlatManager& mgr, const MftAudioProfile& profile, Marshaler& m, const MfGuid& iid,
                              GuestAddr out) {
    if (out == 0) return kEPointer;
    auto obj = std::make_shared<MfAudioDecoderMft>(mgr, profile);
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
    {
        std::lock_guard<std::mutex> lock(obj->m_mu);
        for (const auto& [k, v] : profile.attributes) obj->m_store.set_u32(m, k, v);
        obj->m_store_ready = true;
    }
    const GuestAddr ret = *face == MfIface::Transform ? cell : mgr.table().cell_for(m, obj, *face);
    (void)m.write_ptr(out, ret);
    return ret ? kSOk : kEOutOfMemory;
}

void MfAudioDecoderMft::on_final_release(Marshaler& m) {
    if (m_dmo) m_dmo->on_final_release(m);
    m_store.clear(m);
    std::vector<GuestAddr> held;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        held = drop_held_locked();
        m_core.set_format(std::nullopt);
        m_core.set_stream(std::nullopt);
    }
    // "<C> refs after the MFT's release: AU 2 refs=1".
    release_guest(m, held);
}

std::vector<GuestAddr> MfAudioDecoderMft::drop_held_locked() {
    std::vector<GuestAddr> out;
    if (m_held && m_held->ref) out.push_back(m_held->ref);
    m_held.reset();
    if (m_kept) out.push_back(m_kept);
    m_kept = 0;
    return out;
}

// IUnknown::AddRef / Release: a Vitreo cell's count directly, any other
// object through its vtable (MfRuntime::add_ref / release).
void MfAudioDecoderMft::add_ref_guest(Marshaler& m, GuestAddr obj) { rt().add_ref(m, obj); }

void MfAudioDecoderMft::release_guest(Marshaler& m, GuestAddr obj) {
    if (obj) (void)rt().release(m, obj);
}

void MfAudioDecoderMft::release_guest(Marshaler& m, const std::vector<GuestAddr>& objs) {
    for (GuestAddr o : objs) release_guest(m, o);
}

u64 MfAudioDecoderMft::call_companion(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::Attributes:
            // AAC / MPEG: QI IMFAttributes answers the GetAttributes store on
            // this object (COM identity: one object, "QI IID_IMFAttributes -> 00000000").
            return slot < 33 ? m_store.dispatch(slot, m) : kENotImpl;
        case MfIface::MediaObject:
            return m_dmo ? m_dmo->call_media_object(slot, m) : kENotImpl;
        case MfIface::PropertyStore:
            return m_dmo ? m_dmo->call_property_store(slot, m) : kENotImpl;
        default:
            return kENotImpl;
    }
}

// ---- types ---------------------------------------------------------------------

u32 MfAudioDecoderMft::validate_input(const mfconv::Items& t, MftAudioStream* stream) const {
    MftAudioStream s;
    const auto major = mfconv::get_guid(t, mfguid::MF_MT_MAJOR_TYPE);
    const auto sub = mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE);
    if (!major || *major != MFMediaType_Audio || !sub) return kMfEInvalidMediaType;
    s.rate = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND).value_or(0);
    s.channels = static_cast<u16>(mfconv::get_u32(t, mfguid::MF_MT_AUDIO_NUM_CHANNELS).value_or(0));
    const std::vector<u8>* ud = mfconv::get_blob(t, mfguid::MF_MT_USER_DATA);
    switch (m_profile.family) {
        case MftAudioFamily::Aac: {
            if (*sub == MFAudioFormat_ADTS) {
                s.transport = MftAudioStream::Transport::Adts;  // "SetInputType TEST_ONLY MFAudioFormat_ADTS -> 00000000"
                break;
            }
            std::span<const u8> asc;
            if (*sub == kRawAac1) {
                // "AAC RAW_AAC1 with ASC-only user data SetInputType -> 00000000".
                if (!ud) return kMfEInvalidMediaType;
                asc = *ud;
            } else if (*sub == MFAudioFormat_AAC) {
                // "payload 2 -> c00d36b4"; 0 raw, 1 ADTS, 3 LOAS.
                const u32 payload = mfconv::get_u32(t, mfguid::MF_MT_AAC_PAYLOAD_TYPE).value_or(0);
                if (payload == 1) s.transport = MftAudioStream::Transport::Adts;
                else if (payload == 3) s.transport = MftAudioStream::Transport::Loas;
                else if (payload != 0) return kMfEInvalidMediaType;
                // "no user data -> c00d36b4" (also every "channels N / rate N (no user data)" row).
                if (!ud || ud->size() < kHeaacWaveInfoTail) return kMfEInvalidMediaType;
                asc = std::span<const u8>(*ud).subspan(kHeaacWaveInfoTail);
            } else {
                return kMfEInvalidMediaType;
            }
            if (!asc.empty()) {
                // "ASC with escape sample-rate index -> c00d36b4".
                const auto c = vitreo::media::codec::parse_asc(asc);
                if (!c) return kMfEInvalidMediaType;
                s.asc.assign(asc.begin(), asc.end());
            } else if (s.transport == MftAudioStream::Transport::Raw) {
                // "user data header only -> 00000000": an AAC-LC config from the type.
                if (s.rate == 0 || s.channels == 0 || s.channels > 8 || s.channels == 7) return kMfEInvalidMediaType;
                vitreo::media::codec::AudioSpecificConfig c;
                c.object_type = 2;
                c.sample_rate = s.rate;
                c.channel_configuration = static_cast<u8>(s.channels == 8 ? 7 : s.channels);
                s.asc = vitreo::media::codec::build_asc(c);
                if (s.asc.empty()) return kMfEInvalidMediaType;
            }
            break;
        }
        case MftAudioFamily::Mp3:
            // Every rate and channel count of the rows is accepted; only the
            // subtype is checked ("MP3 SetInputType TEST_ONLY MFAudioFormat_MPEG -> c00d36b4").
            if (*sub != MFAudioFormat_MP3) return kMfEInvalidMediaType;
            break;
        case MftAudioFamily::Mpeg:
            if (*sub != MFAudioFormat_MPEG || !mpeg_rate(s.rate)) return kMfEInvalidMediaType;
            break;
    }
    if (stream) *stream = std::move(s);
    return kSOk;
}

std::vector<mfconv::Items> MfAudioDecoderMft::output_list() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return output_list_locked();
}

std::vector<mfconv::Items> MfAudioDecoderMft::output_list_locked() const {
    std::vector<mfconv::Items> list;
    if (!m_in) return list;
    MftAudioStream s;
    if (validate_input(*m_in, &s) != kSOk) return list;
    NativeFormat n{s.rate, s.channels, 0};
    if (m_profile.family == MftAudioFamily::Aac && !s.asc.empty()) {
        // The decoder's output: the SBR rate for HE-AAC ("AAC HE input rate
        // 24000 (core) ... out 0 ... rate=48000"), stereo for parametric stereo.
        if (auto c = vitreo::media::codec::parse_asc(s.asc)) {
            n.rate = c->extension_rate.value_or(c->sbr ? 2 * c->sample_rate : c->sample_rate);
            n.channels = c->channel_configuration ? vitreo::media::codec::aac_channel_count(c->channel_configuration)
                                                  : c->pce_channels;
            if (c->ps && n.channels == 1) n.channels = 2;
            if (auto map = vitreo::media::codec::aac_channel_map(c->channel_configuration)) n.mask = map->wave_mask;
        }
    }
    std::vector<u16> counts;
    switch (m_profile.channel_list) {
        case MftAudioChannelList::NativeThenStereo:
            counts.push_back(n.channels);
            if (n.channels > 2) counts.push_back(2);
            break;
        case MftAudioChannelList::NativeThenMono:
            counts.push_back(n.channels);
            if (n.channels == 2) counts.push_back(1);
            break;
        case MftAudioChannelList::StereoThenMono:
            counts.push_back(2);
            if (n.channels == 1) counts.push_back(1);
            break;
    }
    struct Fmt {
        const MfGuid* sub;
        u32 bits;
    };
    std::vector<Fmt> fmts = {{&MFAudioFormat_Float, 32}, {&MFAudioFormat_PCM, 16}};
    if (m_profile.pcm8) fmts.push_back({&MFAudioFormat_PCM, 8});
    for (u16 ch : counts) {
        for (const Fmt& f : fmts) {
            mfconv::Items t;
            const u32 block = ch * f.bits / 8;
            mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, *f.sub);
            mfconv::put_u32(t, mfguid::MF_MT_AUDIO_NUM_CHANNELS, ch);
            mfconv::put_u32(t, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, n.rate);
            mfconv::put_u32(t, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE, f.bits);
            mfconv::put_u32(t, mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT, block);
            mfconv::put_u32(t, mfguid::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, block * n.rate);
            mfconv::put_u32(t, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
            bool mask = false;
            switch (m_profile.mask_rule) {
                case MftAudioMaskRule::AboveStereo: mask = ch > 2; break;
                case MftAudioMaskRule::FloatOnly: mask = *f.sub == MFAudioFormat_Float; break;
                case MftAudioMaskRule::Always: mask = true; break;
            }
            if (mask) mfconv::put_u32(t, mfguid::MF_MT_AUDIO_CHANNEL_MASK, ch == n.channels && n.mask ? n.mask : default_mask(ch));
            else mfconv::put_u32(t, mfguid::MF_MT_AUDIO_PREFER_WAVEFORMATEX, 1);
            list.push_back(std::move(t));
        }
    }
    return list;
}

u32 MfAudioDecoderMft::validate_output_locked(const mfconv::Items& t) const {
    const auto major = mfconv::get_guid(t, mfguid::MF_MT_MAJOR_TYPE);
    const auto sub = mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE);
    if (!major || *major != MFMediaType_Audio || !sub) return kMfEInvalidMediaType;
    // A listed entry on subtype, rate, channels and bits ("listed 0 with rate
    // 44100 -> c00d36b4", "with 1 channel", "as PCM24").
    const auto rate = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND);
    const auto ch = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_NUM_CHANNELS);
    const auto bits = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE);
    for (const auto& e : output_list_locked()) {
        if (mfconv::get_guid(e, mfguid::MF_MT_SUBTYPE) != sub) continue;
        if (rate != mfconv::get_u32(e, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND)) continue;
        if (ch != mfconv::get_u32(e, mfguid::MF_MT_AUDIO_NUM_CHANNELS)) continue;
        if (bits != mfconv::get_u32(e, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE)) continue;
        return kSOk;
    }
    return kMfEInvalidMediaType;
}

void MfAudioDecoderMft::set_input_locked(std::optional<mfconv::Items> items, const MftAudioStream& stream) {
    // A held input sample stays held across a new input type and a cleared
    // one (MftAudioInputHold::UntilConsumed).
    m_in = std::move(items);
    m_core.set_stream(m_in ? std::optional<MftAudioStream>(stream) : std::nullopt);
}

void MfAudioDecoderMft::set_output_locked(std::optional<mfconv::Items> items) {
    m_out = std::move(items);
    if (!m_out) {
        m_core.set_format(std::nullopt);
        return;
    }
    MftAudioFormat f;
    const auto sub = mfconv::get_guid(*m_out, mfguid::MF_MT_SUBTYPE);
    const u32 bits = mfconv::get_u32(*m_out, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE).value_or(0);
    f.sample = sub && *sub == MFAudioFormat_Float ? vitreo::media::SampleFormat::Float32
               : bits == 8                       ? vitreo::media::SampleFormat::Pcm8
                                                 : vitreo::media::SampleFormat::Pcm16;
    f.rate = mfconv::get_u32(*m_out, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND).value_or(0);
    f.channels = static_cast<u16>(mfconv::get_u32(*m_out, mfguid::MF_MT_AUDIO_NUM_CHANNELS).value_or(0));
    f.block = f.channels * (f.sample == vitreo::media::SampleFormat::Float32 ? 4u : f.sample == vitreo::media::SampleFormat::Pcm16 ? 2u : 1u);
    m_core.set_format(f);
}

u32 MfAudioDecoderMft::output_block_locked() const {
    if (!m_out) return 0;
    const u32 ch = mfconv::get_u32(*m_out, mfguid::MF_MT_AUDIO_NUM_CHANNELS).value_or(0);
    const u32 bits = mfconv::get_u32(*m_out, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE).value_or(0);
    return ch * bits / 8;
}

u32 MfAudioDecoderMft::publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out) {
    auto obj = std::make_shared<MfMediaTypeObject>(rt());
    // One SetItem per attribute, so the store keeps its enumeration order
    // (Data1, mf_attribute_store: "AAC in 0 ..." rows list in that order).
    for (const auto& it : items) obj->attrs.set(m, it);
    return m_mgr.publish(m, obj, MfIface::MediaType, out);
}

u32 MfAudioDecoderMft::get_available_type(Marshaler& m, bool input, u32 index, GuestAddr out) {
    mfconv::Items t;
    if (input) {
        // "<C> input types -> c00d36b9 count=N [...]" and the "<C> in N" items.
        switch (m_profile.family) {
            case MftAudioFamily::Aac: {
                // [AAC payload 0, RAW_AAC1, AAC payload 1, AAC payload 3, ADTS];
                // 6 channels at 48 kHz, 32 bits, "MF_MT_USER_DATA -> blob len=12".
                if (index >= 5) return kMfENoMoreTypes;
                const MfGuid sub = index == 1 ? kRawAac1 : index == 4 ? MFAudioFormat_ADTS : MFAudioFormat_AAC;
                mfconv::put_u32(t, mfguid::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 1152000);
                mfconv::put_u32(t, mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT, 24);
                mfconv::put_u32(t, mfguid::MF_MT_AUDIO_NUM_CHANNELS, 6);
                mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                mfconv::put_u32(t, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
                mfconv::put_u32(t, mfguid::MF_MT_AUDIO_PREFER_WAVEFORMATEX, 1);
                mfconv::put_u32(t, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
                mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, sub);
                if (sub == MFAudioFormat_AAC) {
                    const u32 payload = index == 0 ? 0 : index == 2 ? 1 : 3;
                    mfconv::put_u32(t, mfguid::MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0);
                    std::vector<u8> ud(kHeaacWaveInfoTail, 0);
                    ud[0] = static_cast<u8>(payload);  // HEAACWAVEINFO.wPayloadType
                    mfconv::put_blob(t, mfguid::MF_MT_USER_DATA, std::move(ud));
                    mfconv::put_u32(t, mfguid::MF_MT_AAC_PAYLOAD_TYPE, payload);
                }
                break;
            }
            case MftAudioFamily::Mp3:
                // "MP3 in 0 count -> 3": major, ALL_SAMPLES_INDEPENDENT 1, subtype.
                if (index >= 1) return kMfENoMoreTypes;
                mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                mfconv::put_u32(t, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
                mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, MFAudioFormat_MP3);
                break;
            case MftAudioFamily::Mpeg:
                // "MPEG in 0 count -> 3": MF_MT_COMPRESSED 1, major, subtype.
                if (index >= 1) return kMfENoMoreTypes;
                mfconv::put_u32(t, MF_MT_COMPRESSED, 1);
                mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, MFAudioFormat_MPEG);
                break;
        }
    } else {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_in) return kMfETransformTypeNotSet;  // "MPEG GetOutputAvailableType(0,0) before input -> c00d6d60"
        auto list = output_list_locked();
        if (index >= list.size()) return kMfENoMoreTypes;  // "after input output available 2 -> c00d36b9"
        t = std::move(list[index]);
    }
    return publish_type(m, t, out);
}

u32 MfAudioDecoderMft::get_current_type(Marshaler& m, bool input, GuestAddr out) {
    mfconv::Items t;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        const auto& cur = input ? m_in : m_out;
        if (!cur) return kMfETransformTypeNotSet;  // "IMFTransform GetInputCurrentType after DMO CLEAR -> c00d6d60"
        t = *cur;  // as set ("AAC input current count -> 7", the seven items given)
    }
    return publish_type(m, t, out);
}

u32 MfAudioDecoderMft::set_type(Marshaler& m, bool input, GuestAddr type, u32 flags) {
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
            // (the DMO face: "GetOutputCurrentType after input CLEAR -> 00000000").
            if (!test) set_input_locked(std::nullopt, {});
            return kSOk;
        }
        MftAudioStream s;
        const u32 hr = validate_input(*items, &s);
        if (hr != kSOk || test) return hr;  // TEST_ONLY changes nothing
        set_input_locked(std::move(items), s);
        return kSOk;
    }
    if (!m_in) return kMfETransformTypeNotSet;
    if (!items) {
        if (!test) set_output_locked(std::nullopt);
        return kSOk;
    }
    const u32 hr = validate_output_locked(*items);
    if (hr != kSOk || test) return hr;
    set_output_locked(std::move(items));
    return kSOk;
}

// ---- stream info, status, attributes ----------------------------------------------

u32 MfAudioDecoderMft::get_input_stream_info(Marshaler&, MftInputStreamInfo& out) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (m_profile.stream_info_needs_types && (!m_in || !m_out)) return kMfETransformTypeNotSet;
    out.flags = m_profile.input_info_flags;
    out.alignment = m_profile.input_info_alignment;
    return kSOk;
}

u32 MfAudioDecoderMft::get_output_stream_info(Marshaler&, MftOutputStreamInfo& out) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (m_profile.stream_info_needs_types && (!m_in || !m_out)) return kMfETransformTypeNotSet;
    out.flags = m_profile.output_info_flags;
    out.alignment = m_profile.output_info_alignment;
    // AAC: 49152 in every state; MP3 / MPEG: one MPEG-1 frame (1152 sample
    // frames) of the output type ("size=9216" at Float stereo, 0 before it).
    out.size = m_profile.output_info_fixed_size ? m_profile.output_info_fixed_size : 1152u * output_block_locked();
    return kSOk;
}

u32 MfAudioDecoderMft::get_attributes(Marshaler& m, GuestAddr out) {
    if (!m_profile.has_attributes) return kENotImpl;  // "MP3 GetAttributes -> 80004001"
    auto self = rt().table.find(m.arg_ptr(0));
    if (!self) return kEPointer;
    const GuestAddr cell = rt().table.cell_for(m, self->object, MfIface::Attributes);
    if (cell == 0) return kEOutOfMemory;
    (void)rt().table.add_ref(cell);
    (void)m.write_ptr(out, cell);
    return kSOk;
}

u32 MfAudioDecoderMft::get_output_stream_attributes(Marshaler&, GuestAddr) {
    return kENotImpl;  // "<C> GetOutputStreamAttributes(0) count -> 80004001 0"
}

u32 MfAudioDecoderMft::get_input_status(Marshaler& m, GuestAddr flags) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (m_profile.input_status_needs_type && !m_in) return kMfETransformTypeNotSet;  // "AAC unconfigured GetInputStatus -> c00d6d60"
    // ACCEPT_DATA unless an output is waiting to be pulled (ProcessInput's
    // MF_E_NOTACCEPTING: "accepted without pulling until NOTACCEPTING=1").
    (void)m.write_u32(flags, refusing_input_locked() ? 0u : kMftInputStatusAcceptData);
    return kSOk;
}

u32 MfAudioDecoderMft::get_output_status(Marshaler& m, GuestAddr flags) {
    if (!m_profile.output_status_supported) return kENotImpl;  // "MP3 * GetOutputStatus -> 80004001 0"
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_in || !m_out) return kMfETransformTypeNotSet;  // "AAC input-only GetOutputStatus -> c00d6d60 0"
    // AAC: exactly while a sample is held ("AAC status walk ProcessInput AU
    // 0 -> 00000000 GetOutputStatus -> 00000000 flags=0x1" although that pull
    // finds nothing, "COMMAND_DRAIN -> ... flags=0x0" although it finds one);
    // MPEG: while an output can be taken ("MPEG refs GetOutputStatus with AU
    // 1 held -> 00000000 flags=0x1", "after the pull -> ... flags=0x0").
    const bool ready = m_profile.refuses_only_while_held ? m_held.has_value() : m_core.output_ready();
    (void)m.write_u32(flags, ready ? kMftOutputStatusSampleReady : 0u);
    return kSOk;
}

u32 MfAudioDecoderMft::set_output_bounds(i64, i64) {
    return kENotImpl;  // "<C> * SetOutputBounds(0, 1000000) -> 80004001"
}

u32 MfAudioDecoderMft::process_event(Marshaler&, GuestAddr) {
    return kENotImpl;  // Learn IMFTransform::ProcessEvent: an MFT that handles no events
}

// ---- messages ----------------------------------------------------------------------------

u32 MfAudioDecoderMft::process_message(Marshaler& m, u32 message, u64 param) {
    if (message == kMftMessageCommandFlush) {
        std::vector<GuestAddr> held;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            held = drop_held_locked();
            m_core.flush();  // "COMMAND_FLUSH mid-stream -> 00000000", "ProcessOutput right after flush -> c00d6d72"
        }
        release_guest(m, held);  // "COMMAND_FLUSH with AU 2 in -> 00000000 AU 2 refs=1"
        return kSOk;
    }
    std::lock_guard<std::mutex> lock(m_mu);
    switch (message) {
        case kMftMessageCommandDrain:
            if (m_in) m_core.drain();  // "COMMAND_DRAIN mid-stream -> 00000000"; input is still taken while draining
            return kSOk;
        case kMftMessageSetD3DManager:
            // Not Direct3D aware (no MF_SA_D3D_AWARE): NULL is accepted
            // ("SET_D3D_MANAGER, 0 -> 00000000"); a manager is E_NOTIMPL
            // (Learn MFT_MESSAGE_SET_D3D_MANAGER).
            return param == 0 ? kSOk : kENotImpl;
        default:
            // Every other message and undefined values: S_OK, no state change
            // ("<C> <state> ProcessMessage(...) -> 00000000", "NOTIFY_END_OF_STREAM
            // without drain -> 00000000", "after END_OF_STREAM: outputs=0").
            return kSOk;
    }
}

// ---- streaming -------------------------------------------------------------------------------

void MfAudioDecoderMft::log_unsupported_locked(const std::string& why) {
    if (m_unsupported_logged) return;
    m_unsupported_logged = true;
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat!%s: AudioConverterNew %s\n", m_profile.name, why.c_str());
}

bool MfAudioDecoderMft::refusing_input_locked() const {
    // A held sample (AAC: "accepted without pulling until NOTACCEPTING=1
    // end=c00d36b5"; MP3: "ProcessInput AU 2 with AU 1 held -> c00d36b5"),
    // or, except for AAC, an output waiting to be pulled refuses more. Only
    // an output that can be pulled (both types set) refuses input: without
    // an output type ProcessOutput cannot take it.
    if (m_held) return true;
    return !m_profile.refuses_only_while_held && m_in && m_out && m_core.output_ready();
}

u32 MfAudioDecoderMft::process_input(Marshaler& m, GuestAddr sample, u32 flags) {
    (void)flags;  // dwFlags is reserved (Learn: must be zero)
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_profile.needs_input_type_for_input && !m_in) return kMfETransformTypeNotSet;
        if (sample == 0) return m_profile.null_input_sample_hr;
        if (refusing_input_locked()) return kMfENotAccepting;
    }
    MftInputSample in;
    const u32 rhr = mft_read_input_sample(rt(), m, sample, in);  // guest calls, no lock held
    if (rhr != kSOk) return rhr;
    if (in.buffer_count == 0) return m_profile.input_no_buffers_hr;
    add_ref_guest(m, sample);  // "<C> refs ProcessInput AU 0 -> 00000000 sample refs=2"
    GuestAddr release = 0;
    u32 hr = kSOk;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (refusing_input_locked()) {
            release = sample;  // another thread's input got in first
            hr = kMfENotAccepting;
        } else if (m_profile.input_hold == MftAudioInputHold::UntilConsumed) {
            // Held even before any input type (MP3: "more ProcessInput before
            // any type -> 00000000 refs=2", "after configure: refs=2"), and
            // taken by the first ProcessOutput that can decode it.
            m_held = HeldInput{std::move(in.bytes), in.time, in.discontinuity, sample};
        } else {
            // UntilExhausted: the previous sample is let go ("ProcessInput AU
            // 1 -> 00000000 AU 0 refs=1").
            m_core.push(in.bytes, in.time, in.discontinuity);
            release = m_kept;
            m_kept = sample;
        }
    }
    release_guest(m, release);
    return hr;
}

/// The ProcessOutput that ends a drain: the AAC decoder reports
/// MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE in the stream's dwStatus (mf_m5_fix_probe
/// "AAC Float cbSize out -> c00d6d72 status=0x300" after COMMAND_DRAIN; the
/// NEED_MORE_INPUT of an ordinary pull "status=0x0").
void MfAudioDecoderMft::end_of_drain(Marshaler& m, MftOutputBuffer& b, bool drain_ended) {
    if (!drain_ended || !m_profile.drain_end_no_sample) return;
    b.status = kMftOutputDataBufferNoSample;
    b.events = 0;
    write_output_buffer(m, b);
}

u32 MfAudioDecoderMft::process_output(Marshaler& m, u32 flags, MftOutputBuffer& b, GuestAddr status) {
    (void)flags;  // DISCARD_WHEN_NO_BUFFER: a NULL sample is refused either way; REGENERATE: no last output kept
    if (status == 0) return kEPointer;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_profile.needs_types_for_output && (!m_in || !m_out)) return kMfETransformTypeNotSet;
    }
    MftOutputTarget target;
    bool opened = false;
    bool drain_ended = false;
    auto close = [&] {
        if (opened) target.close(m);
        opened = false;
    };
    if (m_profile.no_buffer_checked_first && b.sample != 0) {
        // MP3: Windows faults on a sample without a buffer; Vitreo refuses it
        // before looking for output (design deviation).
        const u32 hr = MftOutputTarget::open(rt(), m, b.sample, target);
        if (hr != kSOk) return hr;
        opened = true;
        if (!target.has_buffer()) {
            close();
            return kEInvalidArg;
        }
    }
    {
        GuestAddr exhausted = 0;
        bool due = false;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            if (m_in && m_out && m_held && !m_profile.refuses_only_while_held) {
                // MP3: the held sample is taken before readiness is decided, so
                // a sample that completes no frame is NEED_MORE_INPUT even with
                // a NULL output sample ("MP3 configured ProcessOutput (NULL
                // sample) -> c00d6d72"); AAC refuses a NULL sample while it
                // holds one ("AAC configured ProcessOutput (NULL sample) ->
                // 80070057").
                m_core.push(m_held->bytes, m_held->time, m_held->discontinuity);
                exhausted = m_held->ref;
                m_held.reset();
            }
            due = m_in && m_out && (m_held || m_core.output_ready());
            if (!due) {
                if (m_core.draining()) {
                    m_core.end_drain();  // "drain end -> c00d6d72"
                    drain_ended = true;
                }
                // UntilExhausted: nothing is left of the kept sample ("4 AUs
                // pull 4 -> c00d6d72 refs=1"); an UntilConsumed sample stays
                // held until both types are set.
                if (m_in && m_out && !exhausted) std::swap(exhausted, m_kept);
            }
        }
        release_guest(m, exhausted);
        if (!due) {
            close();
            end_of_drain(m, b, drain_ended);
            return kMfETransformNeedMoreInput;
        }
    }
    // An output is due: a NULL sample or a sample without a buffer is
    // refused and the output kept ("AAC configured ProcessOutput (NULL
    // sample) -> 80070057").
    if (b.sample == 0) return kEInvalidArg;
    if (!opened) {
        const u32 hr = MftOutputTarget::open(rt(), m, b.sample, target);
        if (hr != kSOk) return hr;
        opened = true;
    }
    if (!target.has_buffer()) {
        close();
        return kEInvalidArg;
    }
    MftAudioOutput out;
    GuestAddr consumed = 0;  // released with m_mu released, whatever the outcome
    u32 early = kSOk;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_held) {
            // "<C> refs ProcessOutput after AU 0 -> c00d6d72 AU 0 refs=1".
            m_core.push(m_held->bytes, m_held->time, m_held->discontinuity);
            consumed = m_held->ref;
            m_held.reset();
        }
        std::string why;
        switch (m_core.take(target.max_length(), false, out, why)) {
            case MftAudioCore::Take::Ok:
                break;
            case MftAudioCore::Take::NeedMoreInput:
                if (m_core.draining()) {
                    m_core.end_drain();
                    drain_ended = true;
                }
                if (!consumed) std::swap(consumed, m_kept);
                early = kMfETransformNeedMoreInput;
                break;
            case MftAudioCore::Take::TooSmall:
                early = kMfEBufferTooSmall;
                break;
            case MftAudioCore::Take::DecoderFailed:
                log_unsupported_locked(why);
                early = kEFail;
                break;
        }
    }
    release_guest(m, consumed);
    if (early != kSOk) {
        close();
        if (early == kMfETransformNeedMoreInput) end_of_drain(m, b, drain_ended);
        return early;
    }
    GuestAddr data = 0;
    i32 pitch = 0;
    u32 hr = target.lock(m, data, pitch);
    if (hr == kSOk) {
        if (!out.pcm.empty() && m.memory().write_bytes(data, out.pcm.data(), out.pcm.size()).is_err()) hr = kEPointer;
        const u32 uhr = target.unlock(m, hr == kSOk ? static_cast<u32>(out.pcm.size()) : 0);
        if (hr == kSOk) hr = uhr;
    }
    if (hr == kSOk) hr = target.set_time(m, out.time, out.duration);
    if (hr == kSOk && out.discontinuity) hr = target.set_u32_attribute(m, MFSampleExtension_Discontinuity, *out.discontinuity);
    close();
    if (hr != kSOk) {
        std::lock_guard<std::mutex> lock(m_mu);
        m_core.undo_take();
        return hr;
    }
    b.status = out.incomplete ? kMftOutputDataBufferIncomplete : 0u;
    b.events = 0;
    write_output_buffer(m, b);
    (void)m.write_u32(status, 0);
    return kSOk;
}

}  // namespace vitreo::winapi::mft
