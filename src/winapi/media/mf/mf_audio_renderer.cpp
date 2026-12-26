// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mf/mf_audio_renderer.hpp"
#include "winapi/core/guest_text.hpp"

#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mf_export_args.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <string>

namespace vitreo::winapi::inline mf {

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
// AudioCategory_VoiceTyping (audiosessiontypes.h), the last AUDIO_STREAM_CATEGORY.
constexpr u32 kLastStreamCategory = 14;
// ERole (mmdeviceapi.h): eConsole 0, eMultimedia 1, eCommunications 2.
constexpr u32 kLastRole = 2;
// The SAR's request depth (recorded "events after NotifyPreroll: requests=2").
constexpr u32 kRequestDepth = 2;
// How far ahead of the clock samples are handed to the voice (100 ns).
constexpr i64 kRenderLead = 2000000;
// The recorded rate range once a clock is set ("sar clocked rate forward
// ... slowest 0.125 fastest 8.000", reverse the same negated).
constexpr float kSlowestRate = 0.125f, kFastestRate = 8.0f;
// MFCLOCK_STATE (mfidl.h).
constexpr u32 kClockInvalid = 0, kClockRunning = 1, kClockStopped = 2, kClockPaused = 3;
// IMFSample ConvertToContiguousBuffer 41; IMFMediaBuffer Lock 3, Unlock 4;
// IMFPresentationClock AddClockStateSink 11, RemoveClockStateSink 12.
constexpr u32 kToContiguous = 41, kLock = 3, kUnlock = 4, kAddClockStateSink = 11, kRemoveClockStateSink = 12;
// The MEExtendedType the SAR posts at SetPresentationClock, its value the
// endpoint id (recorded "sar MEExtendedType: GetExtendedType 00000000
// {02e7187d-0087-437e-a27f-cf5adccd3112} value vt=31 the default endpoint id").
constexpr MfGuid kSarEndpointExtendedType =
    mf_guid(0x02e7187d, 0x0087, 0x437e, 0xa2, 0x7f, 0xcf, 0x5a, 0xdc, 0xcd, 0x31, 0x12);
// The SAR activate's class id (IPersist::GetClassID), recorded on
// winoracle-gpu: "ids SAR activate GetClassID -> 00000000
// {d23e6476-b104-4707-81cb-e1ca19a07016}"; the session writes it as the
// output node's MF_TOPONODE_TRANSFORM_OBJECTID.
constexpr MfGuid kSarActivateClassId =
    mf_guid(0xd23e6476, 0xb104, 0x4707, 0x81, 0xcb, 0xe1, 0xca, 0x19, 0xa0, 0x70, 0x16);
// MFAudioFormat_Float_SpatialObjects (mfapi.h).
constexpr MfGuid kFloatSpatialObjects =
    mf_guid(0xfa39cd94, 0xbc64, 0x4ab1, 0x9b, 0x71, 0xdc, 0xd0, 0x9d, 0x5a, 0x7e, 0x7a);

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

u32 float_bits(float f) {
    u32 b = 0;
    std::memcpy(&b, &f, 4);
    return b;
}

void log_once(std::atomic<bool>& flag, const char* text) {
    if (!flag.exchange(true)) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mf!MFCreateAudioRenderer: %s\n", text);
}

const MfAttributeStore::Item* find(const std::vector<MfAttributeStore::Item>& items, const MfGuid& key) {
    for (const auto& it : items)
        if (it.key == key) return &it;
    return nullptr;
}
std::optional<u32> u32_of(const std::vector<MfAttributeStore::Item>& items, const MfGuid& key) {
    const auto* it = find(items, key);
    if (!it || it->vt != kVtUi4) return std::nullopt;
    return it->u32v;
}
std::optional<MfGuid> guid_of(const std::vector<MfAttributeStore::Item>& items, const MfGuid& key) {
    const auto* it = find(items, key);
    if (!it || it->vt != kVtClsid) return std::nullopt;
    return it->guid;
}

/// The PCM format a media type describes, or nullopt when it is not PCM /
/// IEEE float audio with a rate, channel count and sample size.
std::optional<audio::PcmFormat> pcm_of(const std::vector<MfAttributeStore::Item>& items) {
    const auto major = guid_of(items, MF_MT_MAJOR_TYPE);
    const auto sub = guid_of(items, MF_MT_SUBTYPE);
    if (!major || *major != mfguid::MFMediaType_Audio || !sub) return std::nullopt;
    const bool is_float = *sub == mfguid::MFAudioFormat_Float;
    if (!is_float && *sub != mfguid::MFAudioFormat_PCM) return std::nullopt;
    const auto rate = u32_of(items, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND);
    const auto ch = u32_of(items, mfguid::MF_MT_AUDIO_NUM_CHANNELS);
    const auto bits = u32_of(items, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE);
    if (!rate || !ch || !bits || *ch > 0xFFFF || *bits > 0xFFFF) return std::nullopt;
    audio::PcmFormat f;
    f.sample_rate = *rate;
    f.channels = static_cast<u16>(*ch);
    f.bits_per_sample = static_cast<u16>(*bits);
    f.float_samples = is_float;
    f.channel_mask = u32_of(items, mfguid::MF_MT_AUDIO_CHANNEL_MASK).value_or(0);
    if (!f.valid_stream()) return std::nullopt;
    return f;
}

MfGuid random_guid() {
    std::random_device rd;
    MfGuid g{};
    u8* b = reinterpret_cast<u8*>(&g);
    for (usize i = 0; i < sizeof g; ++i) b[i] = static_cast<u8>(rd());
    // RFC 4122 version 4, as CoCreateGuid makes.
    b[7] = static_cast<u8>((b[7] & 0x0F) | 0x40);
    b[8] = static_cast<u8>((b[8] & 0x3F) | 0x80);
    return g;
}

/// A policy string names at most a 32K-character path.
constexpr guest_text::U16zLimits kPolicyText{32768, guest_text::OnFault::Truncate, guest_text::OnCap::Truncate};

/// A CoTaskMem copy of @p s (one reference for the caller), or 0.
GuestAddr task_string(MfRuntime& rt, Marshaler& m, const std::u16string& s) {
    const u64 bytes = (s.size() + 1) * 2;
    const GuestAddr at = rt.task_alloc(bytes);
    if (at == 0) return 0;
    std::vector<u8> b(bytes, 0);
    if (!s.empty()) std::memcpy(b.data(), s.data(), s.size() * 2);
    if (m.memory().write_bytes(at, b.data(), b.size()).is_err()) {
        rt.task_free(at);
        return 0;
    }
    return at;
}

} // namespace

/// One audio session of the process (Learn "Selecting the Audio Session":
/// SARs with the same MF_AUDIO_RENDERER_ATTRIBUTE_SESSION_ID share it; its
/// master volume and mute are IMFSimpleAudioVolume's, its display name /
/// icon / grouping IMFAudioPolicy's). CROSSPROCESS would share it with
/// other processes; a capsule's guest is the only process that has SARs, so
/// the process session is the whole session.
struct MfAudioSessionState {
    std::mutex mu;
    float master{1.0f};
    u32 mute{0};
    /// Recorded "sar policy GetGroupingParam default": a GUID of its own,
    /// different in each process.
    MfGuid grouping{random_guid()};
    std::u16string display, icon;
    std::vector<std::weak_ptr<MfAudioStreamSinkObject>> members;

