// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_resampler.hpp"

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mfplat.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace vitreo::winapi::inline mft {

using namespace mft;

namespace {

// mferror.h.
constexpr u32 kMfETransformPropertyVariantTypeWrong = 0xC00D6D67u;
constexpr u32 kMfETransformPropertyValueOutOfRange = 0xC00D6D6Bu;

// wmcodecdsp.h MFPKEY_WMRESAMP_* ({af1adc73-...} pid 1, 2, 3).
constexpr MfGuid kWmResampFmtid = mf_guid(0xaf1adc73, 0xa210, 0x4b05, 0x96, 0x6e, 0x54, 0x91, 0xcf, 0xf4, 0x8b, 0x1d);
constexpr u32 kPidFilterQuality = 1, kPidChannelMtx = 2, kPidLowpassBandwidth = 3;

// propidl.h / wtypes.h VARTYPE values.
constexpr u16 kPvEmpty = 0, kPvI4 = 3, kPvR4 = 4, kPvArray = 0x2000;

enum : u32 { kPsGetCount = 3, kPsGetAt, kPsGetValue, kPsSetValue, kPsCommit };
enum : u32 { kRpSetHalfFilterLength = 3, kRpSetUserChannelMtx };

constexpr i64 kHns = 10'000'000;

const std::vector<MfIface>& resampler_companions() {
    // "Resampler QI IID_IMediaObject / IID_IPropertyStore / {e7e9984f-...} -> 00000000",
    // every other recorded interface 80004002.
    static const std::vector<MfIface> v = {MfIface::MediaObject, MfIface::PropertyStore, MfIface::WMResamplerProps};
    return v;
}

mfconv::Items partial_type(const MfGuid& sub) {
    // "Resampler unconfigured in 0 count -> 3": major, ALL_SAMPLES_INDEPENDENT 1, subtype.
    mfconv::Items t;
    mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
    mfconv::put_u32(t, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
    mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, sub);
    return t;
}

mfconv::Items full_type(const MfGuid& sub, u32 bits) {
    // "Resampler unconfigured out 2 count -> 9": 48000 Hz stereo, PREFER_WAVEFORMATEX.
    mfconv::Items t;
    const u32 block = 2 * bits / 8;
    mfconv::put_u32(t, mfguid::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, block * 48000);
    mfconv::put_u32(t, mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT, block);
    mfconv::put_u32(t, mfguid::MF_MT_AUDIO_NUM_CHANNELS, 2);
    mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
    mfconv::put_u32(t, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    mfconv::put_u32(t, mfguid::MF_MT_AUDIO_PREFER_WAVEFORMATEX, 1);
    mfconv::put_u32(t, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
    mfconv::put_u32(t, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE, bits);
    mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, sub);
    return t;
}

// ceil(a / b) for b > 0.
i64 ceil_div(__int128 a, __int128 b) {
    __int128 q = a / b;
    if (a % b != 0 && a > 0) ++q;
    return static_cast<i64>(q);
}

}  // namespace

// ---- the streaming core ------------------------------------------------------------------

/// Conversion, the output frame queue and the timing of each output. No
/// guest memory; the owner's m_mu serialises every call.
class MftResamplerCore {
public:
    struct Output {
        std::vector<u8> pcm;
        u32 frames{0};
        std::optional<i64> time;
        i64 duration{0};
        bool discontinuity{false};
        bool incomplete{false};
    };

    [[nodiscard]] bool configure(const vitreo::media::PcmFormat& in, const vitreo::media::PcmFormat& out, int quality,
                                 const std::vector<float>* matrix) {
        m_in = in;
        m_out = out;
        reset_stream();
        m_conv = vitreo::media::make_pcm_converter();
        if (!m_conv->configure(in, out, quality, matrix)) {
            m_conv.reset();
            return false;
        }
        return true;
    }
    void clear() {
        m_conv.reset();
        reset_stream();
    }
    [[nodiscard]] bool ready() const { return m_conv != nullptr; }
    /// ProcessInput may take a sample: none is held and no frame waits.
    [[nodiscard]] bool accepting() const { return !m_held && m_fifo.empty(); }
    [[nodiscard]] bool output_due() const { return !m_fifo.empty(); }
    [[nodiscard]] const vitreo::media::PcmFormat& out_format() const { return m_out; }

    void push(std::span<const u8> bytes, std::optional<i64> time, bool discontinuity) {
        if (!m_conv) return;
        const u32 block = m_in.block();
        const u64 frames = block ? bytes.size() / block : 0;
        if (time) {
            // The time is the stream position at the end of the previous
            // timed input: an untimed input continues the last time by its
            // frames, and the next timed input re-anchors there
            // ("identity ... after no-time input out ... time=2133334",
            // "16-byte buffer out ... time=5213334" for an input at 5000000).
            m_anchor_time = *time;
            m_anchor_pos = m_timed_end;
            m_timed_end = m_in_frames + frames;
        }
        m_in_frames += frames;
        if (discontinuity) m_disc = true;  // "after in 5 out ... attrs=CleanPoint,Discontinuity"
        m_produced += m_conv->convert(bytes.first(static_cast<usize>(frames * block)), m_fifo);
        m_held = true;
        m_continue = false;
    }
    /// The held input has been looked at by ProcessOutput.
    void release_input() { m_held = false; }

    /// COMMAND_DRAIN / IMediaObject::Discontinuity: every withheld frame, up
    /// to floor(input frames * out rate / in rate) since the start ("drain
    /// out ... frames=30": 11289 frames for 12288 at 48000 -> 44100).
    void drain() {
        if (!m_conv) return;
        std::vector<u8> tail;
        (void)m_conv->drain(tail);
        const u64 limit = m_in_frames * m_out.rate / std::max<u32>(m_in.rate, 1);
        const u64 room = limit > m_produced ? limit - m_produced : 0;
        const u64 take = std::min<u64>(room, tail.size() / m_out.block());
        m_fifo.insert(m_fifo.end(), tail.begin(), tail.begin() + static_cast<std::ptrdiff_t>(take * m_out.block()));
        m_produced += take;
        m_draining = !m_fifo.empty();
    }

    void flush() {
        if (m_conv) m_conv->reset();
        reset_stream();
    }

    /// Takes up to @p max_frames queued frames (at least one is queued).
    void take(u32 max_frames, Output& o) {
        const u32 block = m_out.block();
        const u64 queued = m_fifo.size() / block;
        const u32 n = static_cast<u32>(std::min<u64>(queued, max_frames));
        o.pcm.assign(m_fifo.begin(), m_fifo.begin() + static_cast<std::ptrdiff_t>(u64{n} * block));
        m_fifo.erase(m_fifo.begin(), m_fifo.begin() + static_cast<std::ptrdiff_t>(u64{n} * block));
        o.frames = n;
        if (m_continue && m_prev_time) {
            // A further output of the same input continues the previous one by
            // its rounded duration ("after small buffer out ... time=5213751"
            // = 5213334 + 417).
            o.time = *m_prev_time + m_prev_duration;
        } else if (m_anchor_time) {
            // The output's first frame is the signal at input frame
            // out_pos * in / out; its time is the anchor's plus that distance,
            // rounded up to 100 ns.
            const __int128 ir = m_in.rate, orr = m_out.rate;
            const __int128 num = static_cast<__int128>(m_out_pos) * kHns * ir - static_cast<__int128>(m_anchor_pos) * kHns * orr;
            o.time = *m_anchor_time + ceil_div(num, ir * orr);
        }
        // Frames to 100 ns, rounded to nearest ("dur=454" for 2 frames at 44100).
        o.duration = static_cast<i64>((static_cast<__int128>(n) * kHns * 2 + m_out.rate) / (2 * static_cast<__int128>(m_out.rate)));
        o.discontinuity = m_disc;
        m_disc = false;
        // A drain's outputs are INCOMPLETE ("drain out -> 00000000 status=0x0
        // flags=0x1000000 ... frames=30" with nothing left after it).
        o.incomplete = !m_fifo.empty() || m_draining;
        if (m_fifo.empty()) m_draining = false;
        m_out_pos += n;
        m_held = false;
        m_continue = true;
        m_prev_time = o.time;
        m_prev_duration = o.duration;
        m_last = o;
    }
    /// undo() of the last take (the DMO face's write failed).
    void undo_last() {
        undo(m_last);
        m_last = Output{};
    }
    /// Puts the frames of @p o back at the front (its buffer write failed).
    void undo(const Output& o) {
        m_fifo.insert(m_fifo.begin(), o.pcm.begin(), o.pcm.end());
        m_out_pos -= o.frames;
        if (o.discontinuity) m_disc = true;
        m_continue = false;
    }

private:
    void reset_stream() {
        m_fifo.clear();
        m_in_frames = m_produced = m_out_pos = m_anchor_pos = m_timed_end = 0;
        m_anchor_time.reset();
        m_disc = false;
        m_held = false;
        m_draining = false;
        m_continue = false;
        m_prev_time.reset();
        m_prev_duration = 0;
    }

    std::unique_ptr<vitreo::media::IPcmConverter> m_conv;
    vitreo::media::PcmFormat m_in, m_out;
    std::vector<u8> m_fifo;  // converted frames in the output format
    u64 m_in_frames{0}, m_produced{0}, m_out_pos{0};
    std::optional<i64> m_anchor_time;
    u64 m_anchor_pos{0}, m_timed_end{0};
    bool m_disc{false};
    bool m_held{false};
    bool m_draining{false};
    bool m_continue{false};  // the next output is a further one of the same input
    std::optional<i64> m_prev_time;
    i64 m_prev_duration{0};
    Output m_last;  // the last take, for undo_last
};

// ---- object ------------------------------------------------------------------------------

MfResamplerMft::MfResamplerMft(MfPlatManager& mgr)
    : MfTransformObject(mgr.runtime()), m_mgr(mgr), m_core(std::make_unique<MftResamplerCore>()), m_dmo(mgr.runtime(), *this) {}

MfResamplerMft::~MfResamplerMft() = default;

u32 MfResamplerMft::create(MfPlatManager& mgr, Marshaler& m, const MfGuid& iid, GuestAddr out) {
    if (out == 0) return kEPointer;
    auto obj = std::make_shared<MfResamplerMft>(mgr);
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

int MfResamplerMft::quality() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_filter;
}

const std::vector<MfIface>& MfResamplerMft::companions() const { return resampler_companions(); }

u64 MfResamplerMft::call_companion(MfIface iface, u32 slot, Marshaler& m) {
    switch (iface) {
        case MfIface::MediaObject: return m_dmo.call(slot, m);
        case MfIface::PropertyStore: return call_property_store(slot, m);
        case MfIface::WMResamplerProps: return call_resampler_props(slot, m);
        default: return kENotImpl;
    }
}

void MfResamplerMft::log_unimplemented_once(const char* what) {
    if (m_logged) return;
    m_logged = true;
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat!AudioResamplerDSP: %s\n", what);
}

// ---- types -------------------------------------------------------------------------------

u32 MfResamplerMft::parse_type(const mfconv::Items& t, vitreo::media::PcmFormat& out) {
    const auto major = mfconv::get_guid(t, mfguid::MF_MT_MAJOR_TYPE);
    const auto sub = mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE);
    if (!major || *major != mfguid::MFMediaType_Audio || !sub) return kMfEInvalidMediaType;
    const bool flt = *sub == MFAudioFormat_Float;
    if (!flt && *sub != MFAudioFormat_PCM) return kMfEInvalidMediaType;  // "SetInputType(AAC) -> c00d36b4"
    const auto rate = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND);
    const auto ch = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_NUM_CHANNELS);
    const auto bits = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE);
    // "SetInputType(PCM without rate) -> c00d36b4".
    if (!rate || *rate == 0 || !ch || *ch == 0 || *ch > 32 || !bits) return kMfEInvalidMediaType;
    // "Resampler Float64 ... in=c00d36b4", "Float64 48000/2:c00d36b4"; PCM 8 / 16 / 24 / 32 all "ok".
    if (flt ? *bits != 32 : (*bits != 8 && *bits != 16 && *bits != 24 && *bits != 32)) return kMfEInvalidMediaType;
    const u32 block = *ch * *bits / 8;
    // "SetInputType(block align 3) -> c00d36b4", "(avg bytes 1) -> c00d36b4".
    if (auto b = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT); b && *b != block) return kMfEInvalidMediaType;
    if (auto a = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_AVG_BYTES_PER_SECOND); a && u64{*a} != u64{block} * *rate)
        return kMfEInvalidMediaType;
    // "SetInputType(valid bits 12) -> 00000000": informational, at most the container.
    const u32 valid = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_VALID_BITS_PER_SAMPLE).value_or(*bits);
    if (valid > *bits) return kMfEInvalidMediaType;
    out = {};
    out.rate = *rate;
    out.channels = static_cast<u16>(*ch);
    out.bits = static_cast<u16>(*bits);
    out.valid_bits = static_cast<u16>(valid);
    out.is_float = flt;
    out.channel_mask = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_CHANNEL_MASK).value_or(0);
    return kSOk;
}

