// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_media_object.hpp"

#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mfplat.hpp"
#include "winapi/media/mft/mft_audio_decoder.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"

#include <cstring>
#include <mutex>

namespace vitreo::winapi::inline mft {

using namespace mft;

namespace {

// IPropertyStore slots (propsys.h).
enum : u32 { kPsGetCount = 3, kPsGetAt, kPsGetValue, kPsSetValue, kPsCommit };

// "MP3 DMO GetInputSizeInfo -> 00000000 size=1 lookahead=204 align=1".
constexpr u32 kInputSize = 1, kInputLookahead = 204, kInputAlignment = 1;
constexpr u32 kOutputAlignment = 1;  // "MP3 DMO GetOutputSizeInfo -> ... align=1"

}  // namespace

mfconv::AmMediaType MftMediaObjectFace::output_am(const mfconv::Items& t) {
    mfconv::AmMediaType am;
    am.major = mfguid::MFMediaType_Audio;  // MEDIATYPE_Audio
    am.subtype = MFAudioFormat_PCM;        // MEDIASUBTYPE_PCM for float too (recorded)
    am.format_type = mfguid::FORMAT_WaveFormatEx;
    const bool flt = mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE) == MFAudioFormat_Float;
    const u16 ch = static_cast<u16>(mfconv::get_u32(t, mfguid::MF_MT_AUDIO_NUM_CHANNELS).value_or(0));
    const u32 rate = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND).value_or(0);
    const u32 avg = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_AVG_BYTES_PER_SECOND).value_or(0);
    const u16 block = static_cast<u16>(mfconv::get_u32(t, mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT).value_or(0));
    const u16 bits = static_cast<u16>(mfconv::get_u32(t, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE).value_or(0));
    const u32 mask = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_CHANNEL_MASK)
                         .value_or(ch == 1 ? 0x4u : ch == 2 ? 0x3u : mfconv::default_channel_mask(ch));
    // WAVEFORMATEXTENSIBLE (mmreg.h / ksmedia.h): WAVEFORMATEX (18), then
    // wValidBitsPerSample, dwChannelMask, SubFormat.
    std::vector<u8> f(mfconv::kWaveFormatExtensibleSize, 0);
    const u16 tag = flt ? 0xFFFE : 0x0001;  // WAVE_FORMAT_EXTENSIBLE / WAVE_FORMAT_PCM
    const u16 cb = 22;
    const MfGuid sub = flt ? MFAudioFormat_Float : MFAudioFormat_PCM;  // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT / _PCM
    std::memcpy(f.data() + 0, &tag, 2);
    std::memcpy(f.data() + 2, &ch, 2);
    std::memcpy(f.data() + 4, &rate, 4);
    std::memcpy(f.data() + 8, &avg, 4);
    std::memcpy(f.data() + 12, &block, 2);
    std::memcpy(f.data() + 14, &bits, 2);
    std::memcpy(f.data() + 16, &cb, 2);
    std::memcpy(f.data() + 18, &bits, 2);
    std::memcpy(f.data() + 20, &mask, 4);
    std::memcpy(f.data() + 24, &sub, 16);
    am.format = std::move(f);
    return am;
}

MftMediaObjectFace::MftMediaObjectFace(MfAudioDecoderMft& owner) : m_owner(owner), m_face(owner.rt(), *this) {}

void MftMediaObjectFace::on_final_release(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_owner.m_mu);
        m_held.reset();
    }
    m_face.release_held(m);  // "MP3 DMO refs after the object's release: AU 1 refs=1"
}

// ---- MftDmoHost --------------------------------------------------------------------------------