    void notify_members() {
        std::vector<std::shared_ptr<MfAudioStreamSinkObject>> live;
        {
            std::lock_guard<std::mutex> lock(mu);
            for (auto& w : members)
                if (auto s = w.lock()) live.push_back(std::move(s));
        }
        for (auto& s : live) s->apply_gains();
    }

    static std::shared_ptr<MfAudioSessionState> join(const MfRuntime& rt, const MfGuid& id) {
        static std::mutex reg_mu;
        static std::map<std::pair<const MfRuntime*, std::string>, std::weak_ptr<MfAudioSessionState>> reg;
        std::lock_guard<std::mutex> lock(reg_mu);
        const auto key = std::make_pair(&rt, std::string(reinterpret_cast<const char*>(&id), sizeof id));
        if (auto s = reg[key].lock()) return s;
        auto s = std::make_shared<MfAudioSessionState>();
        reg[key] = s;
        return s;
    }
};

namespace {

/// IMFAudioPolicy (MR_AUDIO_POLICY_SERVICE) over the renderer's session.
class MfAudioPolicyObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::AudioVolume;
    MfAudioPolicyObject(MfRuntime& rt, std::shared_ptr<MfAudioSessionState> s) : m_rt(rt), m_s(std::move(s)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        if (iid == IID_IMFAudioPolicy) return MfIface::AudioPolicy;
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        if (iface != MfIface::AudioPolicy) return E_NOTIMPL_HR;
        const GuestAddr p = m.arg_ptr(1);
        switch (slot) {
            case 3: {  // SetGroupingParam(REFGUID)
                MfGuid g{};
                if (!MfAttributeStore::read_guid(m, p, g)) return E_POINTER_HR;
                std::lock_guard<std::mutex> lock(m_s->mu);
                m_s->grouping = g;
                return S_OK_HR;
            }
            case 4: {  // GetGroupingParam(GUID*)
                if (p == 0) return E_POINTER_HR;
                MfGuid g{};
                {
                    std::lock_guard<std::mutex> lock(m_s->mu);
                    g = m_s->grouping;
                }
                return MfAttributeStore::write_guid(m, p, g) ? S_OK_HR : E_POINTER_HR;
            }
            case 5:    // SetDisplayName(LPCWSTR)
            case 7: {  // SetIconPath(LPCWSTR)
                if (p == 0) return E_POINTER_HR;
                std::u16string s = guest_text::read_u16z(m.memory(), p, kPolicyText).value_or(u"");
                std::lock_guard<std::mutex> lock(m_s->mu);
                (slot == 5 ? m_s->display : m_s->icon) = std::move(s);
                return S_OK_HR;
            }
            case 6:    // GetDisplayName(LPWSTR*)
            case 8: {  // GetIconPath(LPWSTR*); recorded defaults "empty"
                if (p == 0) return E_POINTER_HR;
                std::u16string s;
                {
                    std::lock_guard<std::mutex> lock(m_s->mu);
                    s = slot == 6 ? m_s->display : m_s->icon;
                }
                const GuestAddr at = task_string(m_rt, m, s);
                if (at == 0) {
                    (void)m.write_ptr(p, 0);
                    return E_OUTOFMEMORY_HR;
                }
                return m.write_ptr(p, at).is_ok() ? S_OK_HR : E_POINTER_HR;
            }
            default: return E_NOTIMPL_HR;
        }
    }

private:
    MfRuntime& m_rt;
    std::shared_ptr<MfAudioSessionState> m_s;
};

} // namespace

// ---------------------------------------------------------------------------
// Stream sink
// ---------------------------------------------------------------------------

MfAudioStreamSinkObject::MfAudioStreamSinkObject(MfPlatManager& mgr, Policy p, MfPlatServices::AudioEndpoint ep,
                                                 u32 flags, std::shared_ptr<MfAudioSessionState> session)
    : MfStreamSinkBase(mgr, 0, p), m_ep(std::move(ep)), m_flags(flags), m_session(std::move(session)) {}

MfAudioStreamSinkObject::~MfAudioStreamSinkObject() { stop_engine(); }

std::optional<MfIface> MfAudioStreamSinkObject::query(const MfGuid& iid) const {
    // Recorded "sar QI yes: ... stream.IID_IMFSimpleAudioVolume,
    // stream.IID_IMFAudioStreamVolume" (no IMFAudioPolicy on any object).
    if (iid == IID_IMFSimpleAudioVolume) return MfIface::SimpleAudioVolume;
    if (iid == IID_IMFAudioStreamVolume) return MfIface::AudioStreamVolume;
    return MfStreamSinkBase::query(iid);
}

u64 MfAudioStreamSinkObject::call(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::SimpleAudioVolume: return call_simple_volume(slot, m);
        case MfIface::AudioStreamVolume: return call_stream_volume(slot, m);
        default: return MfStreamSinkBase::call(iface, slot, m);
    }
}

u32 MfAudioStreamSinkObject::get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out) {
    if (out != 0) (void)m.write_ptr(out, 0);
    if (is_shut_down()) return kMF_E_STREAMSINK_REMOVED;
    // Recorded "sar stream MFGetService(...)" rows: the volume services
    // answer this object's own interfaces ("same"), any other interface
    // E_NOINTERFACE; the policy service only IMFAudioPolicy, and only once
    // the renderer runs (MF_E_NOT_INITIALIZED before); rate control is the
    // media sink's (E_NOINTERFACE here); every other service
    // MF_E_UNSUPPORTED_SERVICE.
    MfIface want{};
    if (svc == MR_POLICY_VOLUME_SERVICE) {
        if (iid != IID_IMFSimpleAudioVolume) return E_NOINTERFACE_HR;
        want = MfIface::SimpleAudioVolume;
    } else if (svc == MR_STREAM_VOLUME_SERVICE) {
        if (iid != IID_IMFAudioStreamVolume) return E_NOINTERFACE_HR;
        want = MfIface::AudioStreamVolume;
    } else if (svc == MR_AUDIO_POLICY_SERVICE) {
        if (iid != IID_IMFAudioPolicy) return kMF_E_UNSUPPORTED_SERVICE;
        if (!has_voice()) return kMF_E_NOT_INITIALIZED;
        if (out == 0) return E_POINTER_HR;
        const GuestAddr cell =
            m_rt.table.create(m, std::make_shared<MfAudioPolicyObject>(m_rt, m_session), MfIface::AudioPolicy);
        if (cell == 0) return E_OUTOFMEMORY_HR;
        return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
    } else if (svc == MF_RATE_CONTROL_SERVICE) {
        return E_NOINTERFACE_HR;
    } else {
        return kMF_E_UNSUPPORTED_SERVICE;
    }
    if (out == 0) return E_POINTER_HR;
    const GuestAddr cell = m_rt.table.cell_for(m, shared_from_this(), want);
    if (cell == 0) return E_OUTOFMEMORY_HR;
    m_rt.add_ref(m, cell);  // IMFGetService::GetService hands out a reference
    return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
}