std::vector<mfconv::Items> MfResamplerMft::input_list() {
    // "Resampler unconfigured input types: Float PCM -> c00d36b9 count=2".
    return {partial_type(MFAudioFormat_Float), partial_type(MFAudioFormat_PCM)};
}

std::vector<mfconv::Items> MfResamplerMft::output_list() {
    // "unconfigured output types: Float PCM Float PCM -> c00d36b9 count=4", the
    // same after an input ("after PCM16 48000/2 output types: ...", and for
    // every input of "== Resampler conversions").
    return {partial_type(MFAudioFormat_Float), partial_type(MFAudioFormat_PCM), full_type(MFAudioFormat_Float, 32),
            full_type(MFAudioFormat_PCM, 16)};
}

void MfResamplerMft::configure_locked() {
    if (!configured_locked()) {
        m_core->clear();
        return;
    }
    vitreo::media::PcmFormat in, out;
    if (parse_type(*m_in, in) != kSOk || parse_type(*m_out, out) != kSOk) {
        m_core->clear();
        return;
    }
    const std::vector<float>* mtx = nullptr;
    if (m_matrix && m_matrix->size() == usize{in.channels} * out.channels) mtx = &*m_matrix;
    if (!m_core->configure(in, out, m_filter, mtx)) log_unimplemented_once("AudioConverterNew refused the conversion");
}

