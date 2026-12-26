// Test helper: drives an audio decoder MFT through its IMFTransform slots
// exactly as the winoracle probes do (tools/oracle_probe/
// mf_audio_mft_probe.c: aac_type / mp3_type, out_list_row, audio_hook, feed,
// drain_audio, flush_log, run_streams, section_state, section_messages,
// section_drain_flush; mf_m3_decoder_probe.c: mpeg_type, section_mpeg_types,
// aac_51_tones, aac_queue_depth; mf_probe_common.h: dump_attrs,
// type_subtypes_row, status_rows, stream_info_rows, pull_outputs), over the
// in-tree test media, printing rows in the probes' grammar so a test compares
// whole recorded sections literally.
#pragma once

#include "mft_stream_driver.hpp"

#include "winapi/media/mft/mft_audio_decoder.hpp"
#include "winapi/media/mft/mft_audio_profile.hpp"

#include <cmath>
#include <cstring>

namespace vitreo::winapi::mftest {

/// The probes' Stream table rows.
struct AudioStreamSpec {
    const char* file;
    u32 rate, channels, payload, fpp;
};

class MftAudioFixture : public MftFixture {
protected:
    using Lines = std::vector<std::string>;

    static constexpr MfGuid raw_aac1() {
        MfGuid g = mfguid::MFAudioFormat_Base;
        g.data1 = 0x00FF;
        return g;
    }