u32 MftMediaObjectFace::dmo_types(bool input, std::vector<mfconv::AmMediaType>& out) {
    out.clear();
    if (input) {
        // "GetInputType 0 -> MFMediaType_Audio MFAudioFormat_MP3 fmt=GUID_NULL ... cb=0", "GetInputType 1 -> 80040206".
        mfconv::AmMediaType am;
        am.major = mfguid::MFMediaType_Audio;
        am.subtype = MFAudioFormat_MP3;
        out.push_back(std::move(am));
        return kSOk;
    }
    std::lock_guard<std::mutex> lock(m_owner.m_mu);
    if (!m_owner.m_in) return kDmoETypeNotSet;  // "GetOutputType 0 before input -> 80040203"
    for (const auto& t : m_owner.output_list_locked()) out.push_back(output_am(t));  // "GetOutputType 6 -> 80040206"
    return kSOk;
}

u32 MftMediaObjectFace::dmo_current(bool input, mfconv::AmMediaType& am) {
    std::lock_guard<std::mutex> lock(m_owner.m_mu);
    const auto& cur = input ? m_owner.m_in : m_owner.m_out;
    if (!cur) return kDmoETypeNotSet;  // "GetInputCurrentType before set -> 80040203"
    if (!input) {
        am = output_am(*cur);
        return kSOk;
    }
    // The input as MFInitAMMediaTypeFromMFMediaType renders it
    // ("GetInputCurrentType -> ... cb=30 tag=0x55 ... avg=16000", after an
    // MFT SetInputType "temporal=1 ... cb=18").
    return mfconv::am_from_items(*cur, MfGuid{}, 0, am);
}