void MfResamplerMft::set_input_locked(std::optional<mfconv::Items> items, bool clear_output) {
    m_in = std::move(items);
    // "Resampler output after input change -> c00d6d60 cleared", "after
    // SetInputType(NULL) -> c00d6d60 cleared"; the DMO face keeps it
    // ("GetOutputCurrentType after input CLEAR -> 00000000").
    if (clear_output) m_out.reset();
    configure_locked();
}

void MfResamplerMft::set_output_locked(std::optional<mfconv::Items> items) {
    m_out = std::move(items);
    configure_locked();
}

u32 MfResamplerMft::publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out) {
    auto obj = std::make_shared<MfMediaTypeObject>(rt());
    for (const auto& it : items) obj->attrs.set(m, it);
    return m_mgr.publish(m, obj, MfIface::MediaType, out);
}

u32 MfResamplerMft::get_available_type(Marshaler& m, bool input, u32 index, GuestAddr out) {
    auto list = input ? input_list() : output_list();
    if (index >= list.size()) return kMfENoMoreTypes;  // "input available 2 -> c00d36b9", "output available 4"
    return publish_type(m, list[index], out);
}

u32 MfResamplerMft::get_current_type(Marshaler& m, bool input, GuestAddr out) {
    mfconv::Items t;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        const auto& cur = input ? m_in : m_out;
        if (!cur) return kMfETransformTypeNotSet;  // "unconfigured GetInputCurrentType -> c00d6d60"
        t = *cur;
    }
    return publish_type(m, wave_format_keys(t), out);
}