    GuestAddr make_audio(const MftAudioProfile& p) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(MfAudioDecoderMft::create(mgr, p, marshaler, mft::IID_IMFTransform, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    Recording m0_audio() { return Recording::load("mf_audio_mft_probe", is64 ? 64 : 32); }

    // ---- names (mf_probe_common.h guid_name, as the probes print them) -------------
    static std::string name_of(const MfGuid& g) {
        static const std::vector<std::pair<MfGuid, const char*>> names = {
            {mfguid::MF_MT_MAJOR_TYPE, "MF_MT_MAJOR_TYPE"}, {mfguid::MF_MT_SUBTYPE, "MF_MT_SUBTYPE"},
            {mfguid::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, "MF_MT_AUDIO_AVG_BYTES_PER_SECOND"},
            {mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT, "MF_MT_AUDIO_BLOCK_ALIGNMENT"},
            {mfguid::MF_MT_AUDIO_NUM_CHANNELS, "MF_MT_AUDIO_NUM_CHANNELS"},
            {mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, "MF_MT_AUDIO_SAMPLES_PER_SECOND"},
            {mfguid::MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, "MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION"},
            {mfguid::MF_MT_AUDIO_PREFER_WAVEFORMATEX, "MF_MT_AUDIO_PREFER_WAVEFORMATEX"},
            {mfguid::MF_MT_USER_DATA, "MF_MT_USER_DATA"}, {mfguid::MF_MT_AAC_PAYLOAD_TYPE, "MF_MT_AAC_PAYLOAD_TYPE"},
            {mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE, "MF_MT_AUDIO_BITS_PER_SAMPLE"},
            {mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, "MF_MT_ALL_SAMPLES_INDEPENDENT"},
            {mfguid::MF_MT_AUDIO_CHANNEL_MASK, "MF_MT_AUDIO_CHANNEL_MASK"},
            {mfguid::MF_MT_AUDIO_VALID_BITS_PER_SAMPLE, "MF_MT_AUDIO_VALID_BITS_PER_SAMPLE"},
            {mfguid::MF_MT_FIXED_SIZE_SAMPLES, "MF_MT_FIXED_SIZE_SAMPLES"}, {mfguid::MF_MT_SAMPLE_SIZE, "MF_MT_SAMPLE_SIZE"},
            {mft::MF_MT_COMPRESSED, "MF_MT_COMPRESSED"},
            {mfguid::MFMediaType_Audio, "MFMediaType_Audio"}, {mft::MFAudioFormat_AAC, "MFAudioFormat_AAC"},
            {mft::MFAudioFormat_ADTS, "MFAudioFormat_ADTS"}, {mft::MFAudioFormat_MP3, "MFAudioFormat_MP3"},
            {mft::MFAudioFormat_Float, "MFAudioFormat_Float"}, {mft::MFAudioFormat_PCM, "MFAudioFormat_PCM"},
            // mf_probe_common.h names this GUID by its video FOURCC alias first.
            {mft::MFAudioFormat_MPEG, "MFVideoFormat_D16"},
            {mft::CODECAPI_AVDecAudioDualMono, "CODECAPI_AVDecAudioDualMono"},
            {mft::CODECAPI_AVDecAudioDualMonoReproMode, "CODECAPI_AVDecAudioDualMonoReproMode"},
            {mft::CODECAPI_AVDecCommonMeanBitRate, "CODECAPI_AVDecCommonMeanBitRate"},
            {mft::MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE, "MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE"},
        };
        for (const auto& [k, n] : names)
            if (k == g) return n;
        MfGuid base = mfguid::MFAudioFormat_Base;
        base.data1 = g.data1;
        if (base == g) return "base-tag-" + std::to_string(g.data1);
        return "unnamed";
    }
    static std::string value_text(const mfconv::Items& items, const MfGuid& key) {
        const auto* it = mfconv::find(items, key);
        if (it && it->vt == kVtClsid) {
            const std::string n = name_of(it->guid);
            return "guid=" + n;
        }
        return attr_text(items, key);
    }
    /// dump_attrs: "<prefix> count -> 00000000 N" and one row per item in
    /// the store's enumeration order.
    Lines dump_attrs(const std::string& prefix, const mfconv::Items& items) {
        Lines r{prefix + " count -> 00000000 " + std::to_string(items.size())};
        for (const auto& it : items) r.push_back(prefix + " " + name_of(it.key) + " -> 00000000 " + value_text(items, it.key));
        return r;
    }
    /// The items of a type in the order IMFAttributes::GetItemByIndex gives them.
    mfconv::Items enumerated(GuestAddr type) {
        const auto all = mgr.table().find_as<MfAttributeObject>(type)->attrs.items();
        const GuestAddr n = alloc(4);
        EXPECT_EQ(hr(MfIface::MediaType, type, 30, {n}), S_OK_HR);  // GetCount
        mfconv::Items out;
        for (u32 i = 0; i < rd32(n); ++i) {
            const GuestAddr key = alloc(16);
            EXPECT_EQ(hr(MfIface::MediaType, type, 31, {i, key, 0}), S_OK_HR);  // GetItemByIndex(i, &key, NULL)
            MfGuid g;
            std::memcpy(&g, read_bytes(key, 16).data(), 16);
            for (const auto& it : all)
                if (it.key == g) out.push_back(it);
        }
        return out;
    }

    // ---- types (mf_audio_mft_probe aac_type / mp3_type, M3 mpeg_type) ---------------
    GuestAddr aac_type(const AudioStreamSpec& st, const std::vector<u8>& cfg, int ud_mode, u32 pli, bool bad_sfi) {
        mfconv::Items t;
        mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
        mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, mft::MFAudioFormat_AAC);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, st.rate);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_NUM_CHANNELS, st.channels);
        mfconv::put_u32(t, mfguid::MF_MT_AAC_PAYLOAD_TYPE, st.payload);
        mfconv::put_u32(t, mfguid::MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, pli);
        if (ud_mode != 0) {
            std::vector<u8> ud(12, 0);
            ud[0] = static_cast<u8>(st.payload);
            ud[2] = static_cast<u8>(pli);
            if (!cfg.empty() && ud_mode != 2) {
                std::vector<u8> asc = cfg;
                if (bad_sfi && asc.size() >= 2) {
                    asc[0] = static_cast<u8>((asc[0] & 0xF8) | 0x07);
                    asc[1] = static_cast<u8>((asc[1] & 0x7F) | 0x80);
                }
                ud.insert(ud.end(), asc.begin(), asc.end());
            }
            mfconv::put_blob(t, mfguid::MF_MT_USER_DATA, ud);
        }
        return new_type(t);
    }
    GuestAddr mp3_type(u32 rate, u32 ch, bool with_ud, const MfGuid& sub = mft::MFAudioFormat_MP3) {
        mfconv::Items t;
        mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
        mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, sub);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_NUM_CHANNELS, ch);
        if (with_ud) {
            // MPEGLAYER3WAVEFORMAT after WAVEFORMATEX: wID 1, fdwFlags 2 (PADDING_OFF), nBlockSize 417, nFramesPerBlock 1, nCodecDelay 0.
            std::vector<u8> ud = {1, 0, 2, 0, 0, 0, 0xA1, 0x01, 1, 0, 0, 0};
            mfconv::put_blob(t, mfguid::MF_MT_USER_DATA, ud);
        }
        return new_type(t);
    }
    GuestAddr mpeg_type(u32 rate, u32 ch, u16 layer, u32 bitrate) {
        mfconv::Items t;
        mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
        mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, mft::MFAudioFormat_MPEG);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_NUM_CHANNELS, ch);
        if (layer) {
            // MPEG1WAVEFORMAT after WAVEFORMATEX: fwHeadLayer, dwHeadBitrate, fwHeadMode (ACM_MPEG_SINGLECHANNEL 8 / _STEREO 1), ...
            std::vector<u8> ud(22, 0);
            const u16 mode = ch == 1 ? 8 : 1;
            std::memcpy(ud.data(), &layer, 2);
            std::memcpy(ud.data() + 2, &bitrate, 4);
            std::memcpy(ud.data() + 6, &mode, 2);
            mfconv::put_blob(t, mfguid::MF_MT_USER_DATA, ud);
        }
        return new_type(t);
    }
    /// stream_type: AAC user data + ASC, profile 0x29; MP3/MPEG plain.
    GuestAddr stream_type(const MftAudioProfile& p, const AudioStreamSpec& st, const mediatest::EsStream& ms) {
        if (p.family == MftAudioFamily::Aac) return aac_type(st, ms.config, 1, 0x29, false);
        return mp3_type(st.rate, st.channels, false,
                        p.family == MftAudioFamily::Mpeg ? mft::MFAudioFormat_MPEG : mft::MFAudioFormat_MP3);
    }
    u32 configure_audio(const MftAudioProfile& p, GuestAddr t, const AudioStreamSpec& st, const mediatest::EsStream& ms) {
        const u32 h = set_input(t, stream_type(p, st, ms));
        if (h != S_OK_HR) return h;
        return set_output_subtype(t, nullptr);
    }

    // ---- type rows -------------------------------------------------------------------
    static std::string short_sub(const MfGuid& g) {
        const std::string n = name_of(g);
        if (n.rfind("MFAudioFormat_", 0) == 0 || n.rfind("MFVideoFormat_", 0) == 0) return n.substr(14);
        return n;
    }
    /// out_list_row.
    Lines out_list_rows(GuestAddr t, const std::string& prefix) {
        Lines r;
        for (u32 i = 0; i < 16; ++i) {
            const GuestAddr o = out_ptr();
            const u32 h = T(t, kTGetOutputAvailableType, {0, i, o});
            if (h != S_OK_HR) {
                r.push_back(prefix + " output available " + std::to_string(i) + " -> " + hex8(h));
                break;
            }
            const GuestAddr mt = static_cast<GuestAddr>(rd_ptr(o));
            const auto it = items_of(mt);
            auto u = [&](const MfGuid& k) { return mfconv::get_u32(it, k).value_or(0); };
            char b[240];
            std::snprintf(b, sizeof b, "%s out %u -> 00000000 %s rate=%u ch=%u bits=%u block=%u avg=%u mask=0x%x indep=%u prefer_wfx=%u",
                          prefix.c_str(), i, short_sub(mfconv::get_guid(it, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{})).c_str(),
                          u(mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND), u(mfguid::MF_MT_AUDIO_NUM_CHANNELS),
                          u(mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE), u(mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT),
                          u(mfguid::MF_MT_AUDIO_AVG_BYTES_PER_SECOND), u(mfguid::MF_MT_AUDIO_CHANNEL_MASK),
                          u(mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT), u(mfguid::MF_MT_AUDIO_PREFER_WAVEFORMATEX));
            r.push_back(b);
            (void)release(MfIface::MediaType, mt);
        }
        return r;
    }
    /// type_subtypes_row (input) + dump_available (input).
    Lines input_type_rows(GuestAddr t, const std::string& prefix) {
        Lines r;
        std::string list;
        u32 i = 0, last = S_OK_HR;
        std::vector<mfconv::Items> types;
        for (; i < 32; ++i) {
            const GuestAddr o = out_ptr();
            const u32 h = T(t, kTGetInputAvailableType, {0, i, o});
            if (h != S_OK_HR) {
                last = h;
                break;
            }
            const GuestAddr mt = static_cast<GuestAddr>(rd_ptr(o));
            types.push_back(enumerated(mt));
            list += (i ? "," : "") + short_sub(mfconv::get_guid(types.back(), mfguid::MF_MT_SUBTYPE).value_or(MfGuid{}));
            (void)release(MfIface::MediaType, mt);
        }
        r.push_back(prefix + " input types -> " + hex8(last) + " count=" + std::to_string(i) + " [" + list + "]");
        for (u32 k = 0; k < types.size(); ++k) {
            const auto d = dump_attrs(prefix + " in " + std::to_string(k), types[k]);
            r.insert(r.end(), d.begin(), d.end());
        }
        r.push_back(prefix + " input available " + std::to_string(types.size()) + " -> " + hex8(last));
        return r;
    }
    std::optional<mfconv::Items> current_enumerated(GuestAddr t, bool input) {
        const GuestAddr o = out_ptr();
        if (T(t, input ? kTGetInputCurrentType : kTGetOutputCurrentType, {0, o}) != S_OK_HR) return std::nullopt;
        const GuestAddr mt = static_cast<GuestAddr>(rd_ptr(o));
        auto items = enumerated(mt);
        (void)release(MfIface::MediaType, mt);
        return items;
    }

    // ---- state machine and messages (section_state / status_rows / stream_info_rows) ------
    static std::string flags_text(u32 f, const std::vector<std::pair<u32, const char*>>& names) {
        if (!f) return "0";
        std::string s;
        u32 rest = f;
        for (const auto& [v, n] : names) {
            if ((rest & v) == v) {
                s += (s.empty() ? "" : "|") + std::string(n);
                rest &= ~v;
            }
        }
        if (rest) {
            char b[16];
            std::snprintf(b, sizeof b, "0x%x", rest);
            s += (s.empty() ? "" : "|") + std::string(b);
        }
        return s;
    }
    Lines status_rows(GuestAddr t, const std::string& pre) {
        Lines r;
        const GuestAddr f = alloc(4);
        fill(f, 4, 0);
        u32 h = T(t, kTGetInputStatus, {0, f});
        r.push_back(pre + " GetInputStatus -> " + hex8(h) + " " +
                    flags_text(h == S_OK_HR ? rd32(f) : 0, {{kMftInputStatusAcceptData, "MFT_INPUT_STATUS_ACCEPT_DATA"}}));
        fill(f, 4, 0);
        h = T(t, kTGetOutputStatus, {f});
        r.push_back(pre + " GetOutputStatus -> " + hex8(h) + " " +
                    flags_text(h == S_OK_HR ? rd32(f) : 0, {{kMftOutputStatusSampleReady, "MFT_OUTPUT_STATUS_SAMPLE_READY"}}));
        return r;
    }
    Lines stream_info_rows(GuestAddr t, const std::string& pre) {
        static const std::vector<std::pair<u32, const char*>> in_flags = {
            {kMftInputStreamWholeSamples, "MFT_INPUT_STREAM_WHOLE_SAMPLES"},
            {kMftInputStreamSingleSamplePerBuffer, "MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER"},
            {kMftInputStreamFixedSampleSize, "MFT_INPUT_STREAM_FIXED_SAMPLE_SIZE"},
            {kMftInputStreamHoldsBuffers, "MFT_INPUT_STREAM_HOLDS_BUFFERS"},
        };
        static const std::vector<std::pair<u32, const char*>> out_flags = {
            {kMftOutputStreamWholeSamples, "MFT_OUTPUT_STREAM_WHOLE_SAMPLES"},
            {kMftOutputStreamSingleSamplePerBuffer, "MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER"},
            {kMftOutputStreamFixedSampleSize, "MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE"},
        };
        Lines r;
        const GuestAddr ii = alloc(24), oi = alloc(12);
        fill(ii, 24, 0xCC);
        fill(oi, 12, 0xCC);
        u32 h = T(t, kTGetInputStreamInfo, {0, ii});
        if (h == S_OK_HR) {
            char b[300];
            std::snprintf(b, sizeof b, "%s GetInputStreamInfo -> 00000000 latency=%lld flags=%s size=%u lookahead=%u align=%u",
                          pre.c_str(), static_cast<long long>(rd64(ii)), flags_text(rd32(ii + 8), in_flags).c_str(),
                          rd32(ii + 12), rd32(ii + 16), rd32(ii + 20));
            r.push_back(b);
        } else {
            r.push_back(pre + " GetInputStreamInfo -> " + hex8(h));
        }
        h = T(t, kTGetOutputStreamInfo, {0, oi});
        if (h == S_OK_HR) {
            char b[300];
            std::snprintf(b, sizeof b, "%s GetOutputStreamInfo -> 00000000 flags=%s size=%u align=%u", pre.c_str(),
                          flags_text(rd32(oi), out_flags).c_str(), rd32(oi + 4), rd32(oi + 8));
            r.push_back(b);
        } else {
            r.push_back(pre + " GetOutputStreamInfo -> " + hex8(h));
        }
        return r;
    }
    /// section_state: the three states, then the args rows.
    Lines state_rows(const MftAudioProfile& p, const std::string& name, const AudioStreamSpec& st) {
        const auto& ms = mediatest::cached(st.file);
        Lines r;
        for (int k = 0; k < 3; ++k) {
            const std::string pre = name + " " + (k == 0 ? "unconfigured" : k == 1 ? "input-only" : "configured");
            const GuestAddr t = make_audio(p);
            if (k >= 1) (void)set_input(t, stream_type(p, st, ms));
            if (k == 2) (void)set_output_subtype(t, nullptr);
            auto a = status_rows(t, pre);
            r.insert(r.end(), a.begin(), a.end());
            a = stream_info_rows(t, pre);
            r.insert(r.end(), a.begin(), a.end());
            const GuestAddr smp = au_sample(ms, 0, 0);
            r.push_back(pre + " ProcessInput AU 0 -> " + hex8(process_input(t, smp)));
            (void)release(MfIface::Sample, smp);
            r.push_back(pre + " ProcessOutput (NULL sample) -> " + hex8(process_output(t, 0).first));
            std::vector<u64> bounds{};
            push64(bounds, 0);
            push64(bounds, 1000000);
            r.push_back(pre + " SetOutputBounds(0, 1000000) -> " + hex8(T(t, kTSetOutputBounds, bounds)));
            EXPECT_EQ(release(MfIface::Transform, t), 0u);
        }
        const GuestAddr t = make_audio(p);
        (void)configure_audio(p, t, st, ms);
        const u32 sz = is64 ? 32 : 16;
        const GuestAddr db = alloc(2 * sz), status = out_ptr();
        fill(db, 2 * sz, 0);
        r.push_back(name + " args ProcessOutput count 0 -> " + hex8(T(t, kTProcessOutput, {0, 0, db, status})));
        r.push_back(name + " args ProcessOutput count 2 -> " + hex8(T(t, kTProcessOutput, {0, 2, db, status})));
        const GuestAddr empty = new_sample();
        r.push_back(name + " args ProcessOutput sample with no buffers -> " + hex8(process_output(t, empty).first));
        r.push_back(name + " args ProcessInput NULL sample -> " + hex8(T(t, kTProcessInput, {0, 0, 0})));
        r.push_back(name + " args ProcessInput sample with no buffers -> " + hex8(process_input(t, empty)));
        (void)release(MfIface::Sample, empty);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        return r;
    }
    Lines message_rows(const MftAudioProfile& p, const std::string& name, const AudioStreamSpec& st) {
        static const std::pair<u32, const char*> msgs[] = {
            {kMftMessageNotifyBeginStreaming, "MFT_MESSAGE_NOTIFY_BEGIN_STREAMING"},
            {kMftMessageNotifyEndStreaming, "MFT_MESSAGE_NOTIFY_END_STREAMING"},
            {kMftMessageNotifyEndOfStream, "MFT_MESSAGE_NOTIFY_END_OF_STREAM"},
            {kMftMessageNotifyStartOfStream, "MFT_MESSAGE_NOTIFY_START_OF_STREAM"},
            {kMftMessageNotifyReleaseResources, "MFT_MESSAGE_NOTIFY_RELEASE_RESOURCES"},
            {kMftMessageNotifyReacquireResources, "MFT_MESSAGE_NOTIFY_REACQUIRE_RESOURCES"},
            {kMftMessageNotifyEvent, "MFT_MESSAGE_NOTIFY_EVENT"},
            {kMftMessageCommandFlush, "MFT_MESSAGE_COMMAND_FLUSH"},
            {kMftMessageCommandDrain, "MFT_MESSAGE_COMMAND_DRAIN"},
            {kMftMessageCommandMarker, "MFT_MESSAGE_COMMAND_MARKER"},
            {kMftMessageCommandTick, "MFT_MESSAGE_COMMAND_TICK"},
            {kMftMessageSetD3DManager, "MFT_MESSAGE_SET_D3D_MANAGER"},
            {kMftMessageDropSamples, "MFT_MESSAGE_DROP_SAMPLES"},
            {kMftMessageCommandSetOutputStreamState, "MFT_MESSAGE_COMMAND_SET_OUTPUT_STREAM_STATE"},
            {kMftMessageCommandFlushOutputStream, "MFT_MESSAGE_COMMAND_FLUSH_OUTPUT_STREAM"},
            {0x7FFF, "undefined 0x7FFF"},
        };
        const auto& ms = mediatest::cached(st.file);
        Lines r;
        for (int k = 0; k < 3; ++k) {
            const std::string pre = name + " " + (k == 0 ? "unconfigured" : k == 1 ? "input-only" : "configured");
            const GuestAddr t = make_audio(p);
            if (k >= 1) (void)set_input(t, stream_type(p, st, ms));
            if (k == 2) (void)set_output_subtype(t, nullptr);
            for (const auto& [msg, mname] : msgs) {
                if (msg == kMftMessageNotifyEvent) {
                    const GuestAddr ev = out_ptr();
                    EXPECT_EQ(mgr.events().create_event(marshaler, 0, put_guid(MfGuid{}), 0, 0, ev), S_OK_HR);
                    const GuestAddr e = static_cast<GuestAddr>(rd_ptr(ev));
                    r.push_back(pre + " ProcessMessage(" + mname + ", event) -> " + hex8(T(t, kTProcessMessage, {msg, e})));
                    (void)release(MfIface::MediaEvent, e);
                    continue;
                }
                r.push_back(pre + " ProcessMessage(" + mname + ", 0) -> " + hex8(T(t, kTProcessMessage, {msg, 0})));
                if (msg == kMftMessageCommandDrain || msg == kMftMessageCommandMarker || msg == kMftMessageCommandTick ||
                    msg == kMftMessageDropSamples || msg == kMftMessageCommandSetOutputStreamState ||
                    msg == kMftMessageCommandFlushOutputStream || msg == 0x7FFF)
                    r.push_back(pre + " ProcessMessage(" + mname + ", 5) -> " + hex8(T(t, kTProcessMessage, {msg, 5})));
            }
            EXPECT_EQ(release(MfIface::Transform, t), 0u);
        }
        return r;
    }

    // ---- streaming (audio_hook / feed / drain_audio / flush_log) ---------------------
    struct AudioLog {
        GuestAddr t{0};
        std::string tag;
        Lines rows;
        int outputs{0};
        u64 frames{0};
        i64 first_time{-1};
        int incomplete{0};
    };
    u32 out_block(GuestAddr t) {
        auto cur = current(t, false);
        const u32 b = cur ? mfconv::get_u32(*cur, mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT).value_or(0) : 0;
        return b ? b : 1;
    }
    void audio_hook(AudioLog& a, u32 status, GuestAddr smp) {
        auto s = mgr.table().find_as<MfSampleObject>(smp);
        auto tm = s->sample_time();
        auto du = s->sample_duration();
        auto disc = s->attrs.get_u32(mft::MFSampleExtension_Discontinuity);
        u32 len = 0;
        for (GuestAddr bc : s->buffers()) len += mgr.table().find_as<MfBufferObject>(bc)->current_length();
        const u32 frames = len / out_block(a.t);
        if (a.outputs == 0) a.first_time = tm ? *tm : -1;
        a.frames += frames;
        if (status & kMftOutputDataBufferIncomplete) a.incomplete++;
        char b[300];
        std::snprintf(b, sizeof b, "%s out %d -> 00000000 status=%s time=%s%lld dur=%s%lld disc=%s frames=%u", a.tag.c_str(),
                      a.outputs, flags_text(status, {{kMftOutputDataBufferIncomplete, "MFT_OUTPUT_DATA_BUFFER_INCOMPLETE"},
                                                     {kMftOutputDataBufferFormatChange, "MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE"}})
                                         .c_str(),
                      tm ? "" : "unset:", static_cast<long long>(tm.value_or(0)), du ? "" : "unset:",
                      static_cast<long long>(du.value_or(0)), disc ? (*disc ? "1" : "0") : "-", frames);
        a.rows.push_back(b);
        a.outputs++;
    }
    u32 pull_audio(AudioLog& a, int max_calls) {
        for (int i = 0; i < max_calls; ++i) {
            const GuestAddr smp = new_sample();
            add_buffer(smp, mem_buffer(nullptr, 0, out_size(a.t)));
            auto [h, st] = process_output(a.t, smp);
            if (h == S_OK_HR) audio_hook(a, st, smp);
            (void)release(MfIface::Sample, smp);
            if (h != S_OK_HR) return h;
        }
        return S_FALSE_HR;
    }
    /// feed(): [first, last) AUs, split at split_at or grouped; rows printed
    /// immediately go to @p out.
    int feed(AudioLog& a, const mediatest::EsStream& ms, int first, int last, int split_at, int group, i64 dur,
             bool disc_first, Lines& out) {
        int first_na = -1;
        for (int i = first; i < last; i += group) {
            const int parts = split_at > 0 ? 2 : 1;
            for (int k = 0; k < parts; ++k) {
                usize off = ms.aus[static_cast<usize>(i)].offset, size = 0;
                for (int g = 0; g < group && i + g < last; ++g) size += ms.aus[static_cast<usize>(i + g)].size;
                if (split_at > 0) {
                    if (k == 0) size = static_cast<usize>(split_at);
                    else {
                        off += static_cast<usize>(split_at);
                        size -= static_cast<usize>(split_at);
                    }
                }
                const GuestAddr smp = new_sample();
                add_buffer(smp, mem_buffer(ms.bytes.data() + off, size));
                if (k == 0) {
                    set_time(smp, ms.aus[static_cast<usize>(i)].pts);
                    set_duration(smp, dur * group);
                }
                if (disc_first && i == first && k == 0)
                    mgr.table().find_as<MfSampleObject>(smp)->attrs.set_u32(marshaler, mft::MFSampleExtension_Discontinuity, 1);
                u32 h = S_OK_HR;
                for (int tries = 0; tries < 4; ++tries) {
                    h = process_input(a.t, smp);
                    if (h != kMfENotAccepting) break;
                    if (first_na < 0) first_na = i - first;
                    (void)pull_audio(a, 64);
                }
                if (h != S_OK_HR) out.push_back(a.tag + " ProcessInput AU " + std::to_string(i - first) + " part " +
                                                std::to_string(k) + " -> " + hex8(h));
                const u32 po = pull_audio(a, 64);
                if (po != kMfETransformNeedMoreInput && po != S_FALSE_HR)
                    out.push_back(a.tag + " ProcessOutput after AU " + std::to_string(i - first) + " -> " + hex8(po));
                (void)release(MfIface::Sample, smp);
            }
        }
        return first_na;
    }
    u32 drain_audio(AudioLog& a) {
        const u32 h = T(a.t, kTProcessMessage, {kMftMessageCommandDrain, 0});
        if (h != S_OK_HR) return h;
        return pull_audio(a, 64);
    }
    void flush_log(AudioLog& a, const std::string& summary, Lines& out) {
        out.insert(out.end(), a.rows.begin(), a.rows.end());
        out.push_back(summary + ": outputs=" + std::to_string(a.outputs) + " frames=" + std::to_string(a.frames) +
                      " first_time=" + std::to_string(a.first_time) + " incomplete=" + std::to_string(a.incomplete));
        a.rows.clear();
        a.outputs = 0;
        a.frames = 0;
        a.incomplete = 0;
        a.first_time = -1;
    }
    /// run_streams.
    Lines stream_rows(const MftAudioProfile& p, const std::string& name, const std::vector<AudioStreamSpec>& streams) {
        Lines out;
        for (usize i = 0; i < streams.size(); ++i) {
            const auto& st = streams[i];
            const auto& ms = mediatest::cached(st.file);
            AudioLog a;
            a.t = make_audio(p);
            a.tag = name + " " + st.file;
            const u32 h = configure_audio(p, a.t, st, ms);
            out.push_back(a.tag + " configure -> " + hex8(h));
            if (h == S_OK_HR) {
                (void)T(a.t, kTProcessMessage, {kMftMessageNotifyBeginStreaming, 0});
                const int na = feed(a, ms, 0, static_cast<int>(ms.aus.size()), 0, 1, 0, false, out);
                out.push_back(a.tag + ": aus=" + std::to_string(ms.aus.size()) + " first_notaccepting=" + std::to_string(na));
                out.push_back(a.tag + " drain end -> " + hex8(drain_audio(a)));
                out.push_back(a.tag + ": expected frames aus*fpp=" + std::to_string(ms.aus.size() * st.fpp));
                flush_log(a, a.tag, out);
                auto cur = current(a.t, false);
                out.push_back(a.tag + ": output current rate=" +
                              std::to_string(cur ? mfconv::get_u32(*cur, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND).value_or(0) : 0) +
                              " ch=" + std::to_string(cur ? mfconv::get_u32(*cur, mfguid::MF_MT_AUDIO_NUM_CHANNELS).value_or(0) : 0));
            }
            EXPECT_EQ(release(MfIface::Transform, a.t), 0u);
            if (p.family != MftAudioFamily::Aac && i == 0) {
                // The probe tags these "MP3 ..." for the MPEG decoder too (its MFAudioFormat_MP3 macro).
                for (int variant = 0; variant < 2; ++variant) {
                    AudioLog b;
                    b.t = make_audio(p);
                    b.tag = std::string("MP3 ") + st.file + (variant == 0 ? " split 200" : " 4 frames per sample");
                    (void)configure_audio(p, b.t, st, ms);
                    (void)feed(b, ms, 0, static_cast<int>(ms.aus.size()), variant == 0 ? 200 : 0, variant == 0 ? 1 : 4, 0, false, out);
                    (void)drain_audio(b);
                    flush_log(b, b.tag, out);
                    EXPECT_EQ(release(MfIface::Transform, b.t), 0u);
                }
            }
        }
        return out;
    }
    /// section_drain_flush.
    Lines drain_flush_rows(const MftAudioProfile& p, const std::string& name, const AudioStreamSpec& st) {
        const auto& ms = mediatest::cached(st.file);
        const i64 dur = static_cast<i64>(u64{st.fpp} * 10'000'000ull / st.rate);
        Lines out;
        AudioLog a;
        a.t = make_audio(p);
        (void)configure_audio(p, a.t, st, ms);
        a.tag = name + " drain";
        (void)feed(a, ms, 0, 8, 0, 1, dur, false, out);
        out.push_back(name + " COMMAND_DRAIN mid-stream -> " + hex8(T(a.t, kTProcessMessage, {kMftMessageCommandDrain, 0})));
        {
            const GuestAddr smp = au_sample(ms, 8, dur);
            out.push_back(name + " ProcessInput while draining -> " + hex8(process_input(a.t, smp)));
            (void)release(MfIface::Sample, smp);
        }
        out.push_back(name + " drain pull end -> " + hex8(pull_audio(a, 64)));
        flush_log(a, name + " after drain", out);
        EXPECT_EQ(release(MfIface::Transform, a.t), 0u);

        a.t = make_audio(p);
        (void)configure_audio(p, a.t, st, ms);
        a.tag = name + " flush";
        (void)feed(a, ms, 0, 8, 0, 1, dur, false, out);
        flush_log(a, name + " before flush", out);
        out.push_back(name + " COMMAND_FLUSH mid-stream -> " + hex8(T(a.t, kTProcessMessage, {kMftMessageCommandFlush, 0})));
        out.push_back(name + " ProcessOutput right after flush -> " + hex8(pull_audio(a, 4)));
        flush_log(a, name + " right after flush", out);
        a.tag = name + " post-flush discontinuity";
        (void)feed(a, ms, 16, 24, 0, 1, dur, true, out);
        (void)drain_audio(a);
        flush_log(a, a.tag, out);
        EXPECT_EQ(release(MfIface::Transform, a.t), 0u);

        a.t = make_audio(p);
        (void)configure_audio(p, a.t, st, ms);
        a.tag = name + " eos";
        (void)feed(a, ms, 0, 6, 0, 1, dur, false, out);
        flush_log(a, name + " before END_OF_STREAM", out);
        out.push_back(name + " NOTIFY_END_OF_STREAM without drain -> " +
                      hex8(T(a.t, kTProcessMessage, {kMftMessageNotifyEndOfStream, 0})));
        out.push_back(name + " ProcessOutput after END_OF_STREAM -> " + hex8(pull_audio(a, 64)));
        flush_log(a, name + " after END_OF_STREAM", out);
        out.push_back(name + " NOTIFY_END_STREAMING -> " + hex8(T(a.t, kTProcessMessage, {kMftMessageNotifyEndStreaming, 0})));
        {
            const GuestAddr smp = au_sample(ms, 6, dur);
            out.push_back(name + " ProcessInput after END_STREAMING -> " + hex8(process_input(a.t, smp)));
            (void)release(MfIface::Sample, smp);
        }
        EXPECT_EQ(release(MfIface::Transform, a.t), 0u);
        return out;
    }

    /// Lines of a recorded section with every line naming @p prefix (the
    /// probe's tag) -- whole-section comparisons strip rows owned elsewhere.
    static Lines without(Lines lines, const std::vector<std::string>& prefixes) {
        Lines out;
        for (auto& l : lines) {
            bool drop = false;
            for (const auto& p : prefixes) drop = drop || l.rfind(p, 0) == 0;
            if (!drop) out.push_back(std::move(l));
        }
        return out;
    }
    /// EXPECTs @p got == @p want line by line, reporting the first difference.
    static void expect_lines(const Lines& want, const Lines& got, const std::string& what) {
        const usize n = std::max(want.size(), got.size());
        int shown = 0;
        for (usize i = 0; i < n && shown < 8; ++i) {
            const std::string w = i < want.size() ? want[i] : "<missing>";
            const std::string g = i < got.size() ? got[i] : "<missing>";
            if (w != g) {
                ADD_FAILURE() << what << " line " << i << "\n  recorded: " << w << "\n  vitreo:   " << g;
                ++shown;
            }
        }
        EXPECT_EQ(want.size(), got.size()) << what;
    }
};

}  // namespace vitreo::winapi::mftest