u64 MfAudioStreamSinkObject::call_simple_volume(u32 slot, Marshaler& m) {
    if (is_shut_down()) return kMF_E_STREAMSINK_REMOVED;
    // Recorded "sar untyped / typed SetMasterVolume(1.50 / -0.10) -> 00000000
    // get -> 1.500 / -0.100" and "SetMute(2) ... GetMute after 2 -> 2": the
    // values are stored as given (the gains clamp them).
    switch (slot) {
        case 3: {  // SetMasterVolume(float)
            const float v = m.arg_f32(1);
            {
                std::lock_guard<std::mutex> lock(m_session->mu);
                m_session->master = v;
            }
            m_session->notify_members();
            return S_OK_HR;
        }
        case 4: {  // GetMasterVolume(float*)
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            std::lock_guard<std::mutex> lock(m_session->mu);
            return m.write_u32(p, float_bits(m_session->master)).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 5: {  // SetMute(BOOL)
            {
                std::lock_guard<std::mutex> lock(m_session->mu);
                m_session->mute = static_cast<u32>(m.arg(1));
            }
            m_session->notify_members();
            return S_OK_HR;
        }
        case 6: {  // GetMute(BOOL*)
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            std::lock_guard<std::mutex> lock(m_session->mu);
            return m.write_u32(p, m_session->mute).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        default: return E_NOTIMPL_HR;
    }
}

u32 MfAudioStreamSinkObject::stream_channels() const {
    // Recorded "sar untyped / typed GetChannelCount -> 0" before the clock
    // starts the renderer and "sar running GetChannelCount -> 8" (a stereo
    // stream into the 8-channel endpoint): the endpoint's channels.
    return has_voice() ? m_ep.mix.channels : 0;
}

u64 MfAudioStreamSinkObject::call_stream_volume(u32 slot, Marshaler& m) {
    if (is_shut_down()) return kMF_E_STREAMSINK_REMOVED;
    const u32 n = stream_channels();
    const auto in_range = [](float v) { return v >= 0.0f && v <= 1.0f; };  // Learn: 0.0 .. 1.0
    switch (slot) {
        case 3: {  // GetChannelCount(UINT32*)
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            return m.write_u32(p, n).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 4: {  // SetChannelVolume(UINT32, const float)
            const u32 i = static_cast<u32>(m.arg(1));
            const float v = m.arg_f32(2);
            if (i >= n || !in_range(v)) return E_INVALIDARG_HR;
            {
                std::lock_guard<std::mutex> lock(m_audio_mutex);
                if (i < m_channel_volumes.size()) m_channel_volumes[i] = v;
                apply_gains_locked();
            }
            return S_OK_HR;
        }
        case 5: {  // GetChannelVolume(UINT32, float*)
            const u32 i = static_cast<u32>(m.arg(1));
            const GuestAddr p = m.arg_ptr(2);
            if (p == 0) return E_POINTER_HR;
            float v = 0.0f;  // recorded "GetChannelVolume(0) -> 80070057 0.000": written on failure too
            if (i < n) {
                std::lock_guard<std::mutex> lock(m_audio_mutex);
                v = i < m_channel_volumes.size() ? m_channel_volumes[i] : 1.0f;
            }
            if (m.write_u32(p, float_bits(v)).is_err()) return E_POINTER_HR;
            return i < n ? S_OK_HR : E_INVALIDARG_HR;
        }
        case 6: {  // SetAllVolumes(UINT32, const float*)
            const u32 count = static_cast<u32>(m.arg(1));
            const GuestAddr p = m.arg_ptr(2);
            // Recorded "SetAllVolumes(count) -> 0", "(count+1) -> 80070057".
            if (count != n) return E_INVALIDARG_HR;
            if (count == 0) return S_OK_HR;
            if (p == 0) return E_POINTER_HR;
            std::vector<float> v(count);
            for (u32 i = 0; i < count; ++i) {
                const auto bits = m.read_u32(p + i * 4);
                if (bits.is_err()) return E_POINTER_HR;
                const u32 raw = bits.value();
                std::memcpy(&v[i], &raw, 4);
                if (!in_range(v[i])) return E_INVALIDARG_HR;
            }
            std::lock_guard<std::mutex> lock(m_audio_mutex);
            m_channel_volumes = std::move(v);
            apply_gains_locked();
            return S_OK_HR;
        }
        case 7: {  // GetAllVolumes(UINT32, float*)
            const u32 count = static_cast<u32>(m.arg(1));
            const GuestAddr p = m.arg_ptr(2);
            if (count != n) return E_INVALIDARG_HR;
            if (count == 0) return S_OK_HR;  // recorded "GetAllVolumes(count) -> 0 -9.000" (nothing written)
            if (p == 0) return E_POINTER_HR;
            std::vector<float> v;
            {
                std::lock_guard<std::mutex> lock(m_audio_mutex);
                v = m_channel_volumes;
            }
            v.resize(count, 1.0f);
            for (u32 i = 0; i < count; ++i)
                if (m.write_u32(p + i * 4, float_bits(v[i])).is_err()) return E_POINTER_HR;
            return S_OK_HR;
        }
        default: return E_NOTIMPL_HR;
    }
}

u32 MfAudioStreamSinkObject::supports(Marshaler& m, GuestAddr type) {
    u32 hr = S_OK_HR;
    auto items = m_mgr.types().read_type(m, type, hr);
    if (!items) return failed(hr) ? hr : kMF_E_INVALIDMEDIATYPE;
    // Recorded "sar IsMediaTypeSupported ..." rows: PCM or float at the
    // endpoint's rate only (44100 / 96000 / 22050 / 8000 / 384000 refused);
    // 1 or 2 channels as plain WAVEFORMATEX, more only with a speaker mask
    // ("PCM 16 48000 6 -> c00d36b4", "Float 32 48000 6 ext 5.1 -> 0");
    // major only, no format, AAC, video refused.
    const auto f = pcm_of(*items);
    if (!f || f->sample_rate != m_ep.mix.sample_rate) return kMF_E_INVALIDMEDIATYPE;
    if (f->channels > 2 && f->channel_mask == 0) return kMF_E_INVALIDMEDIATYPE;
    return S_OK_HR;
}

u32 MfAudioStreamSinkObject::accepts_current(Marshaler& m, GuestAddr type) {
    // Recorded "sar SetCurrentMediaType PCM 16 44100 2 / PCM 8 22050 1 /
    // video -> 00000000": any type is taken.
    if ((m_flags & kMF_AUDIO_RENDERER_ATTRIBUTE_FLAGS_DONT_ALLOW_FORMAT_CHANGES) != 0 && has_voice()) {
        static std::atomic<bool> logged{false};
        log_once(logged, "DONT_ALLOW_FORMAT_CHANGES type change while playing (unrecorded): MF_E_INVALIDREQUEST");
        return kMF_E_INVALIDREQUEST;
    }
    // The renderer's audio stream is made for a type the endpoint plays and
    // dropped for one it cannot: recorded == SAR session "ready
    // GetChannelCount -> 2", "ready MR_AUDIO_POLICY_SERVICE -> 0" and the
    // rates once the loader set the endpoint's own format, before any clock;
    // == SAR "typed GetChannelCount -> 0" after "SetCurrentMediaType video".
    std::optional<audio::PcmFormat> f;
    if (supports(m, type) == S_OK_HR) {
        u32 hr = S_OK_HR;
        if (auto items = m_mgr.types().read_type(m, type, hr)) f = pcm_of(*items);
    }
    make_voice_for(m, f);
    return S_OK_HR;
}

bool MfAudioStreamSinkObject::has_voice() const {
    std::lock_guard<std::mutex> lock(m_audio_mutex);
    return m_voice != nullptr;
}

audio::IAudioPushVoice* MfAudioStreamSinkObject::voice() const {
    std::lock_guard<std::mutex> lock(m_audio_mutex);
    return m_voice.get();
}

void MfAudioStreamSinkObject::apply_gains() {
    std::lock_guard<std::mutex> lock(m_audio_mutex);
    apply_gains_locked();
}

void MfAudioStreamSinkObject::apply_gains_locked() {
    if (!m_voice) return;
    float master = 1.0f;
    u32 mute = 0;
    {
        std::lock_guard<std::mutex> lock(m_session->mu);
        master = m_session->master;
        mute = m_session->mute;
    }
    // Learn "Controlling Volume Levels": each channel's level is the product
    // of the master volume and the channel volume. Stream channel i plays on
    // the endpoint's i-th speaker (the stream's mask is a prefix of the
    // endpoint's in the standard SPEAKER_* order).
    master = std::clamp(std::isnan(master) ? 0.0f : master, 0.0f, 1.0f);
    std::vector<float> g(m_format.channels, 0.0f);
    for (u32 c = 0; c < m_format.channels; ++c) {
        const float ch = c < m_channel_volumes.size() ? m_channel_volumes[c] : 1.0f;
        g[c] = mute != 0 ? 0.0f : master * ch;
    }
    m_voice->set_channel_gains(g.data(), static_cast<u32>(g.size()));
}

void MfAudioStreamSinkObject::make_voice(Marshaler& m) {
    GuestAddr cur = 0;
    if (failed(current_type(m, cur)) || cur == 0) {
        // No type: nothing to play (the session sets one before it starts).
        return;
    }
    u32 hr = S_OK_HR;
    auto items = m_mgr.types().read_type(m, cur, hr);
    (void)m_rt.release(m, cur);
    const auto f = items ? pcm_of(*items) : std::nullopt;
    if (!f) {
        post(m, kMEError, kMF_E_INVALIDMEDIATYPE);
        return;
    }
    make_voice_for(m, f);
    if (!has_voice()) post(m, kMEError, kMF_E_NO_AUDIO_PLAYBACK_DEVICE);
}

void MfAudioStreamSinkObject::make_voice_for(Marshaler& m, const std::optional<audio::PcmFormat>& f) {
    (void)m;
    {
        std::lock_guard<std::mutex> lock(m_audio_mutex);
        if (m_voice && f && f->sample_rate == m_format.sample_rate && f->channels == m_format.channels &&
            f->bits_per_sample == m_format.bits_per_sample && f->float_samples == m_format.float_samples)
            return;  // the voice already plays this format
    }
    if (!f) {
        drop_voice();
        return;
    }
    audio::IAudioRenderer* dev = m_rt.services.audio_renderer ? m_rt.services.audio_renderer() : nullptr;
    // An endpoint buffer of one second of the stream (the engine reads it).
    std::unique_ptr<audio::IAudioPushVoice> v = dev ? dev->create_push_voice(*f, f->sample_rate, true) : nullptr;
    stop_engine();
    std::lock_guard<std::mutex> lock(m_audio_mutex);
    m_voice = std::move(v);
    if (!m_voice) return;
    m_format = *f;
    if (m_channel_volumes.size() != m_ep.mix.channels) m_channel_volumes.assign(m_ep.mix.channels, 1.0f);
    m_voice_started = false;
    m_rate_adjusted = false;
    m_ts_base = 0;
    apply_gains_locked();
    if (m_rate != 1.0f && m_rate >= 0.5f && m_rate <= 2.0f) (void)m_voice->set_rate_ratio(m_rate);
}

void MfAudioStreamSinkObject::drop_voice() {
    stop_engine();
    std::lock_guard<std::mutex> lock(m_audio_mutex);
    m_voice.reset();
    m_voice_started = false;
}

void MfAudioStreamSinkObject::start_engine() {
    std::lock_guard<std::mutex> lock(m_audio_mutex);
    if (m_engine.joinable()) return;
    m_engine_stop = false;
    m_engine = std::thread([this] { engine_loop(); });
}

void MfAudioStreamSinkObject::stop_engine() {
    std::thread t;
    {
        std::lock_guard<std::mutex> lock(m_audio_mutex);
        m_engine_stop = true;
        t = std::move(m_engine);
    }
    m_engine_cv.notify_all();
    if (t.joinable()) {
        if (t.get_id() == std::this_thread::get_id()) t.detach();
        else t.join();
    }
}

void MfAudioStreamSinkObject::engine_loop() {
    // The renderer's own engine clock (design decision 5, like the
    // DirectShow audio renderer): one engine pass per 10 ms of host time.
    auto last = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(m_audio_mutex);
    while (!m_engine_stop) {
        m_engine_cv.wait_for(lock, std::chrono::milliseconds(10));
        if (m_engine_stop) break;
        const auto now = std::chrono::steady_clock::now();
        const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count());
        last = now;
        if (m_voice) m_voice->engine_pass(ns);
    }
}

void MfAudioStreamSinkObject::on_clock(Marshaler& m, ClockNote note, i64 system, i64 offset, float rate) {
    (void)system;
    switch (note) {
        case ClockNote::Start:
        case ClockNote::Restart: {
            // Recorded "running GetChannelCount 8", "running
            // MFGetService(MR_AUDIO_POLICY_SERVICE) -> policy": the clock's
            // start makes the renderer's audio stream.
            make_voice(m);
            bool resume = false;
            {
                std::lock_guard<std::mutex> lock(m_audio_mutex);
                const bool current = note == ClockNote::Restart ||
                                     offset == static_cast<i64>(kPRESENTATION_CURRENT_POSITION);
                const u64 played = m_voice ? m_voice->played_frames() : 0;
                if (!current) {
                    m_ts_offset = offset;
                    // A new position: frames queued for the old one are dropped.
                    if (m_voice && m_voice_started && m_running) {
                        m_voice->reset();
                        m_voice_started = false;
                    }
                }
                m_ts_base = m_voice ? m_voice->played_frames() : played;
                m_running = true;
                m_stopped = false;
                resume = m_voice && m_voice_started;
                if (resume) (void)m_voice->start();
            }
            if (resume) {
                start_engine();
                post(m, kMEStreamSinkStarted, S_OK_HR);
            }
            break;
        }
        case ClockNote::Pause: {
            bool paused = false;
            {
                std::lock_guard<std::mutex> lock(m_audio_mutex);
                if (m_voice && m_voice_started && m_format.sample_rate) {
                    const u64 played = m_voice->played_frames();
                    m_ts_offset += static_cast<i64>((played - m_ts_base) * 10000000ull / m_format.sample_rate);
                    m_ts_base = played;
                    m_voice->pause();
                    paused = true;
                }
                m_running = false;
            }
            stop_engine();
            // Recorded "events after pause: none" with nothing played; a
            // playing renderer reports its pause.
            if (paused) post(m, kMEStreamSinkPaused, S_OK_HR);
            break;
        }
        case ClockNote::Stop: {
            stop_engine();
            std::lock_guard<std::mutex> lock(m_audio_mutex);
            if (m_voice) m_voice->reset();
            m_voice_started = false;
            m_running = false;
            m_stopped = true;  // recorded "sar time source stopped: GetState -> 2"
            m_ts_offset = 0;
            m_ts_base = 0;
            m_preroll_left = 0;
            break;
        }
        case ClockNote::Rate: {
            bool reinit = false;
            {
                std::lock_guard<std::mutex> lock(m_audio_mutex);
                // The first rate away from 1 re-opens the audio stream for
                // rate adjustment: recorded == SAR session "SetRate(2.0)" ->
                // "MEExtendedType {02e7187d-...}" (the endpoint again) then
                // "MEStreamSinkFormatInvalidated"; 0.5 and 1.0 after it post
                // nothing.
                if (m_voice && rate != 1.0f && !m_rate_adjusted) {
                    m_rate_adjusted = true;
                    reinit = true;
                }
            }
            if (reinit) {
                MfAttributeStore::Item v;
                v.vt = kVtLpwstr;
                v.str = m_ep.id;
                post_ext(m, kMEExtendedType, kSarEndpointExtendedType, S_OK_HR, v);
                post(m, kMEStreamSinkFormatInvalidated, S_OK_HR);
            }
            std::lock_guard<std::mutex> lock(m_audio_mutex);
            m_rate = rate;
            if (rate != 1.0f) {
                // Learn "Streaming Audio Renderer": "the SAR automatically
                // adjusts the pitch"; the host voice changes speed and pitch
                // together and plays 0.5x .. 2x.
                static std::atomic<bool> pitch{false};
                log_once(pitch, "playback rate other than 1: the pitch follows the rate (Windows keeps it)");
            }
            if (m_voice) {
                if (rate >= 0.5f && rate <= 2.0f) {
                    (void)m_voice->set_rate_ratio(rate);
                } else if (rate != 0.0f) {
                    static std::atomic<bool> range{false};
                    log_once(range, "playback rate outside 0.5x .. 2x: the voice keeps its last rate");
                }
            }
            break;
        }
    }
}

void MfAudioStreamSinkObject::on_sample(Marshaler& m, GuestAddr sample, i64 time) {
    (void)time;
    {
        std::lock_guard<std::mutex> lock(m_audio_mutex);
        if (!m_voice || m_format.block_align() == 0) return;  // no playable type: the sample is consumed
    }
    // The sample's bytes (ConvertToContiguousBuffer, Lock).
    std::vector<u8> bytes;
    Tmp t(m_rt, 32);
    if (!t.at) return;
    (void)m.write_ptr(t.at, 0);
    if (failed(vcall(m_rt, m, sample, kToContiguous, {t.at}))) return;
    const GuestAddr buf = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    if (buf == 0) return;
    (void)m.write_ptr(t.at + 8, 0);
    (void)m.write_u32(t.at + 16, 0);
    if (!failed(vcall(m_rt, m, buf, kLock, {t.at + 8, 0, t.at + 16}))) {
        const GuestAddr data = static_cast<GuestAddr>(m.read_ptr(t.at + 8).value_or(0));
        const u32 size = m.read_u32(t.at + 16).value_or(0);
        bytes.resize(size);
        if (data == 0 || (size != 0 && m.memory().read_bytes(data, bytes.data(), size).is_err())) bytes.clear();
        (void)vcall(m_rt, m, buf, kUnlock, {});
    }
    (void)m_rt.release(m, buf);
    bool started = false;
    bool prerolled = false;
    {
        std::lock_guard<std::mutex> lock(m_audio_mutex);
        if (!m_voice) return;
        const u32 frames = static_cast<u32>(bytes.size() / m_format.block_align());
        if (frames != 0) (void)m_voice->submit(bytes.data(), frames, false);
        if (m_preroll_left != 0 && --m_preroll_left == 0) prerolled = true;
        if (m_running && !m_voice_started) {
            m_voice_started = true;
            m_ts_base = m_voice->played_frames();
            (void)m_voice->start();
            started = true;
        }
    }
    if (prerolled) post(m, kMEStreamSinkPrerolled, S_OK_HR);
    if (started) {
        start_engine();
        post(m, kMEStreamSinkStarted, S_OK_HR);
    }
}

void MfAudioStreamSinkObject::notify_preroll(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_audio_mutex);
        m_preroll_left = kRequestDepth;
    }
    // Recorded "events after NotifyPreroll: requests=2".
    (void)post_requests(m, kRequestDepth);
}