mfconv::Items MfResamplerMft::wave_format_keys(mfconv::Items t) {
    // The current types come back in the wave format the DSP holds: more
    // than two channels, or a channel mask on a float or more-than-16-bit
    // type, is a WAVEFORMATEXTENSIBLE (MF_MT_AUDIO_CHANNEL_MASK, the default
    // for the channel count when none was given, no PREFER_WAVEFORMATEX);
    // anything else a plain WAVEFORMATEX (PREFER_WAVEFORMATEX=1, no mask)
    // (mf_m5_fix2_probe "== Fix2 intermediate", the resampler's "transform 1
    // MFT_CATEGORY_AUDIO_EFFECT out:" rows: "PCM ch=2 bits=16 mask=3" set ->
    // "mask=- prefer=1"; "PCM ch=2 bits=24 mask=3" -> "mask=3 prefer=-";
    // "PCM ch=2 bits=24 prefer=1" -> "mask=- prefer=1"; "Float ch=1 mask=4
    // prefer=1" -> "mask=4 prefer=-"; "PCM ch=6 mask=63 prefer=1" -> "mask=63
    // prefer=-"; "PCM ch=1 bits=16 mask=4 prefer=1" -> "mask=- prefer=1").
    const u32 ch = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_NUM_CHANNELS).value_or(0);
    const u32 bits = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE).value_or(0);
    const auto mask = mfconv::get_u32(t, mfguid::MF_MT_AUDIO_CHANNEL_MASK);
    const bool flt = mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE) == mfguid::MFAudioFormat_Float;
    const bool ext = ch > 2 || (mask && (flt || bits > 16));
    const MfGuid drop = ext ? mfguid::MF_MT_AUDIO_PREFER_WAVEFORMATEX : mfguid::MF_MT_AUDIO_CHANNEL_MASK;
    t.erase(std::remove_if(t.begin(), t.end(), [&](const mfconv::Item& it) { return it.key == drop; }), t.end());
    if (ext) {
        if (!mask) mfconv::put_u32(t, mfguid::MF_MT_AUDIO_CHANNEL_MASK, mfconv::default_channel_mask(ch));
    } else {
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_PREFER_WAVEFORMATEX, 1);
    }
    return t;
}

u32 MfResamplerMft::set_type(Marshaler& m, bool input, GuestAddr type, u32 flags) {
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
            if (!test) set_input_locked(std::nullopt, true);  // "SetInputType(NULL) -> 00000000"
            return kSOk;
        }
        vitreo::media::PcmFormat f;
        const u32 hr = parse_type(*items, f);
        // "SetInputType(PCM16 48000/2) TEST_ONLY -> 00000000", "GetInputCurrentType after TEST_ONLY -> c00d6d60".
        if (hr != kSOk || test) return hr;
        set_input_locked(std::move(items), true);
        return kSOk;
    }
    if (!m_in) return kMfETransformTypeNotSet;  // "SetOutputType before input -> c00d6d60"
    if (!items) {
        if (!test) set_output_locked(std::nullopt);
        return kSOk;
    }
    vitreo::media::PcmFormat f;
    const u32 hr = parse_type(*items, f);
    if (hr != kSOk || test) return hr;
    set_output_locked(std::move(items));
    return kSOk;
}

// ---- stream info, status, attributes ---------------------------------------------------------

