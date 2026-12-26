// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_audio_core.hpp"

#include <algorithm>

namespace vitreo::winapi::inline mft {

using vitreo::media::codec::AacTransportFramer;

// ---- configuration -------------------------------------------------------------

void MftAudioCore::reset_streaming() {
    m_mpeg.reset();
    if (m_transport) m_transport->reset();
    m_loas = {};
    m_units.clear();
    m_chunks.clear();
    m_disc_next_unit = false;
    m_time_next_unit.reset();
    m_synced = false;
    m_draining = false;
    m_pad_next = true;
    m_timing = {};
    m_undo = {};
    ++m_generation;
}

void MftAudioCore::set_stream(std::optional<MftAudioStream> s) {
    m_stream = std::move(s);
    m_transport.reset();
    if (m_stream && m_stream->transport != MftAudioStream::Transport::Raw)
        m_transport = std::make_unique<AacTransportFramer>(m_stream->transport == MftAudioStream::Transport::Adts
                                                               ? AacTransportFramer::Kind::Adts
                                                               : AacTransportFramer::Kind::Loas);
    m_decoder.reset();
    m_decoder_failed = false;
    reset_streaming();
}

void MftAudioCore::set_format(std::optional<MftAudioFormat> f) {
    if (m_format == f) return;
    m_format = f;
    m_decoder.reset();
    m_decoder_failed = false;
    m_chunks.clear();
    m_undo = {};
}

void MftAudioCore::flush() {
    if (m_decoder) m_decoder->reset();  // AudioConverterReset: its delay restarts too
    reset_streaming();
}

MftAudioRelease MftAudioCore::release_rule() const {
    if (m_profile.family == MftAudioFamily::Aac && m_stream && m_stream->transport != MftAudioStream::Transport::Raw)
        return m_profile.transport_release;
    return m_profile.release;
}

MftAudioTimeModel MftAudioCore::time_model() const {
    if (m_profile.family == MftAudioFamily::Aac && m_stream && m_stream->transport != MftAudioStream::Transport::Raw)
        return m_profile.transport_time_model;
    return m_profile.time_model;
}

// ---- input -------------------------------------------------------------------------

bool MftAudioCore::header_ready() const {
    if (m_transport) return m_transport->header_ready();
    if (m_profile.family != MftAudioFamily::Aac) return m_mpeg.header_ready();
    return false;
}

void MftAudioCore::extract() {
    auto add = [&](std::vector<u8> bytes) {
        m_units.push_back(Unit{std::move(bytes), m_disc_next_unit, m_time_next_unit});
        m_disc_next_unit = false;
        m_time_next_unit.reset();
    };
    if (m_transport) {
        while (auto f = m_transport->next_frame()) add(std::move(*f));
    } else if (m_profile.family != MftAudioFamily::Aac) {
        while (auto f = m_mpeg.next_frame()) add(std::move(*f));
    }
    // MP3: the first frame after a start or flush is decodable once the
    // following frame's header is in ("mp3_44s split 200 out 0" appears with
    // the first 200 bytes of AU 1).
    if (release_rule() == MftAudioRelease::AfterFirstSync && !m_synced && !m_units.empty() &&
        (m_units.size() >= 2 || header_ready()))
        m_synced = true;
}

void MftAudioCore::push(std::span<const u8> bytes, std::optional<i64> time, bool discontinuity) {
    if (discontinuity) m_disc_next_unit = true;
    if (time) {
        if (time_model() == MftAudioTimeModel::LatestInput) m_timing.pending = time;
        else m_time_next_unit = time;
    }
    if (bytes.empty()) return;
    if (m_profile.family == MftAudioFamily::Aac && !m_transport) {
        m_units.push_back(Unit{std::vector<u8>(bytes.begin(), bytes.end()), m_disc_next_unit, m_time_next_unit});
        m_disc_next_unit = false;
        m_time_next_unit.reset();
        return;
    }
    if (m_transport) m_transport->push(bytes);
    else m_mpeg.push(bytes);
    extract();
}

usize MftAudioCore::released() const {
    if (m_units.empty()) return 0;
    switch (release_rule()) {
        case MftAudioRelease::Immediate:
            return m_units.size();
        case MftAudioRelease::AfterFirstSync:
            return m_synced || m_draining ? m_units.size() : 0;
        case MftAudioRelease::AfterNextUnit:
            return m_draining ? m_units.size() : m_units.size() - 1;
    }
    return 0;
}

bool MftAudioCore::output_ready() const { return !m_chunks.empty() || released() > 0; }

bool MftAudioCore::frames_buffered() const { return !m_chunks.empty() || !m_units.empty(); }

// ---- decoding ------------------------------------------------------------------------

bool MftAudioCore::payloads(const Unit& u, std::vector<std::vector<u8>>& out) {
    out.clear();
    if (!m_transport) {
        out.push_back(u.bytes);
        return true;
    }
    if (m_stream->transport == MftAudioStream::Transport::Adts) {
        const auto h = vitreo::media::codec::parse_adts(u.bytes);
        if (!h) return false;
        const auto p = vitreo::media::codec::adts_payloads(u.bytes, *h);
        if (!p) return false;
        for (const auto& s : *p) out.emplace_back(s.begin(), s.end());
        return true;
    }
    auto p = vitreo::media::codec::loas_payloads(u.bytes, m_loas);
    if (!p) return false;
    out = std::move(*p);
    return true;
}

bool MftAudioCore::ensure_decoder(const Unit& u, std::string& why) {
    if (m_decoder) return true;
    if (m_decoder_failed || !m_format || !m_stream) return false;
    vitreo::media::AudioDecoderConfig cfg;
    cfg.output = m_format->sample;
    u16 native = 0;
    if (m_profile.family == MftAudioFamily::Aac) {
        cfg.codec = vitreo::media::AudioCodec::Aac;
        std::vector<u8> asc = m_stream->asc;
        if (asc.empty() && m_stream->transport == MftAudioStream::Transport::Adts) {
            if (auto h = vitreo::media::codec::parse_adts(u.bytes)) asc = vitreo::media::codec::build_asc(vitreo::media::codec::asc_from_adts(*h));
        } else if (asc.empty() && m_loas.config) {
            asc = vitreo::media::codec::build_asc(*m_loas.config);
        }
        const auto parsed = vitreo::media::codec::parse_asc(asc);
        if (!parsed) {
            why = "AudioSpecificConfig unparsable";
            m_decoder_failed = true;
            return false;
        }
        cfg.audio_specific_config = asc;
        native = parsed->channel_configuration ? vitreo::media::codec::aac_channel_count(parsed->channel_configuration)
                                               : parsed->pce_channels;
        if (parsed->ps && native == 1) native = 2;
        if (native > 2 && parsed->channel_configuration) {
            if (auto map = vitreo::media::codec::aac_channel_map(parsed->channel_configuration)) cfg.wave_channel_mask = map->wave_mask;
        }
        m_samples_per_unit = parsed->frame_length * (parsed->sbr || parsed->ps ? 2u : 1u);
        m_layer3 = false;
    } else {
        if (u.bytes.size() < 4) return false;
        const auto h = vitreo::media::codec::parse_mpeg_audio_header(std::span<const u8, 4>(u.bytes.data(), 4));
        if (!h) return false;
        cfg.codec = h->layer == 1 ? vitreo::media::AudioCodec::MpegLayer1
                    : h->layer == 2 ? vitreo::media::AudioCodec::MpegLayer2
                                    : vitreo::media::AudioCodec::MpegLayer3;
        cfg.sample_rate = h->sample_rate;
        cfg.channels = h->channels;
        native = h->channels;
        m_samples_per_unit = h->samples;
        m_layer3 = h->layer == 3;
    }
    if (m_format->channels != native) cfg.output_channels = m_format->channels;
    m_decoder = vitreo::media::create_audio_decoder(cfg, why);
    if (!m_decoder) {
        m_decoder_failed = true;
        return false;
    }
    return true;
}

bool MftAudioCore::decode_released(std::string& why) {
    usize n = released();
    bool failed = false;
    std::vector<std::vector<u8>> parts;
    while (n-- > 0) {
        Unit u = std::move(m_units.front());
        m_units.pop_front();
        if (!payloads(u, parts)) continue;  // a damaged frame is dropped
        if (!ensure_decoder(u, why)) {
            failed = failed || m_decoder_failed;
            continue;
        }
        Chunk c;
        c.disc = u.disc;
        // NextUnitLessDuration reads the releasing unit's time (none when a
        // drain released this one); OwnUnit the unit's own.
        const std::optional<i64> next_time = m_units.empty() ? std::nullopt : m_units.front().time;
        for (const auto& p : parts) {
            std::vector<u8> pcm;
            u32 frames = 0;
            if (!m_decoder->decode(p, pcm, frames)) continue;  // corrupt payload: nothing output
            if (m_pad_next) {
                // The samples AudioToolbox
                // trimmed beyond Windows' own decoder delay, as silence.
                m_pad_next = false;
                const u32 windows_delay = m_layer3 ? m_profile.windows_delay_layer3 : 0;
                const u32 target = m_samples_per_unit > windows_delay ? m_samples_per_unit - windows_delay : 0;
                if (frames < target) {
                    const u8 silence = m_format->sample == vitreo::media::SampleFormat::Pcm8 ? 0x80 : 0x00;
                    pcm.insert(pcm.begin(), usize{target - frames} * m_format->block, silence);
                    frames = target;
                }
            }
            c.pcm.insert(c.pcm.end(), pcm.begin(), pcm.end());
            c.frames += frames;
        }
        if (time_model() == MftAudioTimeModel::OwnUnit && !m_units.empty()) c.time = u.time;
        if (time_model() == MftAudioTimeModel::NextUnitLessDuration) {
            if (!m_units.empty() && next_time) c.time = *next_time - hns(c.frames);
            c.own_time = u.time;
        }
        if (c.frames) m_chunks.push_back(std::move(c));
    }
    return !failed;
}

i64 MftAudioCore::hns(u64 frames) const {
    const u64 rate = m_format && m_format->rate ? m_format->rate : 1;
    const u64 n = frames * 10'000'000ull;
    return static_cast<i64>(m_profile.rounding == MftAudioRounding::Nearest ? (n + rate / 2) / rate : n / rate);
}

MftAudioCore::Take MftAudioCore::take(u32 capacity, bool split, MftAudioOutput& out, std::string& why) {
    out = MftAudioOutput{};
    if (!m_format || m_format->block == 0) return Take::NeedMoreInput;
    const bool ok = decode_released(why);
    if (m_chunks.empty()) return ok ? Take::NeedMoreInput : Take::DecoderFailed;
    const u32 block = m_format->block;
    if (capacity < block || (!split && m_chunks.front().pcm.size() > capacity)) return Take::TooSmall;

    m_undo = Undo{};
    m_undo.generation = m_generation;
    m_undo.timing = m_timing;
    bool disc = false;
    const std::optional<i64> head_time = m_chunks.front().time;
    const std::optional<i64> head_own_time = m_chunks.front().own_time;
    // The first decoded frame, split at a whole sample frame when it does not fit.
    {
        Chunk& head = m_chunks.front();
        m_undo.removed.push_back(head);
        if (head.pcm.size() > capacity) {
            const u32 frames = capacity / block;
            out.pcm.assign(head.pcm.begin(), head.pcm.begin() + static_cast<std::ptrdiff_t>(usize{frames} * block));
            out.frames = frames;
            disc = head.disc;
            head.pcm.erase(head.pcm.begin(), head.pcm.begin() + static_cast<std::ptrdiff_t>(usize{frames} * block));
            head.frames -= frames;
            head.disc = false;
            m_undo.head_remainder = true;
        } else {
            out.pcm = std::move(head.pcm);
            out.frames = head.frames;
            disc = head.disc;
            m_chunks.pop_front();
        }
    }
    // OwnFrames: the output's duration is the sum of its frames' own.
    i64 own_duration = hns(out.frames);
    const u32 reserve = m_profile.pack_reserve;
    const auto room_left = [&] { return capacity > out.pcm.size() ? capacity - static_cast<u32>(out.pcm.size()) : 0u; };
    if (m_profile.pack_frames && !m_undo.head_remainder) {
        while (!m_chunks.empty() && out.pcm.size() + m_chunks.front().pcm.size() <= capacity &&
               (reserve == 0 || room_left() >= reserve)) {
            Chunk& c = m_chunks.front();
            m_undo.removed.push_back(c);
            out.pcm.insert(out.pcm.end(), c.pcm.begin(), c.pcm.end());
            out.frames += c.frames;
            own_duration += hns(c.frames);
            disc = disc || c.disc;
            m_chunks.pop_front();
        }
    }
    m_undo.valid = true;

    // Time and duration.
    if (time_model() == MftAudioTimeModel::LatestInput) {
        if (m_timing.pending) {
            m_timing.anchor = m_timing.pending;
            m_timing.pending.reset();
            m_timing.cum = 0;
        }
    } else if (head_time) {
        m_timing.anchor = head_time;
        m_timing.cum = 0;
        m_timing.cum_hns = 0;
    } else if (!m_timing.anchor && head_own_time) {
        m_timing.anchor = head_own_time;
        m_timing.cum = 0;
        m_timing.cum_hns = 0;
    }
    const bool by_duration = time_model() == MftAudioTimeModel::NextUnitLessDuration;
    if (m_timing.anchor) out.time = *m_timing.anchor + (by_duration ? m_timing.cum_hns : hns(m_timing.cum));
    out.duration = m_profile.duration == MftAudioDuration::OwnFrames ? own_duration
                                                                      : hns(m_timing.cum + out.frames) - hns(m_timing.cum);
    m_timing.cum += out.frames;
    m_timing.cum_hns += out.duration;

    switch (m_profile.discontinuity) {
        case MftAudioDiscontinuity::None:
            break;
        case MftAudioDiscontinuity::Always:
            out.discontinuity = disc ? 1u : 0u;
            break;
        case MftAudioDiscontinuity::NextOutput:
            if (m_timing.disc_carry) out.discontinuity = 1u;
            m_timing.disc_carry = disc;
            break;
    }
    const bool transport = m_stream && m_stream->transport != MftAudioStream::Transport::Raw;
    out.incomplete = (transport ? m_profile.transport_incomplete_flag : m_profile.incomplete_flag) && frames_buffered() &&
                     (reserve == 0 || room_left() < reserve);
    return Take::Ok;
}

void MftAudioCore::undo_take() {
    if (!m_undo.valid || m_undo.generation != m_generation) return;
    if (m_undo.head_remainder && !m_chunks.empty()) m_chunks.pop_front();
    for (auto it = m_undo.removed.rbegin(); it != m_undo.removed.rend(); ++it) m_chunks.push_front(std::move(*it));
    m_timing = m_undo.timing;
    m_undo = {};
}

}  // namespace vitreo::winapi::mft