void MfAudioStreamSinkObject::clock_attached(Marshaler& m, bool attached) {
    (void)m;
    std::lock_guard<std::mutex> lock(m_audio_mutex);
    m_clocked = attached;
}

u32 MfAudioStreamSinkObject::time_source_time(i64& clock, i64& system) const {
    system = m_rt.services.now_100ns ? static_cast<i64>(m_rt.services.now_100ns()) : 0;
    std::lock_guard<std::mutex> lock(m_audio_mutex);
    clock = 0;
    // Recorded "GetCorrelatedTime stopped -> c00d36b6" without a clock and
    // "clocked stopped ... -> 00000000 time 0" with one.
    if (!m_clocked) return kMF_E_NOT_INITIALIZED;
    clock = m_ts_offset;
    if (m_running && m_voice && m_voice_started && m_format.sample_rate) {
        const u64 played = m_voice->played_frames();
        if (played > m_ts_base)
            clock += static_cast<i64>((played - m_ts_base) * 10000000ull / m_format.sample_rate);
    }
    return S_OK_HR;
}

u32 MfAudioStreamSinkObject::time_source_state() const {
    std::lock_guard<std::mutex> lock(m_audio_mutex);
    // Recorded GetState 0 before a start, 0 running and 0 paused with
    // nothing played, 2 after a Stop: the state is the audio stream's, which
    // runs once it was given frames.
    if (m_stopped) return kClockStopped;
    if (!m_voice || !m_voice_started) return kClockInvalid;
    return m_running ? kClockRunning : kClockPaused;
}