u32 MfResamplerMft::get_input_stream_info(Marshaler&, MftInputStreamInfo& out) {
    std::lock_guard<std::mutex> lock(m_mu);
    // "unconfigured GetInputStreamInfo -> c00d6d60"; configured: "latency=0
    // flags=0 size=4 lookahead=0 align=1" (one input frame).
    vitreo::media::PcmFormat f;
    if (!m_in || parse_type(*m_in, f) != kSOk) return kMfETransformTypeNotSet;
    out.size = f.block();
    out.alignment = 1;
    return kSOk;
}

u32 MfResamplerMft::get_output_stream_info(Marshaler&, MftOutputStreamInfo& out) {
    std::lock_guard<std::mutex> lock(m_mu);
    // "GetOutputStreamInfo -> 00000000 flags=0 size=8 align=1": one output
    // frame, caller-allocated samples.
    vitreo::media::PcmFormat f;
    if (!m_out || parse_type(*m_out, f) != kSOk) return kMfETransformTypeNotSet;
    out.size = f.block();
    out.alignment = 1;
    return kSOk;
}

u32 MfResamplerMft::get_attributes(Marshaler&, GuestAddr) { return kENotImpl; }  // "GetAttributes -> 80004001"
u32 MfResamplerMft::get_output_stream_attributes(Marshaler&, GuestAddr) { return kENotImpl; }  // "... count -> 80004001"

u32 MfResamplerMft::get_input_status(Marshaler& m, GuestAddr flags) {
    std::lock_guard<std::mutex> lock(m_mu);
    // "unconfigured GetInputStatus -> 00000000 0".
    const bool accept = configured_locked() && m_core->ready() && m_core->accepting();
    (void)m.write_u32(flags, accept ? kMftInputStatusAcceptData : 0u);
    return kSOk;
}

u32 MfResamplerMft::get_output_status(Marshaler&, GuestAddr) { return kENotImpl; }  // "GetOutputStatus -> 80004001 0"
u32 MfResamplerMft::set_output_bounds(i64, i64) { return kENotImpl; }
u32 MfResamplerMft::process_event(Marshaler&, GuestAddr) { return kENotImpl; }

u32 MfResamplerMft::process_message(Marshaler&, u32 message, u64 param) {
    std::lock_guard<std::mutex> lock(m_mu);
    switch (message) {
        case kMftMessageCommandFlush:
            m_core->flush();  // "COMMAND_FLUSH -> 00000000", "after flush out -> c00d6d72"
            return kSOk;
        case kMftMessageCommandDrain:
            m_core->drain();  // "COMMAND_DRAIN -> 00000000"; unconfigured: "-> 00000000"
            return kSOk;
        case kMftMessageNotifyBeginStreaming:
            // "unconfigured ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0) -> c00d6d60".
            return configured_locked() ? kSOk : kMfETransformTypeNotSet;
        case kMftMessageSetD3DManager:
            // Not Direct3D aware (Learn MFT_MESSAGE_SET_D3D_MANAGER).
            return param == 0 ? kSOk : kENotImpl;
        default:
            return kSOk;  // every other message, undefined values included ("undefined 0x7FFF, 0) -> 00000000")
    }
}

// ---- streaming -------------------------------------------------------------------------------

u32 MfResamplerMft::process_input(Marshaler& m, GuestAddr sample, u32) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!configured_locked()) return kMfETransformTypeNotSet;  // "unconfigured ProcessInput -> c00d6d60"
        if (sample == 0) return kEPointer;
        if (!m_core->accepting()) return kMfENotAccepting;  // "in 1 again before output -> c00d36b5"
    }
    MftInputSample in;
    const u32 rhr = mft_read_input_sample(rt(), m, sample, in);  // guest calls, no lock held
    if (rhr != kSOk) return rhr;
    std::lock_guard<std::mutex> lock(m_mu);
    if (!configured_locked()) return kMfETransformTypeNotSet;
    if (!m_core->accepting()) return kMfENotAccepting;
    if (!m_core->ready()) return kEFail;  // the host converter refused this conversion (logged)
    m_core->push(in.bytes, in.time, in.discontinuity);
    return kSOk;
}