u32 MftMediaObjectFace::dmo_set_type(Marshaler&, bool input, const mfconv::AmMediaType& am, bool test) {
    mfconv::Items items;
    // "SetInputType TEST_ONLY video major -> 80040205".
    if (am.major != mfguid::MFMediaType_Audio) return kDmoETypeNotAccepted;
    // The WAVEFORMATEX as MFInitMediaTypeFromWaveFormatEx reads it (the
    // shared MFT view has no MF_MT_AM_FORMAT_TYPE: "MP3 shared state: input
    // current count -> 9").
    const u32 chr = am.format_type == mfguid::FORMAT_WaveFormatEx && am.format.size() >= mfconv::kWaveFormatExSize
                        ? mfconv::items_from_wave_format(am.format.data(), static_cast<u32>(am.format.size()), items)
                        : mfconv::items_from_am(am, items);
    if (chr != kSOk) return kDmoETypeNotAccepted;
    if (am.format_type == mfguid::FORMAT_WaveFormatEx) {
        // The AM_MEDIA_TYPE flags as MFInitMediaTypeFromAMMediaType maps them
        // ("input current MF_MT_ALL_SAMPLES_INDEPENDENT -> u32=1" for
        // bTemporalCompression 0).
        if (!am.temporal) mfconv::put_u32(items, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        if (am.fixed_size) mfconv::put_u32(items, mfguid::MF_MT_FIXED_SIZE_SAMPLES, 1);
        if (am.sample_size) mfconv::put_u32(items, mfguid::MF_MT_SAMPLE_SIZE, am.sample_size);
    }
    std::lock_guard<std::mutex> lock(m_owner.m_mu);
    if (input) {
        MftAudioStream s;
        if (m_owner.validate_input(items, &s) != kSOk) return kDmoETypeNotAccepted;
        if (!test) m_owner.set_input_locked(std::move(items), s);  // "after TEST_ONLY -> 80040203"
        return kSOk;
    }
    if (!m_owner.m_in) return kDmoETypeNotSet;
    // The output type is one of the listed ones; the MFT face then reports
    // that entry ("MP3 shared state: output current count -> 9").
    const auto sub = mfconv::get_guid(items, mfguid::MF_MT_SUBTYPE);
    for (auto& e : m_owner.output_list_locked()) {
        if (mfconv::get_guid(e, mfguid::MF_MT_SUBTYPE) != sub) continue;
        bool same = true;
        for (const MfGuid* k : {&mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, &mfguid::MF_MT_AUDIO_NUM_CHANNELS,
                                &mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE})
            same = same && mfconv::get_u32(e, *k) == mfconv::get_u32(items, *k);
        if (!same) continue;
        if (!test) m_owner.set_output_locked(std::move(e));
        return kSOk;
    }
    return kDmoETypeNotAccepted;
}

void MftMediaObjectFace::dmo_clear_type(bool input) {
    // "MP3 DMO SetInputType CLEAR -> 00000000"; the output type stays
    // ("GetOutputCurrentType after input CLEAR -> 00000000"); a held input
    // survives ("after CLEAR: AU 1 refs=2").
    std::lock_guard<std::mutex> lock(m_owner.m_mu);
    if (input) m_owner.set_input_locked(std::nullopt, {});
    else m_owner.set_output_locked(std::nullopt);
}

u32 MftMediaObjectFace::dmo_size_info(bool input, u32& size, u32& lookahead, u32& alignment) {
    std::lock_guard<std::mutex> lock(m_owner.m_mu);
    if (input) {
        if (!m_owner.m_in) return kDmoETypeNotSet;  // "GetInputSizeInfo before set -> 80040203"
        size = kInputSize;
        lookahead = kInputLookahead;
        alignment = kInputAlignment;
        return kSOk;
    }
    if (!m_owner.m_out) return kDmoETypeNotSet;  // "GetOutputSizeInfo before set -> 80040203"
    size = 1152u * m_owner.output_block_locked();  // "size=9216"
    lookahead = 0;
    alignment = kOutputAlignment;
    return kSOk;
}

bool MftMediaObjectFace::dmo_configured() {
    std::lock_guard<std::mutex> lock(m_owner.m_mu);
    return m_owner.m_in && m_owner.m_out;
}

bool MftMediaObjectFace::dmo_accepting() {
    // The DMO holds the input until ProcessOutput consumes it ("GetInputStatus
    // with input held -> 00000000 flags=0x0", "MP3 DMO ProcessInput AU 1 with
    // input held -> 80040204").
    std::lock_guard<std::mutex> lock(m_owner.m_mu);
    return !m_held;
}

u32 MftMediaObjectFace::dmo_input(Marshaler&, std::vector<u8> bytes, u32 flags, i64 time, i64) {
    // rtTimelength (and DMO_INPUT_DATA_BUFFERF_TIMELENGTH, SYNCPOINT and any
    // undefined bit) is accepted and has no effect ("MP3 DMO flags
    // ProcessInput 0x80000000 time=1000000 len=555555 -> 00000000",
    // "timelength 1 ... len=402721" = "timelength 0 ... len=402721").
    std::lock_guard<std::mutex> lock(m_owner.m_mu);
    if (m_held) return kDmoENotAccepting;  // another thread's input got in first
    Held h;
    h.bytes = std::move(bytes);
    if (flags & kDmoInputDataBufferTime) h.time = time;
    h.discontinuity = (flags & kDmoInputDataBufferDiscontinuity) != 0;
    m_held = std::move(h);
    return kSOk;
}

u32 MftMediaObjectFace::dmo_output(Marshaler&, u32 room, Output& out) {
    // DISCARD_WHEN_NO_BUFFER and undefined dwFlags bits are recorded the same
    // as without them ("NULL buffer DISCARD -> 00000000 flags=0x1000000",
    // "MP3 DMO flags ProcessOutput 0x80000000 -> 00000001 flags=0x1"): the
    // face does not pass them.
    std::lock_guard<std::mutex> lock(m_owner.m_mu);
    if (m_held) {
        m_owner.m_core.push(m_held->bytes, m_held->time, m_held->discontinuity);
        m_held.reset();
        out.consumed = true;  // "after ProcessOutput: AU 0 refs=1"
    }
    MftAudioOutput o;
    std::string why;
    switch (m_owner.m_core.take(room, true, o, why)) {
        case MftAudioCore::Take::Ok:
            break;
        case MftAudioCore::Take::NeedMoreInput:
            if (m_owner.m_core.draining()) m_owner.m_core.end_drain();
            // Learn: "S_FALSE No output was generated". An input taken by
            // this call still reports SYNCPOINT ("MP3 DMO refs ProcessOutput
            // AU 0 -> 00000001 flags=0x1", "ProcessOutput again -> 00000001
            // flags=0x0").
            out.status = out.consumed ? kDmoOutputDataBufferSyncPoint : 0u;
            return kSFalse;
        case MftAudioCore::Take::TooSmall:
            out.status = kDmoOutputDataBufferIncomplete;
            out.status_only = true;
            return kSOk;
        case MftAudioCore::Take::DecoderFailed:
            m_owner.log_unsupported_locked(why);
            out.leave_status = true;
            return kEFail;
    }
    // "MP3 DMO mp3_44s out 0 -> 00000000 flags=0x7 time=261224 len=402721".
    out.status = kDmoOutputDataBufferSyncPoint | kDmoOutputDataBufferTimeLength;
    if (o.time) out.status |= kDmoOutputDataBufferTime;
    if (o.incomplete) out.status |= kDmoOutputDataBufferIncomplete;
    out.time = o.time.value_or(0);
    out.length = o.duration;
    out.bytes = std::move(o.pcm);
    return kSOk;
}

void MftMediaObjectFace::dmo_output_undo() {
    std::lock_guard<std::mutex> lock(m_owner.m_mu);
    m_owner.m_core.undo_take();
}

bool MftMediaObjectFace::dmo_output_due() {
    // No buffer: nothing is consumed; INCOMPLETE while input or decodable
    // data remains ("ProcessOutput NULL buffer no flag -> 00000000 flags=0x1000000").
    std::lock_guard<std::mutex> lock(m_owner.m_mu);
    return m_held || m_owner.m_core.frames_buffered();
}

void MftMediaObjectFace::dmo_flush() {
    std::lock_guard<std::mutex> lock(m_owner.m_mu);
    m_held.reset();
    m_owner.m_core.flush();  // "MP3 DMO Flush -> 00000000"; the face releases the buffer
}

void MftMediaObjectFace::dmo_discontinuity() {
    // Learn: the DMO outputs everything it holds, then expects a new stream.
    std::lock_guard<std::mutex> lock(m_owner.m_mu);
    if (m_owner.m_in) m_owner.m_core.drain();
}

u64 MftMediaObjectFace::call_property_store(u32 slot, Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    switch (slot) {
        case kPsGetCount:
            if (m.arg_ptr(1) == 0) return kEPointer;  // "IPropertyStore GetCount(NULL) -> 80004003"
            (void)m.write_u32(m.arg_ptr(1), 0);       // "GetCount -> 00000000 0"
            return kSOk;
        case kPsGetAt:
            return kEInvalidArg;  // no properties: every index is past the end ("GetAt(count) -> 80070057")
        case kPsGetValue: {
            if (m.arg_ptr(1) == 0 || m.arg_ptr(2) == 0) return kEPointer;
            // PROPVARIANT (16 bytes x86, 24 x64) left VT_EMPTY ("GetValue(unknown key) -> c00d6d66 vt=VT_EMPTY").
            const u32 n = is64 ? 24 : 16;
            const std::vector<u8> zero(n, 0);
            (void)m.memory().write_bytes(m.arg_ptr(2), zero.data(), n);
            return kMfETransformPropertyPidNotRecognized;
        }
        case kPsSetValue:
            if (m.arg_ptr(1) == 0 || m.arg_ptr(2) == 0) return kEPointer;
            return kMfETransformPropertyPidNotRecognized;  // "SetValue(unknown key, VT_UI4) -> c00d6d66"
        case kPsCommit:
            return kENotImpl;  // "IPropertyStore Commit -> 80004001"
        default:
            return kENotImpl;
    }
}

}  // namespace vitreo::winapi::mft