// ---------------------------------------------------------------------------
// Media sink
// ---------------------------------------------------------------------------

MfAudioRendererObject::MfAudioRendererObject(MfPlatManager& mgr) : m_mgr(mgr), m_rt(mgr.runtime()) {}

std::optional<MfIface> MfAudioRendererObject::query(const MfGuid& iid) const {
    // Recorded "sar QI yes: sink.IID_IMFMediaSink, sink.IID_IMFClockStateSink,
    // sink.{IMFPresentationTimeSource}, sink.IID_IMFGetService,
    // sink.IID_IMFMediaSinkPreroll, sink.IID_IMFRateSupport,
    // sink.IID_IMFMediaEventGenerator", sink.IMarshal (answers_marshal; the
    // stream sink refuses it: "sar QI no: stream.{00000003-...}").
    if (iid == IID_IMFMediaSink) return MfIface::MediaSink;
    if (iid == IID_IMFMediaEventGenerator) return MfIface::MediaEventGenerator;
    if (iid == IID_IMFClockStateSink) return MfIface::ClockStateSink;
    if (iid == IID_IMFPresentationTimeSource || iid == IID_IMFClock) return MfIface::PresentationTimeSource;
    if (iid == IID_IMFGetService) return MfIface::GetService;
    if (iid == IID_IMFMediaSinkPreroll) return MfIface::MediaSinkPreroll;
    if (iid == IID_IMFRateSupport) return MfIface::RateSupport;
    return std::nullopt;
}