u32 MfResamplerMft::process_output(Marshaler& m, u32, MftOutputBuffer& b, GuestAddr status) {
    if (status == 0) return kEPointer;
    u32 block = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!configured_locked()) return kMfETransformTypeNotSet;  // "unconfigured ProcessOutput -> c00d6d60"
        if (!m_core->output_due()) {
            m_core->release_input();
            return kMfETransformNeedMoreInput;  // "after in 0 out -> c00d6d72"
        }
        block = m_core->out_format().block();
    }
    if (b.sample == 0) return kEInvalidArg;  // caller-allocated output (no PROVIDES_SAMPLES)
    MftOutputTarget target;
    u32 hr = MftOutputTarget::open(rt(), m, b.sample, target);
    if (hr != kSOk) return hr;
    if (!target.has_buffer()) {
        target.close(m);
        return kEInvalidArg;
    }
    const u32 max_frames = block ? target.max_length() / block : 0;
    if (max_frames == 0) {
        target.close(m);
        return kMfEBufferTooSmall;
    }
    MftResamplerCore::Output out;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_core->output_due()) {
            target.close(m);
            return kMfETransformNeedMoreInput;
        }
        m_core->take(max_frames, out);  // "16-byte buffer out ... flags=0x1000000 ... frames=2"
    }
    GuestAddr data = 0;
    i32 pitch = 0;
    hr = target.lock(m, data, pitch);
    if (hr == kSOk) {
        if (!out.pcm.empty() && m.memory().write_bytes(data, out.pcm.data(), out.pcm.size()).is_err()) hr = kEPointer;
        const u32 uhr = target.unlock(m, hr == kSOk ? static_cast<u32>(out.pcm.size()) : 0);
        if (hr == kSOk) hr = uhr;
    }
    if (hr == kSOk) hr = target.set_time(m, out.time, out.duration);
    // "attrs=CleanPoint" on every output, "CleanPoint,Discontinuity" after a discontinuous input.
    if (hr == kSOk) hr = target.set_u32_attribute(m, MFSampleExtension_CleanPoint, 1);
    if (hr == kSOk && out.discontinuity) hr = target.set_u32_attribute(m, MFSampleExtension_Discontinuity, 1);
    target.close(m);
    if (hr != kSOk) {
        std::lock_guard<std::mutex> lock(m_mu);
        m_core->undo(out);
        return hr;
    }
    b.status = out.incomplete ? kMftOutputDataBufferIncomplete : 0u;
    b.events = 0;
    write_output_buffer(m, b);
    (void)m.write_u32(status, 0);  // "status=0x0"
    return kSOk;
}

// ---- IMediaObject ----------------------------------------------------------------------------

mfconv::AmMediaType MfResamplerMft::am_of(const mfconv::Items& t) {
    mfconv::AmMediaType am;
    am.major = mfguid::MFMediaType_Audio;
    am.subtype = mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{});
    // A partial type has no format ("GetInputType 0 -> ... Float fmt=GUID_NULL ... cb=0"); a
    // complete one the WAVEFORMATEX MFInitAMMediaTypeFromMFMediaType makes ("GetOutputType 2
    // -> ... fmt=WaveFormatEx ... cb=18 tag=0x3 ch=2 rate=48000 block=8 bits=32").
    if (!mfconv::get_u32(t, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND)) return am;
    mfconv::AmMediaType full;
    if (mfconv::am_from_items(t, MfGuid{}, 0, full) == kSOk) {
        full.temporal = 0;
        full.fixed_size = 0;   // "fixed=0 sample=0"
        full.sample_size = 0;
        return full;
    }
    return am;
}

// ---- MftDmoHost ----------------------------------------------------------------------------

u32 MfResamplerMft::dmo_types(bool input, std::vector<mfconv::AmMediaType>& out) {
    // Both lists exist before any type ("GetOutputType 0 before input -> 00000000";
    // "GetInputType 2 -> 80040206").
    out.clear();
    for (const auto& t : input ? input_list() : output_list()) out.push_back(am_of(t));
    return kSOk;
}

u32 MfResamplerMft::dmo_current(bool input, mfconv::AmMediaType& out) {
    std::lock_guard<std::mutex> lock(m_mu);
    const auto& cur = input ? m_in : m_out;
    if (!cur) return kDmoETypeNotSet;  // "GetInputCurrentType before set -> 80040203"
    out = am_of(*cur);
    return kSOk;
}

