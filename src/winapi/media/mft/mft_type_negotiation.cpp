// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_type_negotiation.cpp
/// @brief The type negotiation helpers of mft_type_negotiation.hpp, moved
/// from mf_reader_chain.cpp for the topology loader. Contract sources and
/// rows: as cited at each helper.

#include "winapi/media/mft/mft_type_negotiation.hpp"

#include "winapi/media/mfplat/mf_activate.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_image_layout.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mfplat/mf_transform_enum.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"

#include <algorithm>

namespace vitreo::winapi::inline mft::mftneg {

namespace {

namespace g = mfguid;

// IMFTransform slots (mftransform.h).
constexpr u32 kGetOutputAvailableType = 14, kGetOutputCurrentType = 18;
// IMFActivate::ActivateObject.
constexpr u32 kActivateObject = 33;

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
std::optional<u32> u32_of(const Items& it, const MfGuid& key) { return mfconv::get_u32(it, key); }

}  // namespace

void put_u32(Items& it, const MfGuid& key, u32 v) {
    for (auto& x : it)
        if (x.key == key) {
            x = Item{};
            x.key = key;
            x.vt = kVtUi4;
            x.u32v = v;
            return;
        }
    Item x;
    x.key = key;
    x.vt = kVtUi4;
    x.u32v = v;
    it.push_back(x);
}

void overlay(Items& base, const Items& over) {
    for (const auto& o : over) {
        auto f = std::find_if(base.begin(), base.end(), [&](const Item& b) { return b.key == o.key; });
        if (f != base.end()) *f = o;
        else base.push_back(o);
    }
}

/// GetOutputAvailableType(0, i) for every i: (type cell, its items), each
/// cell one reference.
std::vector<std::pair<GuestAddr, Items>> available_outputs(MfRuntime& rt, Marshaler& m, GuestAddr t) {
    std::vector<std::pair<GuestAddr, Items>> out;
    Scratch s(rt, 8);
    if (!s.ok()) return out;
    for (u32 i = 0; i < 256; ++i) {
        (void)m.write_ptr(s.at(), 0);
        const u32 hr = tcall(rt, m, t, kGetOutputAvailableType, {0, i, s.at()});
        if (failed(hr)) break;
        const GuestAddr type = static_cast<GuestAddr>(m.read_ptr(s.at()).value_or(0));
        if (!type) break;
        out.emplace_back(type, items_of(rt, m, type));
    }
    return out;
}

void release_all(MfRuntime& rt, Marshaler& m, std::vector<std::pair<GuestAddr, Items>>& v) {
    for (auto& [t, i] : v) (void)rt.release(m, t);
    v.clear();
}

GuestAddr current_output(MfRuntime& rt, Marshaler& m, GuestAddr t) {
    Scratch s(rt, 8);
    if (!s.ok()) return 0;
    (void)m.write_ptr(s.at(), 0);
    if (failed(tcall(rt, m, t, kGetOutputCurrentType, {0, s.at()}))) return 0;
    return static_cast<GuestAddr>(m.read_ptr(s.at()).value_or(0));
}

/// A built-in converter by CLSID as IMFTransform (the reader inserts the
/// Audio Resampler DSP / Video Processor MFT itself, Learn "Source
/// Reader"): the host class, else COM activation.
GuestAddr create_converter(MfPlatManager& mgr, Marshaler& m, const MfGuid& clsid) {
    MfRuntime& rt = mgr.runtime();
    Scratch s(rt, 8);
    if (!s.ok()) return 0;
    (void)m.write_ptr(s.at(), 0);
    u32 hr = 0x80040154u;  // REGDB_E_CLASSNOTREG
    if (auto host = mgr.transforms().host_class(clsid)) hr = (*host)(m, mft::IID_IMFTransform, s.at());
    else if (rt.services.co_create_instance) hr = rt.services.co_create_instance(m, clsid, mft::IID_IMFTransform, s.at());
    if (failed(hr)) return 0;
    return static_cast<GuestAddr>(m.read_ptr(s.at()).value_or(0));
}

/// MFTEnumEx's candidates for @p category / @p input, activated one at a
/// time as IMFTransform. The reader's flags (Learn "Source Reader"
/// attributes): SYNCMFT | LOCALMFT | SORTANDFILTER, with
/// MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS also ASYNCMFT | HARDWARE.
Candidates::Candidates(MfPlatManager& mgr, Marshaler& m, const MfGuid& category, const MftTypeInfo& input, bool hardware)
    : m_mgr(mgr), m_m(m) {
    build(category, input, kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter | (hardware ? kMftEnumAsync | kMftEnumHardware : 0));
}

Candidates::Candidates(MfPlatManager& mgr, Marshaler& m, const MfGuid& category, const MftTypeInfo& input, u32 flags, int)
    : m_mgr(mgr), m_m(m) {
    build(category, input, flags);
}

void Candidates::build(const MfGuid& category, const MftTypeInfo& input, u32 flags) {
    MfPlatManager& mgr = m_mgr;
    Marshaler& m = m_m;
    MfRuntime& rt = mgr.runtime();
    const bool wow32 = !m.cpu_is_64bit();
    mgr.plugin_control().ensure_seeded(wow32);
    auto snap = mgr.transforms().snapshot_for_activation(m, category, wow32);
    std::vector<GuestAddr> held = std::move(snap.factory_refs);
    MftEnumQuery q;
    q.category = category;
    q.flags = flags;
    q.input = input;
    const auto list = enumerate_transforms(snap, q, mgr.plugin_control(),
                                           mft_read_hardware_gate(mgr.transforms().registry(), wow32));
    for (const auto& r : list) {
        bool adopt = false;
        if (r.source == MftSource::Local && r.class_factory != 0) {
            auto h = std::find(held.begin(), held.end(), r.class_factory);
            if (h != held.end()) {
                held.erase(h);
                adopt = true;
            }
        }
        const GuestAddr a = mf_new_transform_activate(m, rt, mgr.transforms(), r, adopt);
        if (a) m_activates.push_back(a);
    }
    for (GuestAddr f : held) (void)rt.release(m, f);
}

Candidates::~Candidates() {
    for (GuestAddr a : m_activates) (void)m_mgr.table().release(m_m, a);
}

GuestAddr Candidates::activate(usize i) {
    MfRuntime& rt = m_mgr.runtime();
    Scratch s(rt, 24);
    if (!s.ok() || !MfAttributeStore::write_guid(m_m, s.at(), mft::IID_IMFTransform)) return 0;
    (void)m_m.write_ptr(s.at(16), 0);
    if (failed(tcall(rt, m_m, m_activates[i], kActivateObject, {s.at(), s.at(16)}))) return 0;
    return static_cast<GuestAddr>(m_m.read_ptr(s.at(16)).value_or(0));
}

/// The completed audio output of a converter: @p req over @p from, with
/// the block alignment and byte rate of the result (Learn "Uncompressed
/// Audio Media Types"). From the input it keeps the rate and channels the
/// request leaves open, MF_MT_AUDIO_PREFER_WAVEFORMATEX and the channel mask
/// when it has them; a channel count other than the input's gets the
/// default mask of that count (mf_m5_fix_probe "== Fix type keys":
/// "aac_lc48.aac PCM 44100 mono 16 current count -> 00000000 10" with
/// "MF_MT_AUDIO_CHANNEL_MASK -> u32=4", "PCM 22050 6ch ... u32=63";
/// "ext51.wav Float current ... MF_MT_AUDIO_CHANNEL_MASK -> u32=63" and no
/// PREFER_WAVEFORMATEX, which its WAVEFORMATEXTENSIBLE type lacks;
/// "ext51.wav Float 48000 stereo ... u32=3"; "pcm16.wav Float 48000 stereo
/// current count -> 00000000 9", no mask).
Items complete_audio(const Items& req, const Items& from) {
    Items out;
    for (const auto& k : {g::MF_MT_MAJOR_TYPE, g::MF_MT_AUDIO_NUM_CHANNELS, g::MF_MT_AUDIO_SAMPLES_PER_SECOND,
                          g::MF_MT_AUDIO_PREFER_WAVEFORMATEX, g::MF_MT_AUDIO_CHANNEL_MASK})
        if (const Item* x = mfconv::find(from, k)) out.push_back(*x);
    overlay(out, req);
    const MfGuid sub = guid_of(out, g::MF_MT_SUBTYPE).value_or(MfGuid{});
    const bool flt = sub == g::MFAudioFormat_Float;
    const u32 bits = u32_of(req, g::MF_MT_AUDIO_BITS_PER_SAMPLE).value_or(flt ? 32u : 16u);
    const u32 ch = u32_of(out, g::MF_MT_AUDIO_NUM_CHANNELS).value_or(2);
    const u32 rate = u32_of(out, g::MF_MT_AUDIO_SAMPLES_PER_SECOND).value_or(48000);
    put_u32(out, g::MF_MT_AUDIO_BITS_PER_SAMPLE, bits);
    put_u32(out, g::MF_MT_AUDIO_BLOCK_ALIGNMENT, ch * bits / 8);
    put_u32(out, g::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * ch * bits / 8);
    put_u32(out, g::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
    const u32 in_ch = u32_of(from, g::MF_MT_AUDIO_NUM_CHANNELS).value_or(ch);
    if (ch != in_ch && !mfconv::find(req, g::MF_MT_AUDIO_CHANNEL_MASK)) {
        if (const u32 mask = mfconv::default_channel_mask(ch)) put_u32(out, g::MF_MT_AUDIO_CHANNEL_MASK, mask);
    }
    return out;
}

/// The stride and image size of an uncompressed video type, from its
/// subtype and frame size (MFGetStrideForBitmapInfoHeader /
/// MFCalculateImageSize, the values the reader reports: recorded
/// "ENABLE_VIDEO_PROCESSING current -> ... RGB32 size=176x144 stride=704
/// sample=101376").
void complete_video(Items& it) {
    const u32 fourcc = guid_of(it, g::MF_MT_SUBTYPE).value_or(MfGuid{}).data1;
    const u64 fs = mfconv::get_u64(it, g::MF_MT_FRAME_SIZE).value_or(0);
    const u32 w = static_cast<u32>(fs >> 32), h = static_cast<u32>(fs);
    if (!w || !h) return;
    i32 stride = 0;
    u32 size = 0;
    // Top-down (the bitmap-header stride of an RGB format is negative; the
    // reader's output is top-down, recorded "stride=704").
    if (mf_get_stride_for_bitmap_info_header(fourcc, w, &stride) == 0)
        put_u32(it, g::MF_MT_DEFAULT_STRIDE, static_cast<u32>(stride < 0 ? -stride : stride));
    if (mf_calculate_image_size(true, fourcc, w, h, &size) == 0) put_u32(it, g::MF_MT_SAMPLE_SIZE, size);
}

bool is_uncompressed_audio(const MfGuid& sub) { return sub == g::MFAudioFormat_PCM || sub == g::MFAudioFormat_Float; }

}  // namespace vitreo::winapi::mft::mftneg