namespace {

GuestAddr make_type(MfRuntime& rt, Marshaler& m, const std::vector<std::pair<MfGuid, u32>>& u32s,
                    const MfGuid& subtype) {
    auto t = std::make_shared<MfMediaTypeObject>(rt);
    const GuestAddr cell = rt.table.create(m, t, MfIface::MediaType);
    if (cell == 0) return 0;
    t->attrs.set_guid(m, MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
    t->attrs.set_guid(m, MF_MT_SUBTYPE, subtype);
    for (const auto& [k, v] : u32s) t->attrs.set_u32(m, k, v);
    return cell;
}

} // namespace

u32 MfAudioRendererObject::init(Marshaler& m, GuestAddr self_cell, const MfPlatServices::AudioEndpoint& ep, u32 flags,
                                const MfGuid& session_id) {
    using namespace mfguid;
    m_self = self_cell;
    m_endpoint_id = ep.id;
    MfStreamSinkBase::Policy p;
    p.request_depth = kRequestDepth;
    p.post_started_paused = false;  // recorded "events after start / pause: none" (nothing played)
    p.markers_wait_running = true;  // recorded "PlaceMarker(ENDOFSEGMENT) stopped", "events after marker: none"
    p.start_keeps_credits = true;   // recorded NotifyPreroll requests=2, then "events after start: requests=0"
    p.start_while_running_tops_up = true;  // recorded == SAR session "Start(0.2 s) running" plays to its end
    p.render_lead = kRenderLead;
    p.write_closest_null = false;   // recorded "closest unchanged"
    m_stream = std::make_shared<MfAudioStreamSinkObject>(m_mgr, p, ep, flags,
                                                         MfAudioSessionState::join(m_rt, session_id));
    {
        auto s = MfAudioSessionState::join(m_rt, session_id);
        std::lock_guard<std::mutex> lock(s->mu);
        s->members.push_back(m_stream);
    }
    m_stream_cell = m_rt.table.create(m, m_stream, MfIface::StreamSink);
    if (m_stream_cell == 0) return E_OUTOFMEMORY_HR;
    // Recorded "sar handler type 0..3" from the endpoint's mix format
    // (48000 Hz, 8 channels, mask 0x63F on winoracle-gpu): {rate}, {rate,
    // channels, mask}, the spatial-objects type, the full mix format.
    // Vitreo's endpoint has no spatial audio (no ISpatialAudioClient), so
    // the Float_SpatialObjects type Windows lists for a spatial-capable
    // endpoint is not offered (plan deviation row).
    const audio::PcmFormat& f = ep.mix;
    const u32 block = static_cast<u32>(f.channels) * 4u;
    std::vector<GuestAddr> types;
    types.push_back(make_type(m_rt, m, {{MF_MT_AUDIO_SAMPLES_PER_SECOND, f.sample_rate}}, MFAudioFormat_Float));
    types.push_back(make_type(m_rt, m,
                              {{MF_MT_AUDIO_NUM_CHANNELS, f.channels},
                               {MF_MT_AUDIO_CHANNEL_MASK, f.channel_mask},
                               {MF_MT_AUDIO_SAMPLES_PER_SECOND, f.sample_rate}},
                              MFAudioFormat_Float));
    types.push_back(make_type(m_rt, m,
                              {{MF_MT_AUDIO_AVG_BYTES_PER_SECOND, f.sample_rate * block},
                               {MF_MT_AUDIO_BLOCK_ALIGNMENT, block},
                               {MF_MT_AUDIO_NUM_CHANNELS, f.channels},
                               {MF_MT_AUDIO_CHANNEL_MASK, f.channel_mask},
                               {MF_MT_AUDIO_SAMPLES_PER_SECOND, f.sample_rate},
                               {MF_MT_ALL_SAMPLES_INDEPENDENT, 1},
                               {MF_MT_AUDIO_BITS_PER_SAMPLE, 32}},
                              MFAudioFormat_Float));
    (void)kFloatSpatialObjects;
    u32 hr = S_OK_HR;
    for (GuestAddr t : types)
        if (t == 0) hr = E_OUTOFMEMORY_HR;
    if (!failed(hr)) hr = m_stream->init(m, self_cell, 0, types);
    for (GuestAddr t : types) (void)m_rt.table.release(m, t);
    if (failed(hr)) return hr;
    Tmp t(m_rt, 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    if (const u32 h = m_mgr.events().create_queue(m, t.at); failed(h)) return h;
    m_queue_cell = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
    m_queue = m_rt.table.find_as<MfEventQueueObject>(m_queue_cell);
    return m_queue ? S_OK_HR : E_OUTOFMEMORY_HR;
}

bool MfAudioRendererObject::is_shut_down() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_shutdown;
}

void MfAudioRendererObject::clock_sink_add(Marshaler& m, GuestAddr clock, bool add) {
    if (!clock) return;
    GuestAddr ss = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state_sink == 0 && add) {
            auto self = m_rt.table.find(m_self);
            if (self) m_state_sink = m_rt.table.cell_for(m, self->object, MfIface::ClockStateSink);
        }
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

u32 MfAudioRendererObject::set_clock(Marshaler& m, GuestAddr clock) {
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
    m_stream->set_clock(m, clock);
    m_stream->clock_attached(m, clock != 0);
    if (clock) {
        // Recorded "sar events before start: ... others=MEExtendedType(00000000)"
        // after SetPresentationClock, its value the endpoint id.
        MfAttributeStore::Item v;
        v.vt = kVtLpwstr;
        v.str = m_endpoint_id;
        m_stream->post_ext(m, kMEExtendedType, kSarEndpointExtendedType, S_OK_HR, v);
    }
    clock_sink_add(m, clock, true);
    return S_OK_HR;
}

u32 MfAudioRendererObject::shutdown(Marshaler& m) {
    GuestAddr clock = 0, stream_cell = 0, queue_cell = 0;
    std::shared_ptr<MfEventQueueObject> queue;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
        m_shutdown = true;
        clock = m_clock;
        m_clock = 0;
        stream_cell = m_stream_cell;
        queue = m_queue;
        queue_cell = m_queue_cell;
        m_stream_cell = m_queue_cell = 0;
    }
    if (clock) {
        clock_sink_add(m, clock, false);
        m_stream->set_clock(m, 0);
        (void)m_rt.release(m, clock);
    }
    m_stream->clock_attached(m, false);
    m_stream->drop_voice();
    // Recorded "events after shutdown: none", "stream GetMediaTypeHandler
    // after Shutdown -> c00d4a38".
    m_stream->shutdown(m);
    if (queue) (void)queue->shutdown(m);
    (void)m_rt.release(m, queue_cell);
    (void)m_rt.table.release(m, stream_cell);
    return S_OK_HR;
}

void MfAudioRendererObject::on_final_release(Marshaler& m) { (void)shutdown(m); }

u64 MfAudioRendererObject::call(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::MediaSink: return call_sink(slot, m);
        case MfIface::RateSupport: return call_rate(slot, m);
        case MfIface::PresentationTimeSource: return call_time_source(slot, m);
        case MfIface::ClockStateSink: return call_clock_sink(slot, m);
        case MfIface::MediaSinkPreroll: {
            if (slot != 3) return E_NOTIMPL_HR;
            if (is_shut_down()) return kMF_E_SHUTDOWN;
            m_stream->notify_preroll(m);  // NotifyPreroll(MFTIME)
            return S_OK_HR;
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
            const GuestAddr out = m.arg_ptr(3);
            MfGuid svc{}, iid{};
            if (!MfAttributeStore::read_guid(m, m.arg_ptr(1), svc) || !MfAttributeStore::read_guid(m, m.arg_ptr(2), iid))
                return E_POINTER_HR;
            if (out) (void)m.write_ptr(out, 0);
            if (is_shut_down()) return kMF_E_SHUTDOWN;
            // Recorded "sar sink MFGetService(MF_RATE_CONTROL_SERVICE,
            // IMFRateSupport) -> 0 same", "(..., IMFRateControl) -> 80004002";
            // the volume and policy services answer the stream sink's
            // ("other").
            if (svc == MF_RATE_CONTROL_SERVICE) {
                if (iid != IID_IMFRateSupport) return E_NOINTERFACE_HR;
                if (out == 0) return E_POINTER_HR;
                auto self = m_rt.table.find(m.arg_ptr(0));
                if (!self) return E_POINTER_HR;
                const GuestAddr cell = m_rt.table.cell_for(m, self->object, MfIface::RateSupport);
                if (cell == 0) return E_OUTOFMEMORY_HR;
                m_rt.add_ref(m, cell);
                return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
            }
            return m_stream->get_service(m, svc, iid, out);
        }
        default: return E_NOTIMPL_HR;
    }
}