u32 MfResamplerMft::dmo_set_type(Marshaler&, bool input, const mfconv::AmMediaType& am, bool test_only) {
    if (am.major != mfguid::MFMediaType_Audio || am.format_type != mfguid::FORMAT_WaveFormatEx ||
        am.format.size() < mfconv::kWaveFormatExSize)
        return kDmoETypeNotAccepted;
    mfconv::Items items;
    if (mfconv::items_from_wave_format(am.format.data(), static_cast<u32>(am.format.size()), items) != kSOk)
        return kDmoETypeNotAccepted;
    if (!am.temporal) mfconv::put_u32(items, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
    vitreo::media::PcmFormat f;
    if (parse_type(items, f) != kSOk) return kDmoETypeNotAccepted;
    if (test_only) return kSOk;  // "GetInputCurrentType after TEST_ONLY -> 80040203"
    std::lock_guard<std::mutex> lock(m_mu);
    if (input) set_input_locked(std::move(items), false);
    else set_output_locked(std::move(items));
    return kSOk;
}

void MfResamplerMft::dmo_clear_type(bool input) {
    // "DMO SetInputType CLEAR -> 00000000", "GetOutputCurrentType after input CLEAR -> 00000000".
    std::lock_guard<std::mutex> lock(m_mu);
    if (input) set_input_locked(std::nullopt, false);
    else set_output_locked(std::nullopt);
}

u32 MfResamplerMft::dmo_size_info(bool input, u32& size, u32& lookahead, u32& alignment) {
    std::lock_guard<std::mutex> lock(m_mu);
    vitreo::media::PcmFormat f;
    const auto& cur = input ? m_in : m_out;
    if (!cur || parse_type(*cur, f) != kSOk) return kDmoETypeNotSet;  // "GetInputSizeInfo before set -> 80040203"
    size = f.block();  // "size=4 lookahead=0 align=1", "GetOutputSizeInfo -> 00000000 size=4 align=1"
    lookahead = 0;
    alignment = 1;
    return kSOk;
}

bool MfResamplerMft::dmo_configured() {
    std::lock_guard<std::mutex> lock(m_mu);
    return configured_locked();
}

bool MfResamplerMft::dmo_accepting() {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_core->accepting();  // "GetInputStatus -> flags=0x1"; "ProcessInput again before output -> 80040204"
}

u32 MfResamplerMft::dmo_input(Marshaler&, std::vector<u8> bytes, u32 flags, i64 time, i64) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!configured_locked()) return kDmoETypeNotSet;
    if (!m_core->accepting()) return kDmoENotAccepting;
    if (!m_core->ready()) return kEFail;  // the host converter refused this conversion (logged)
    std::optional<i64> t;
    if (flags & kDmoInputDataBufferTime) t = time;
    m_core->push(bytes, t, (flags & kDmoInputDataBufferDiscontinuity) != 0);
    return kSOk;
}

u32 MfResamplerMft::dmo_output(Marshaler&, u32 room, Output& out) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!configured_locked()) return kDmoETypeNotSet;
    if (!m_core->output_due()) {
        m_core->release_input();
        out.status = 0;
        return kSFalse;  // Learn: S_FALSE, no output was generated
    }
    const u32 block = m_core->out_format().block();
    const u32 frames = block ? room / block : 0;
    if (frames == 0) {
        out.status = kDmoOutputDataBufferIncomplete;
        out.status_only = true;
        return kSOk;
    }
    MftResamplerCore::Output o;
    m_core->take(frames, o);
    // "DMO ProcessOutput after 0 -> 00000000 status=0x0 flags=0x7 len=3640 time=0 len100=206349".
    out.status = kDmoOutputDataBufferSyncPoint | kDmoOutputDataBufferTimeLength;
    if (o.time) out.status |= kDmoOutputDataBufferTime;
    if (o.discontinuity) out.status |= kDmoOutputDataBufferDiscontinuity;
    if (o.incomplete) out.status |= kDmoOutputDataBufferIncomplete;
    out.time = o.time.value_or(0);
    out.length = o.duration;
    out.bytes = std::move(o.pcm);
    return kSOk;
}

void MfResamplerMft::dmo_output_undo() {
    std::lock_guard<std::mutex> lock(m_mu);
    m_core->undo_last();
}

bool MfResamplerMft::dmo_output_due() {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_core->output_due();
}

void MfResamplerMft::dmo_flush() {
    std::lock_guard<std::mutex> lock(m_mu);
    m_core->flush();  // "DMO Flush -> 00000000"
}

void MfResamplerMft::dmo_discontinuity() {
    // Learn IMediaObject::Discontinuity: output everything held, then a new stream.
    std::lock_guard<std::mutex> lock(m_mu);
    m_core->drain();  // "DMO Discontinuity -> 00000000"
}

// ---- IPropertyStore / IWMResamplerProps ------------------------------------------------------

u64 MfResamplerMft::call_property_store(u32 slot, Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const u32 pv_size = is64 ? 24 : 16;  // PROPVARIANT
    auto key_of = [&](GuestAddr at, MfGuid& g, u32& pid) {
        u8 raw[20];
        if (m.memory().read_bytes(at, raw, 20).is_err()) return false;
        std::memcpy(&g, raw, 16);
        std::memcpy(&pid, raw + 16, 4);
        return true;
    };
    auto write_pv = [&](GuestAddr at, u16 vt, const void* value, u32 n) {
        std::vector<u8> pv(pv_size, 0);
        std::memcpy(pv.data(), &vt, 2);
        if (value && n) std::memcpy(pv.data() + 8, value, n);
        (void)m.memory().write_bytes(at, pv.data(), pv_size);
    };
    switch (slot) {
        case kPsGetCount:
            if (m.arg_ptr(1) == 0) return kEPointer;
            (void)m.write_u32(m.arg_ptr(1), 3);  // "IPropertyStore GetCount -> 00000000 3"
            return kSOk;
        case kPsGetAt: {
            const u32 i = m.arg32(1);
            const GuestAddr out = m.arg_ptr(2);
            if (out == 0) return kEPointer;
            if (i >= 3) return kEInvalidArg;
            u8 raw[20];
            std::memcpy(raw, &kWmResampFmtid, 16);
            const u32 pid = i + 1;  // "IPropertyStore 0 {af1adc73-...} pid=1", "1 ... pid=2", "2 ... pid=3"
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
            if (g == kWmResampFmtid && pid == kPidFilterQuality) {
                std::lock_guard<std::mutex> lock(m_mu);
                const i32 q = m_quality;
                write_pv(out, kPvI4, &q, 4);  // "GetValue(MFPKEY_WMRESAMP_FILTERQUALITY) -> 00000000 VT_I4 30"
                return kSOk;
            }
            if (g == kWmResampFmtid && pid == kPidChannelMtx) {
                write_pv(out, kPvArray | kPvI4, nullptr, 0);  // "-> 00000000 8195 0": VT_ARRAY|VT_I4, no array
                return kSOk;
            }
            if (g == kWmResampFmtid && pid == kPidLowpassBandwidth) {
                const float z = 0.0f;
                write_pv(out, kPvR4, &z, 4);  // "-> 00000000 VT_R4 0"
                return kSOk;
            }
            write_pv(out, kPvEmpty, nullptr, 0);
            return kMfETransformPropertyPidNotRecognized;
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
            if (g != kWmResampFmtid || pid < 1 || pid > 3) return kMfETransformPropertyPidNotRecognized;
            if (pid == kPidFilterQuality) {
                if (vt != kPvI4) return kMfETransformPropertyVariantTypeWrong;  // "VT_UI4 30) -> c00d6d67"
                i32 q = 0;
                std::memcpy(&q, raw + 8, 4);
                if (q < 1) return kMfETransformPropertyValueOutOfRange;  // "SetValue(FILTERQUALITY, 0) -> c00d6d6b"
                std::lock_guard<std::mutex> lock(m_mu);
                m_quality = q;  // "(61) -> 00000000", "after -> VT_I4 61"
                m_filter = q;   // the filter from now on
                configure_locked();
                return kSOk;
            }
            if (pid == kPidLowpassBandwidth && vt != kPvR4) return kMfETransformPropertyVariantTypeWrong;  // "(LOWPASS_BANDWIDTH, 0) -> c00d6d67"
            if (pid == kPidChannelMtx && vt != (kPvArray | kPvR4)) return kMfETransformPropertyVariantTypeWrong;
            // A low-pass bandwidth or a matrix through the property store is
            // not recorded beyond the type checks above; refuse it loudly
            // (the matrix is reachable through IWMResamplerProps).
            std::lock_guard<std::mutex> lock(m_mu);
            log_unimplemented_once(pid == kPidLowpassBandwidth ? "MFPKEY_WMRESAMP_LOWPASS_BANDWIDTH" : "MFPKEY_WMRESAMP_CHANNELMTX");
            return kENotImpl;
        }
        case kPsCommit:
            return kENotImpl;
        default:
            return kENotImpl;
    }
}

u64 MfResamplerMft::call_resampler_props(u32 slot, Marshaler& m) {
    switch (slot) {
        case kRpSetHalfFilterLength: {
            // "SetHalfFilterLength(1 / 30 / 60 / 0 / 61 / -1) -> 00000000"; Learn's
            // range 1..60 sets the filter, other values are accepted and leave
            // it unchanged. MFPKEY_WMRESAMP_FILTERQUALITY keeps its own value
            // ("GetValue(MFPKEY_WMRESAMP_FILTERQUALITY) -> 00000000 VT_I4 30"
            // after SetHalfFilterLength(60)).
            const i32 v = static_cast<i32>(m.arg32(1));
            std::lock_guard<std::mutex> lock(m_mu);
            if (v >= 1 && v <= 60) {
                m_filter = v;
                configure_locked();
            }
            return kSOk;
        }
        case kRpSetUserChannelMtx: {
            const GuestAddr p = m.arg_ptr(1);
            std::lock_guard<std::mutex> lock(m_mu);
            // "SetUserChannelMtx(NULL) -> 80004005", "(2x6) -> 80004005" before any type: the
            // matrix's size is the types' channel counts.
            vitreo::media::PcmFormat in, out;
            if (p == 0 || !m_in || !m_out || parse_type(*m_in, in) != kSOk || parse_type(*m_out, out) != kSOk)
                return kEFail;
            std::vector<float> mtx(usize{in.channels} * out.channels);
            if (m.memory().read_bytes(p, reinterpret_cast<u8*>(mtx.data()), mtx.size() * 4).is_err()) return kEPointer;
            m_matrix = std::move(mtx);  // one row of input weights per output channel (wmcodecdsp.h ChMtxType)
            configure_locked();
            return kSOk;
        }
        default:
            return kENotImpl;
    }
}

}  // namespace vitreo::winapi::mft