u64 MfAudioRendererObject::call_clock_sink(u32 slot, Marshaler& m) {
    if (slot < 3 || slot > 7) return E_NOTIMPL_HR;
    if (is_shut_down()) return kMF_E_SHUTDOWN;
    const bool is64 = m.cpu_is_64bit();
    const mfx::Args a(m, slot == 3 ? "pqq" : "pq");
    const i64 sys = static_cast<i64>(a.q(1));
    const i64 offset = slot == 3 ? static_cast<i64>(a.q(2)) : 0;
    const float rate = slot == 7 ? m.arg_f32(is64 ? 2 : 3) : 1.0f;
    {
        // As the clock's time source the renderer hears each transition
        // twice (the clock calls its time source, then its state sinks,
        // with the same system time): the second is the same transition.
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_last.valid && m_last.note == slot && m_last.system == sys && m_last.offset == offset &&
            m_last.rate == rate)
            return S_OK_HR;
        m_last = LastNote{slot, sys, offset, rate, true};
    }
    m_stream->clock_event(m, static_cast<MfStreamSinkBase::ClockNote>(slot), sys, offset, rate);
    return S_OK_HR;
}

u64 MfAudioRendererObject::call_time_source(u32 slot, Marshaler& m) {
    switch (slot) {
        case 3: {  // GetClockCharacteristics(DWORD*)
            // Recorded == SAR "time source characteristics -> 0 0" with no
            // audio stream, == SAR session "running time source
            // GetClockCharacteristics -> 2" (MFCLOCK_CHARACTERISTICS_FLAG_
            // ALWAYS_RUNNING) with one.
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            return m.write_u32(p, m_stream->has_voice() ? 2u : 0u).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 4: {  // GetCorrelatedTime(DWORD, LONGLONG*, MFTIME*)
            const GuestAddr pc = m.arg_ptr(2), ps = m.arg_ptr(3);
            if (pc == 0 || ps == 0) return E_POINTER_HR;
            i64 clock = 0, sys = 0;
            const u32 hr = m_stream->time_source_time(clock, sys);
            (void)m.write_u64(pc, static_cast<u64>(clock));
            (void)m.write_u64(ps, static_cast<u64>(sys));
            return hr;
        }
        case 5: {  // GetContinuityKey(DWORD*): Learn "Currently the continuity key is always zero".
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            return m.write_u32(p, 0).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 6: {  // GetState(DWORD, MFCLOCK_STATE*)
            const GuestAddr p = m.arg_ptr(2);
            if (p == 0) return E_POINTER_HR;
            return m.write_u32(p, m_stream->time_source_state()).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 7: {  // GetProperties(MFCLOCK_PROPERTIES*)
            // Recorded "correlation=0 frequency=10000000 flags=00000000
            // tolerance=50000 jitter=1". MFCLOCK_PROPERTIES (mfidl.h):
            // qwCorrelationRate 0, guidClockId 8, dwClockFlags 24,
            // qwClockFrequency 32, dwClockTolerance 40, dwClockJitter 48.
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            std::vector<u8> b(56, 0);
            const u64 freq = 10000000, jitter = 1;
            const u32 tol = 50000;
            std::memcpy(&b[32], &freq, 8);
            std::memcpy(&b[40], &tol, 4);
            std::memcpy(&b[48], &jitter, 8);
            return m.memory().write_bytes(p, b.data(), b.size()).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 8: {  // GetUnderlyingClock(IMFClock**); recorded "-> c00d36d7 NULL"
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            (void)m.write_ptr(p, 0);
            return kMF_E_NO_CLOCK;
        }
        default: return E_NOTIMPL_HR;
    }
}

u64 MfAudioRendererObject::call_rate(u32 slot, Marshaler& m) {
    bool clocked = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return kMF_E_SHUTDOWN;
        clocked = m_clock != 0;
    }
    // Rates once the renderer has its audio stream (a playable type):
    // recorded == SAR "sar rate ... -> c00d36b6" untyped and == SAR session
    // "GetFastestRate(forward) -> 8.000" typed, before any clock.
    clocked = clocked || m_stream->has_voice();
    switch (slot) {
        case 3:
        case 4: {  // GetSlowestRate / GetFastestRate(MFRATE_DIRECTION, BOOL, float*)
            const GuestAddr out = m.arg_ptr(3);
            if (out == 0) return E_POINTER_HR;
            // Recorded "sar rate ... -> c00d36b6 99.000" (untouched) without a
            // clock; "sar clocked rate forward ... 0.125 / 8.000", reverse
            // negated, thinned or not.
            if (!clocked) return kMF_E_NOT_INITIALIZED;
            const bool reverse = static_cast<u32>(m.arg(1)) == 1;  // MFRATE_REVERSE
            const float v = (slot == 3 ? kSlowestRate : kFastestRate) * (reverse ? -1.0f : 1.0f);
            return m.write_u32(out, float_bits(v)).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 5: {  // IsRateSupported(BOOL, float, float*)
            const float rate = m.arg_f32(2);
            const GuestAddr out = m.arg_ptr(3);
            // Recorded "sar IsRateSupported(0.00) -> 0 nearest 0", every
            // other rate "-> c00d36b6 nearest <rate>" without a clock; with
            // one 0.25 .. 8 and -1 S_OK.
            const float mag = std::fabs(rate);
            u32 hr = S_OK_HR;
            float nearest = rate;
            if (rate != 0.0f) {
                if (!clocked) {
                    hr = kMF_E_NOT_INITIALIZED;
                } else if (mag < kSlowestRate || mag > kFastestRate) {
                    hr = kMF_E_UNSUPPORTED_RATE;
                    nearest = std::copysign(std::clamp(mag, kSlowestRate, kFastestRate), rate);
                }
            }
            if (out) (void)m.write_u32(out, float_bits(nearest));
            return hr;
        }
        default: return E_NOTIMPL_HR;
    }
}

u64 MfAudioRendererObject::call_sink(u32 slot, Marshaler& m) {
    if (slot == 11) return shutdown(m);
    if (is_shut_down()) return kMF_E_SHUTDOWN;  // recorded "activate sink GetCharacteristics after ShutdownObject -> c00d3e85"
    switch (slot) {
        case 3:  // GetCharacteristics(DWORD*); recorded "sar GetCharacteristics -> 00000000 0"
            return m.write_u32(m.arg_ptr(1), 0).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 4:
        case 5:
            return kMF_E_STREAMSINKS_FIXED;  // recorded "AddStreamSink(1) / RemoveStreamSink(0) -> c00d4a3b"
        case 6:
            return m.write_u32(m.arg_ptr(1), 1).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 7:
        case 8: {
            const u32 i = static_cast<u32>(m.arg(1));
            const GuestAddr out = m.arg_ptr(2);
            if (out == 0) return E_POINTER_HR;
            if (i != 0) return slot == 7 ? kMF_E_INVALIDINDEX : kMF_E_INVALIDSTREAMNUMBER;
            GuestAddr cell = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                cell = m_stream_cell;
                if (cell) m_rt.add_ref(m, cell);
            }
            return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 9: return set_clock(m, m.arg_ptr(1));
        case 10: {
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            GuestAddr c = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                c = m_clock;
                if (c) m_rt.add_ref(m, c);
            }
            if (c == 0) return kMF_E_NO_CLOCK;  // recorded "GetPresentationClock unset -> c00d36d7 unchanged"
            return m.write_ptr(out, c).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        default: return E_NOTIMPL_HR;
    }
}

// ---------------------------------------------------------------------------
// Creation
// ---------------------------------------------------------------------------

namespace {

/// The SAR for @p items (the creation attributes); one reference in @p cell.
u32 create_sar(MfPlatManager& mgr, Marshaler& m, const std::vector<MfAttributeStore::Item>& items, GuestAddr& cell) {
    MfRuntime& rt = mgr.runtime();
    cell = 0;
    // Recorded "STREAM_CATEGORY 0x7fff -> 80070057" with and without an
    // endpoint (checked first), "STREAM_CATEGORY 3 -> 0".
    if (auto c = u32_of(items, MF_AUDIO_RENDERER_ATTRIBUTE_STREAM_CATEGORY); c && *c > kLastStreamCategory)
        return E_INVALIDARG_HR;
    const auto* id = find(items, MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ID);
    const bool has_id = id && id->vt == kVtLpwstr;  // recorded "ENDPOINT_ID as UINT32 -> 0": another type is ignored
    const auto role = u32_of(items, MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ROLE);
    // Learn: the two attributes are mutually exclusive; recorded "ENDPOINT_ROLE
    // and ENDPOINT_ID -> 80070057".
    if (has_id && role) return E_INVALIDARG_HR;
    MfPlatServices::AudioEndpoint ep;
    const bool device = rt.services.audio_endpoint && rt.services.audio_endpoint(ep) && rt.services.audio_renderer &&
                        rt.services.audio_renderer() != nullptr;
    // Recorded "== SAR no endpoint": every creation c00d4e84.
    if (!device) return kMF_E_NO_AUDIO_PLAYBACK_DEVICE;
    // Recorded "ENDPOINT_ID invalid / empty -> c00d4e84", "ENDPOINT_ROLE 7 -> c00d4e84".
    if (has_id && id->str != ep.id) return kMF_E_NO_AUDIO_PLAYBACK_DEVICE;
    if (role && *role > kLastRole) return kMF_E_NO_AUDIO_PLAYBACK_DEVICE;
    const u32 flags = u32_of(items, MF_AUDIO_RENDERER_ATTRIBUTE_FLAGS).value_or(0);  // every value recorded S_OK
    const MfGuid session = guid_of(items, MF_AUDIO_RENDERER_ATTRIBUTE_SESSION_ID).value_or(MfGuid{});
    auto obj = std::make_shared<MfAudioRendererObject>(mgr);
    const GuestAddr c = rt.table.create(m, obj, MfIface::MediaSink);
    if (c == 0) return E_OUTOFMEMORY_HR;
    if (const u32 hr = obj->init(m, c, ep, flags, session); failed(hr)) {
        (void)rt.table.release(m, c);
        return hr;
    }
    cell = c;
    return S_OK_HR;
}

/// The activate MFCreateAudioRendererActivate returns.
class MfAudioRendererActivateObject final : public MfAttributeObject {
public:
    static constexpr MfKind kKind = MfKind::Activate;
    explicit MfAudioRendererActivateObject(MfPlatManager& mgr) : MfAttributeObject(mgr.runtime()), m_mgr(mgr) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfAttributeObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        // Recorded "SAR activate QI yes: IMFAttributes,IMarshal,IPersistStream,
        // IMFActivate" (IMarshal: answers_marshal; IPersistStream) and "ids SAR
        // activate QI IPersist -> 00000000" (GetClassID only: Load / Save of
        // IPersistStream stay refused).
        if (iid == MfObjectTable::iid(MfIface::Activate)) return MfIface::Activate;
        if (iid == MfObjectTable::iid(MfIface::Persist)) return MfIface::Persist;
        return MfAttributeObject::query(iid);
    }
    /// Recorded "SAR activate QI yes: ...IMarshal": the free-threaded marshaler.
    [[nodiscard]] bool answers_marshal() const override { return true; }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        if (iface == MfIface::Persist) {
            if (slot != 3) return E_NOTIMPL_HR;  // IPersist::GetClassID(CLSID*)
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            return MfAttributeStore::write_guid(m, p, kSarActivateClassId) ? S_OK_HR : E_POINTER_HR;
        }
        if (slot < 33) return MfAttributeObject::call(iface, slot, m);
        switch (slot) {
            case 33: return activate(m, m.arg_ptr(1), m.arg_ptr(2));
            case 34: return shutdown_object(m);
            case 35: return E_NOTIMPL_HR;  // recorded "sar activate DetachObject -> 80004001"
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
        GuestAddr sink = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            // Recorded (no endpoint) "ActivateObject -> c00d4e84", "again ->
            // c00d36b2", "after ShutdownObject -> c00d4e84".
            if (m_failed) return kMF_E_INVALIDREQUEST;
            sink = m_sink;
            if (sink) m_rt.add_ref(m, sink);
        }
        if (sink == 0) {
            GuestAddr cell = 0;
            if (const u32 hr = create_sar(m_mgr, m, attrs.items(), cell); failed(hr)) {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_failed = true;
                return hr;
            }
            GuestAddr extra = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_sink != 0) extra = cell;  // another activation won meanwhile
                else m_sink = cell;
                sink = m_sink;
                m_rt.add_ref(m, sink);
            }
            if (extra) (void)m_rt.table.release(m, extra);
        }
        // Recorded "sar activate second object: same".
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
            m_failed = false;
        }
        // Recorded "sar activate sink GetCharacteristics after ShutdownObject
        // -> c00d3e85" (the sink is shut down) and "ActivateObject after
        // ShutdownObject -> 00000000" (a new one).
        if (sink) {
            if (auto obj = m_rt.table.find_as<MfAudioRendererObject>(sink)) (void)obj->shutdown(m);
            (void)m_rt.release(m, sink);
        }
        return S_OK_HR;
    }

    MfPlatManager& m_mgr;
    std::mutex m_mutex;
    GuestAddr m_sink{0};  ///< one reference
    bool m_failed{false};
};

} // namespace

u32 mf_create_audio_renderer(MfPlatManager& mgr, Marshaler& m, GuestAddr attrs, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;
    (void)m.write_ptr(out, 0);  // recorded "sar create ... -> c00d4e84 NULL"
    MfRuntime& rt = mgr.runtime();
    std::vector<MfAttributeStore::Item> items;
    if (attrs != 0) {
        u32 hr = S_OK_HR;
        auto read = MfAttributeStore::read_any(rt, m, attrs, hr);
        if (!read) return failed(hr) ? hr : E_INVALIDARG_HR;
        items = std::move(*read);
    }
    GuestAddr cell = 0;
    // read_any's VT_UNKNOWN items hold no reference (none is kept).
    const u32 hr = create_sar(mgr, m, items, cell);
    if (failed(hr)) return hr;
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.table.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 mf_create_audio_renderer_activate(MfPlatManager& mgr, Marshaler& m, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;
    MfRuntime& rt = mgr.runtime();
    auto a = std::make_shared<MfAudioRendererActivateObject>(mgr);
    const GuestAddr cell = rt.table.create(m, a, MfIface::Activate);
    if (cell == 0) return E_OUTOFMEMORY_HR;
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.table.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

} // namespace vitreo::winapi::mf
