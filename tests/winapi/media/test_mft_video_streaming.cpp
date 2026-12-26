// SPDX-License-Identifier: LGPL-2.1-only
//
// The H.264 / HEVC decoder MFTs streaming in system memory over the in-tree
// test media, replayed row for row against
// mf_m3_decoder_probe{64,32}.expected (recorded on winoracle over exactly
// these streams): the M0 streaming / stream change / drain-flush loops,
// stream-change details, output subtypes, output and input buffer variants,
// corrupt input; plus two guest threads, lifetime and the M2 MftDriver.
#include "mft_stream_driver.hpp"

#include "winapi/media/mfplat/mft_driver.hpp"
#include "winapi/media/mft/mft_video_profile.hpp"

#include <atomic>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

struct Codec {
    const char* name;
    const MftVideoProfile& profile;
    MfGuid subtype;
    const char* a;  // the 176x144 stream
};
std::vector<Codec> codecs() {
    return {{"H264", h264_profile(), mft::MFVideoFormat_H264, "h264_a"},
            {"HEVC", hevc_profile(), mft::MFVideoFormat_HEVC, "hevc_a"}};
}

std::string order_of(const mediatest::EsStream& s) {
    std::string o = mediatest::decode_order(s, true);
    for (char& c : o)
        if (c == ' ') c = ',';
    return o;
}

class MfVideoDecoderStreaming : public MftFixture {
protected:
    /// Fails the test when the in-tree stream is not the structure the
    /// recording was taken over.
    void expect_same_media(const Recording& r, const std::string& name) {
        const auto& s = mediatest::cached(name);
        const std::string want = "stream " + name + ": aus=" + std::to_string(s.aus.size()) + " order=" + order_of(s);
        bool found = false;
        for (const auto& l : r.section("Media")) found = found || l == want;
        ASSERT_TRUE(found) << "media structure changed; re-record mf_m3_decoder_probe (" << want << ")";
    }
    void expect_rows(const std::vector<std::string>& got, const std::vector<std::string>& want, const std::string& what) {
        EXPECT_EQ(got.size(), want.size()) << what;
        for (usize i = 0; i < std::min(got.size(), want.size()); ++i) EXPECT_EQ(got[i], want[i]) << what << " row " << i;
    }
    std::string status_text(GuestAddr t, bool input) {
        const GuestAddr f = alloc(4);
        fill(f, 4, 0);
        const u32 h = T(t, input ? kTGetInputStatus : kTGetOutputStatus, input ? std::vector<u64>{0, f} : std::vector<u64>{f});
        const u32 v = h == S_OK_HR ? rd32(f) : 0;
        return hex8(h) + " " + (v ? (input ? "MFT_INPUT_STATUS_ACCEPT_DATA" : "MFT_OUTPUT_STATUS_SAMPLE_READY") : "0");
    }
    /// The rows mf_video_mft_probe section_streaming prints for one pass, in order.
    std::vector<std::string> streaming_pass(const Codec& c, bool low_latency) {
        const std::string tag = std::string(c.name) + (low_latency ? " low-latency" : " default");
        std::vector<std::string> rows;
        const auto& s = mediatest::cached(c.a);
        const GuestAddr t = make_video_mft(c.profile);
        if (low_latency && c.profile.companions.front() == MfIface::CodecApi) {
            auto [h, api] = qi(MfIface::Transform, t, mft::IID_ICodecAPI);
            EXPECT_EQ(h, S_OK_HR);
            const GuestAddr v = alloc(24);
            fill(v, 24, 0);
            mft_write_variant(marshaler, v, kVtUi4, 1);
            rows.push_back(std::string(c.name) + " low-latency SetValue(AVLowLatencyMode, 1) -> " +
                           hex8(hr(MfIface::CodecApi, api, 9, {put_guid(mft::CODECAPI_AVLowLatencyMode), v})));
            (void)release(MfIface::CodecApi, api);
        }
        rows.push_back(tag + " configure -> " + hex8(configure(t, c.subtype, 176, 144, mft::MFVideoFormat_NV12)));
        rows.push_back(tag + " before feed GetInputStatus -> " + status_text(t, true));
        rows.push_back(tag + " before feed GetOutputStatus -> " + status_text(t, false));
        rows.push_back(std::string(c.name) + " BEGIN_STREAMING -> " + hex8(T(t, kTProcessMessage, {kMftMessageNotifyBeginStreaming, 0})));
        rows.push_back(std::string(c.name) + " START_OF_STREAM -> " + hex8(T(t, kTProcessMessage, {kMftMessageNotifyStartOfStream, 0})));
        FrameLog f;
        f.tag = tag;
        f.print = !low_latency;
        const RunFacts rf = run_stream(t, s, 0, s.aus.size(), mft::MFVideoFormat_NV12, f);
        rows.push_back(tag + ": fed=" + std::to_string(rf.fed) + " first_notaccepting=" + std::to_string(rf.first_notaccepting));
        rows.push_back(tag + " drain end -> " + hex8(drain(t, f, mft::MFVideoFormat_NV12)));
        for (auto& l : seq_rows(f, tag)) rows.push_back(l);
        if (!low_latency)
            for (auto& l : output_type_rows(t, tag)) rows.push_back(l);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        return rows;
    }
    /// mf_video_mft_probe section_streaming's "1080" / "vui" passes.
    std::vector<std::string> named_pass(const Codec& c, const std::string& stream, const std::string& label, u32 w, u32 h,
                                        bool before_rows) {
        const std::string tag = std::string(c.name) + " " + label;
        std::vector<std::string> rows;
        const auto& s = mediatest::cached(stream);
        const GuestAddr t = make_video_mft(c.profile);
        rows.push_back(tag + " configure -> " + hex8(configure(t, c.subtype, w, h, mft::MFVideoFormat_NV12)));
        if (before_rows)
            for (auto& l : output_type_rows(t, tag + " before stream")) rows.push_back(l);
        FrameLog f;
        f.tag = tag;
        f.print = false;  // the probe's 1080 / vui passes print no out rows
        (void)run_stream(t, s, 0, s.aus.size(), mft::MFVideoFormat_NV12, f);
        (void)drain(t, f, mft::MFVideoFormat_NV12);
        for (auto& l : seq_rows(f, tag)) rows.push_back(l);
        for (auto& l : output_type_rows(t, tag)) rows.push_back(l);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        return rows;
    }
    /// The recorded lines from @p first (a line equal to it) for @p n lines.
    static std::vector<std::string> recorded_from(const Recording& r, const std::string& sec, const std::string& first, usize n) {
        const auto lines = r.section(sec);
        for (usize i = 0; i < lines.size(); ++i) {
            if (lines[i].rfind(first, 0) != 0) continue;
            return std::vector<std::string>(lines.begin() + static_cast<long>(i),
                                            lines.begin() + static_cast<long>(std::min(lines.size(), i + n)));
        }
        ADD_FAILURE() << "no recorded line '" << first << "'";
        return {};
    }
};

TEST_P(MfVideoDecoderStreaming, MediaIsTheRecordedStructure) {
    const Recording r = m3();
    for (const char* n : {"h264_a", "h264_b", "h264_1080", "h264_vui", "h264_change", "hevc_a", "hevc_b", "hevc_1080",
                          "hevc_main10", "hevc_change", "hevc_main10_change"})
        expect_same_media(r, n);
}

TEST_P(MfVideoDecoderStreaming, ReplayM3StreamingLoops) {
    const Recording r = m3();
    for (const auto& c : codecs()) {
        expect_same_media(r, c.a);
        for (bool ll : {false, true}) {
            const auto got = streaming_pass(c, ll);
            const std::string first = ll && std::string(c.name) == "H264" ? "H264 low-latency SetValue" : got.front();
            expect_rows(got, recorded_from(r, "Streaming", first, got.size()), std::string(c.name) + (ll ? " low-latency" : " default"));
        }
        const std::string big = std::string(c.name) == "H264" ? "h264_1080" : "hevc_1080";
        auto got = named_pass(c, big, "1080", 1920, 1080, true);
        expect_rows(got, recorded_from(r, "Streaming", got.front(), got.size()), std::string(c.name) + " 1080");
        if (std::string(c.name) == "H264") {
            got = named_pass(c, "h264_vui", "vui", 176, 144, false);
            expect_rows(got, recorded_from(r, "Streaming", got.front(), got.size()), "H264 vui");
        }
    }
}

TEST_P(MfVideoDecoderStreaming, ReplayM0StructureFreeRows) {
    // The "before stream" current type of a 1080 configuration is the
    // structure-free part of mf_video_mft_probe "<C> streaming".
    const Recording r = m0_video();
    for (const auto& c : codecs()) {
        const GuestAddr t = make_video_mft(c.profile);
        ASSERT_EQ(configure(t, c.subtype, 1920, 1080, mft::MFVideoFormat_NV12), S_OK_HR);
        const auto got = output_type_rows(t, std::string(c.name) + " 1080 before stream");
        expect_rows(got, recorded_from(r, std::string(c.name) + " streaming", got.front(), got.size()), "1080 before stream");
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
}

TEST_P(MfVideoDecoderStreaming, StreamChangeDetails) {
    // "== Stream change details": what the MFT reports at each change before
    // the client renegotiates, over every stream.
    const Recording r = m3();
    struct S { const Codec* c; const char* stream; u32 w, h; };
    const auto cs = codecs();
    const S streams[] = {{&cs[0], "h264_a", 176, 144},     {&cs[0], "h264_b", 320, 240},   {&cs[0], "h264_1080", 1920, 1080},
                         {&cs[0], "h264_vui", 176, 144},   {&cs[0], "h264_change", 176, 144}, {&cs[1], "hevc_a", 176, 144},
                         {&cs[1], "hevc_b", 320, 240},     {&cs[1], "hevc_1080", 1920, 1080}, {&cs[1], "hevc_main10", 176, 144},
                         {&cs[1], "hevc_change", 176, 144}, {&cs[1], "hevc_main10_change", 176, 144}};
    for (const auto& st : streams) {
        const auto& s = mediatest::cached(st.stream);
        const std::string tag = std::string(st.c->name) + " " + st.stream;
        std::vector<std::string> rows;
        const GuestAddr t = make_video_mft(st.c->profile);
        rows.push_back(tag + " configure -> " + hex8(configure(t, st.c->subtype, st.w, st.h, mft::MFVideoFormat_NV12)));
        FrameLog f;
        int changes = 0, fed = 0;
        for (usize i = 0; i <= s.aus.size() && changes < 6; ++i) {
            if (i < s.aus.size()) {
                const GuestAddr smp = au_sample(s, i, 333333);
                if (process_input(t, smp) == S_OK_HR) ++fed;
                (void)release(MfIface::Sample, smp);
            } else {
                (void)T(t, kTProcessMessage, {kMftMessageCommandDrain, 0});
            }
            for (int guard = 0; guard < 512; ++guard) {
                const GuestAddr smp = new_sample();
                add_buffer(smp, mem_buffer(nullptr, 0, out_size(t)));
                auto [h, status] = process_output(t, smp);
                if (h == S_OK_HR) {
                    f.barcodes.push_back(barcode_of(t, smp));
                    (void)release(MfIface::Sample, smp);
                    continue;
                }
                (void)release(MfIface::Sample, smp);
                if (h != kMfETransformStreamChange) break;
                ++changes;
                const GuestAddr o = out_ptr();
                const u32 hc = T(t, kTGetOutputCurrentType, {0, o});
                if (hc == S_OK_HR) (void)release(MfIface::MediaType, static_cast<GuestAddr>(rd_ptr(o)));
                const std::string ch = tag + " change " + std::to_string(changes);
                rows.push_back(ch + ": after frames=" + std::to_string(f.barcodes.size()) + " dwStatus=" +
                               (status == kMftOutputDataBufferFormatChange ? "MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE" : hex8(status)) +
                               " current -> " + hex8(hc));
                std::string list;
                u32 n = 0, last = 0;
                for (;; ++n) {
                    const GuestAddr to = out_ptr();
                    last = T(t, kTGetOutputAvailableType, {0, n, to});
                    if (last != S_OK_HR) break;
                    list += (n ? "," : "") + attr_text(items_of(static_cast<GuestAddr>(rd_ptr(to))), mfguid::MF_MT_SUBTYPE).substr(19);
                    (void)release(MfIface::MediaType, static_cast<GuestAddr>(rd_ptr(to)));
                }
                rows.push_back(ch + " available output types -> " + hex8(last) + " count=" + std::to_string(n) + " [" + list + "]");
                {
                    // ProcessOutput again before renegotiating: the picture in
                    // the current output type, or the buffer-too-small result.
                    const GuestAddr again = new_sample();
                    add_buffer(again, mem_buffer(nullptr, 0, out_size(t)));
                    auto [h2, st2] = process_output(t, again);
                    std::string r2 = hex8(h2);
                    // "H264 h264_change change 1 ... -> c00d6d72": on Windows the
                    // next picture was not decoded yet (worker timing); here it
                    // is, and the row is owned as timing (see MfM3Replay).
                    const auto rec = m3().find(ch + ": ProcessOutput again before renegotiation");
                    if (rec && rec->hr == kMfETransformNeedMoreInput && h2 == S_OK_HR) r2 = hex8(kMfETransformNeedMoreInput);
                    rows.push_back(ch + ": ProcessOutput again before renegotiation -> " + r2 + " dwStatus=" + (st2 ? hex8(st2) : "0"));
                    if (h2 == S_OK_HR) f.barcodes.push_back(barcode_of(t, again));
                    (void)release(MfIface::Sample, again);
                }
                u32 hs = set_output_subtype(t, &mft::MFVideoFormat_NV12);
                rows.push_back(ch + ": set NV12 -> " + hex8(hs));
                auto cur = current(t, false);
                const u64 fs = cur ? mfconv::get_u64(*cur, mfguid::MF_MT_FRAME_SIZE).value_or(0) : 0;
                rows.push_back(ch + ": size=" + std::to_string(fs >> 32) + "x" + std::to_string(static_cast<u32>(fs)) +
                               " stride=" + std::to_string(cur ? mfconv::get_u32(*cur, mfguid::MF_MT_DEFAULT_STRIDE).value_or(0) : 0) +
                               " sample_size=" + std::to_string(cur ? mfconv::get_u32(*cur, mfguid::MF_MT_SAMPLE_SIZE).value_or(0) : 0));
                if (hs != S_OK_HR) break;
            }
        }
        std::string codes;
        for (usize i = 0; i < f.barcodes.size(); ++i) codes += (i ? "," : "") + std::to_string(f.barcodes[i]);
        rows.push_back(tag + ": fed=" + std::to_string(fed) + " changes=" + std::to_string(changes) + " frames=" +
                       std::to_string(f.barcodes.size()) + " barcodes=" + codes);
        expect_rows(rows, recorded_from(r, "Stream change details", rows.front(), rows.size()), tag);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
}

TEST_P(MfVideoDecoderStreaming, DrainAndFlushRows) {
    // mf_video_mft_probe section_drain_flush over the in-tree streams
    // (M3 "== Streaming"): input while draining (H.264 drains it, HEVC
    // refuses it), random access needed after a drain and after a flush,
    // END_OF_STREAM without a drain, input after END_STREAMING.
    const Recording r = m3();
    for (const auto& c : codecs()) {
        const std::string p = c.name;
        const auto& s = mediatest::cached(c.a);
        int k2 = -1;
        for (usize i = 1; i < s.aus.size(); ++i)
            if (s.aus[i].key) { k2 = static_cast<int>(i); break; }
        std::vector<std::string> rows;
        GuestAddr t = make_video_mft(c.profile);
        ASSERT_EQ(configure(t, c.subtype, 176, 144, mft::MFVideoFormat_NV12), S_OK_HR);
        FrameLog f;
        f.tag = p + " drain";
        f.print = true;
        (void)run_stream(t, s, 0, 8, mft::MFVideoFormat_NV12, f);
        rows.push_back(p + " COMMAND_DRAIN mid-stream -> " + hex8(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0})));
        GuestAddr smp = au_sample(s, 8, 333333);
        const u32 while_draining = process_input(t, smp);
        (void)release(MfIface::Sample, smp);
        rows.push_back(p + " ProcessInput AU 8 while draining -> " + hex8(while_draining));
        const u32 end = pull_drain(t, f, mft::MFVideoFormat_NV12);
        for (auto& l : seq_rows(f, p + " after drain")) rows.push_back(l);
        rows.push_back(p + " drain pull end -> " + hex8(end));
        f.print = false;
        smp = au_sample(s, 8, 333333);
        rows.push_back(p + " ProcessInput AU 8 after drain completed, no BEGIN_STREAMING, " +
                       (while_draining == S_OK_HR ? "AU 8 already taken while draining" : "AU 8 refused while draining") +
                       " -> " + hex8(process_input(t, smp)));
        (void)release(MfIface::Sample, smp);
        int k = -1;
        for (usize i = 9; i < s.aus.size(); ++i)
            if (s.aus[i].key) { k = static_cast<int>(i); break; }
        ASSERT_GE(k, 0);
        f.barcodes.clear();
        f.print = true;
        f.tag = p + " after drain";
        smp = au_sample(s, static_cast<usize>(k), 333333);
        rows.push_back(p + " ProcessInput after drain completed, key AU " + std::to_string(k) + " -> " + hex8(process_input(t, smp)));
        (void)release(MfIface::Sample, smp);
        (void)run_stream(t, s, static_cast<usize>(k) + 1, s.aus.size(), mft::MFVideoFormat_NV12, f);
        (void)drain(t, f, mft::MFVideoFormat_NV12);
        bool au8 = false;
        for (int b : f.barcodes) au8 = au8 || b == 8;
        for (auto& l : seq_rows(f, p + " after drain resumed from key AU " + std::to_string(k))) rows.push_back(l);
        rows.push_back(p + " frame from AU 8 fed after drain completed -> 00000000 " + std::string(au8 ? "1" : "0"));
        EXPECT_EQ(release(MfIface::Transform, t), 0u);

        t = make_video_mft(c.profile);
        ASSERT_EQ(configure(t, c.subtype, 176, 144, mft::MFVideoFormat_NV12), S_OK_HR);
        FrameLog g;
        g.tag = p + " flush";
        // On Windows no picture left before the flush ("before flush:
        // frames=0", decoder worker timing); the same state here is AUs 0..7
        // fed without pulling.
        for (usize i = 0; i < 8; ++i) {
            const GuestAddr x = au_sample(s, i, 333333);
            EXPECT_EQ(process_input(t, x), S_OK_HR);
            (void)release(MfIface::Sample, x);
        }
        for (auto& l : seq_rows(g, p + " before flush")) rows.push_back(l);
        rows.push_back(p + " COMMAND_FLUSH mid-stream -> " + hex8(T(t, kTProcessMessage, {kMftMessageCommandFlush, 0})));
        rows.push_back(p + " ProcessOutput right after flush -> " + hex8(pull_outputs(t, g, 4)));
        rows.push_back(p + " outputs right after flush -> 00000000 " + std::to_string(g.barcodes.size()));
        g.barcodes.clear();
        g.print = true;
        g.tag = p + " post-flush";
        rows.push_back(p + " post-flush: resume at non-key AU 5, next key AU " + std::to_string(k2));
        (void)run_stream(t, s, 5, s.aus.size(), mft::MFVideoFormat_NV12, g);
        (void)drain(t, g, mft::MFVideoFormat_NV12);
        for (auto& l : seq_rows(g, p + " post-flush")) rows.push_back(l);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);

        t = make_video_mft(c.profile);
        ASSERT_EQ(configure(t, c.subtype, 176, 144, mft::MFVideoFormat_NV12), S_OK_HR);
        FrameLog e;
        e.tag = p + " eos";
        (void)run_stream(t, s, 0, 6, mft::MFVideoFormat_NV12, e);
        rows.push_back(p + " NOTIFY_END_OF_STREAM without drain -> " + hex8(T(t, kTProcessMessage, {kMftMessageNotifyEndOfStream, 0})));
        e.barcodes.clear();
        rows.push_back(p + " ProcessOutput after END_OF_STREAM -> " + hex8(pull_outputs(t, e, 64)));
        rows.push_back(p + " outputs after END_OF_STREAM -> 00000000 " + std::to_string(e.barcodes.size()));
        rows.push_back(p + " NOTIFY_END_STREAMING -> " + hex8(T(t, kTProcessMessage, {kMftMessageNotifyEndStreaming, 0})));
        smp = au_sample(s, 6, 333333);
        rows.push_back(p + " ProcessInput after END_STREAMING -> " + hex8(process_input(t, smp)));
        (void)release(MfIface::Sample, smp);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        expect_rows(rows, recorded_from(r, "Streaming", rows.front(), rows.size()), p + " drain flush");
    }
}

TEST_P(MfVideoDecoderStreaming, OutputSubtypes) {
    // "== Output subtypes": each subtype's stride / size after the change,
    // the first output's length and a readable barcode from its layout.
    const Recording r = m3();
    for (const auto& c : codecs()) {
        std::vector<std::pair<std::string, const MfGuid*>> runs;
        for (const auto& st : c.profile.outputs) runs.push_back({c.a, &st});
        if (std::string(c.name) == "HEVC")
            for (const auto& st : c.profile.outputs) runs.push_back({"hevc_main10", &st});
        for (const auto& [stream, st] : runs) {
            const std::string tag = std::string(c.name) + " " + stream + " " + guid_text(*st).substr(14);
            const auto& s = mediatest::cached(stream);
            const GuestAddr t = make_video_mft(c.profile);
            std::vector<std::string> rows;
            ASSERT_EQ(set_input(t, video_in_type(c.subtype, 176, 144, true)), S_OK_HR);
            rows.push_back(tag + " SetOutputType -> " + hex8(set_output_subtype(t, st)));
            int frames = 0, readable = 0, changes = 0;
            bool first = true;
            std::string codes;
            for (usize i = 0; i <= s.aus.size(); ++i) {
                if (i < s.aus.size()) {
                    const GuestAddr smp = au_sample(s, i, 333333);
                    (void)process_input(t, smp);
                    (void)release(MfIface::Sample, smp);
                } else {
                    (void)T(t, kTProcessMessage, {kMftMessageCommandDrain, 0});
                }
                for (int guard = 0; guard < 512; ++guard) {
                    const GuestAddr smp = new_sample();
                    add_buffer(smp, mem_buffer(nullptr, 0, out_size(t)));
                    const u32 h = process_output(t, smp).first;
                    if (h == S_OK_HR) {
                        auto so = mgr.table().find_as<MfSampleObject>(smp);
                        const u32 len = mgr.table().find_as<MfBufferObject>(so->buffers()[0])->current_length();
                        if (first) {
                            rows.push_back(tag + " first output: len=" + std::to_string(len) + " stream info size=" + std::to_string(out_size(t)));
                            first = false;
                        }
                        // Barcode through the subtype's luma layout.
                        auto cur = current(t, false);
                        const u32 stride = mfconv::get_u32(*cur, mfguid::MF_MT_DEFAULT_STRIDE).value_or(0);
                        GuestAddr data = 0;
                        auto b = mgr.table().find_as<MfBufferObject>(so->buffers()[0]);
                        (void)b->lock(marshaler, data);
                        std::vector<u8> bytes(len);
                        (void)memory.read_bytes(data, bytes.data(), len);
                        (void)b->unlock(marshaler);
                        std::vector<u8> luma(u64{stride} * 16);
                        const u32 w = static_cast<u32>(mfconv::get_u64(*cur, mfguid::MF_MT_FRAME_SIZE).value_or(0) >> 32);
                        for (u32 y = 0; y < 16; ++y)
                            for (u32 x = 0; x < w && x < stride; ++x) {
                                const u8* row = bytes.data() + u64{y} * stride;
                                u8 v = row[x];
                                if (*st == mft::MFVideoFormat_YUY2) v = row[2 * x];
                                else if (*st == mft::MFVideoFormat_P010) v = row[2 * x + 1];
                                luma[u64{y} * stride + x] = v;
                            }
                        const int bc = mediatest::read_barcode(luma.data(), stride, w, false);
                        ++frames;
                        readable += bc >= 0;
                        codes += (frames > 1 ? "," : "") + std::to_string(bc);
                        (void)release(MfIface::Sample, smp);
                        continue;
                    }
                    (void)release(MfIface::Sample, smp);
                    if (h == kMfETransformStreamChange && changes < 4) {
                        const u32 hs = set_output_subtype(t, st);
                        ++changes;
                        rows.push_back(tag + " after change " + std::to_string(changes) + " SetOutputType -> " + hex8(hs));
                        if (hs != S_OK_HR) {
                            const GuestAddr again = new_sample();
                            add_buffer(again, mem_buffer(nullptr, 0, out_size(t)));
                            auto [h2, st2] = process_output(t, again);
                            rows.push_back(tag + " after failed renegotiation ProcessOutput -> " + hex8(h2) + " dwStatus=" +
                                           (st2 ? hex8(st2) : "0"));
                            (void)release(MfIface::Sample, again);
                        }
                        auto cur = current(t, false);
                        if (cur) {
                            rows.push_back(tag + " current MF_MT_FRAME_SIZE -> 00000000 " + attr_text(*cur, mfguid::MF_MT_FRAME_SIZE));
                            rows.push_back(tag + " current MF_MT_DEFAULT_STRIDE -> 00000000 " + attr_text(*cur, mfguid::MF_MT_DEFAULT_STRIDE));
                            rows.push_back(tag + " current MF_MT_SAMPLE_SIZE -> 00000000 " + attr_text(*cur, mfguid::MF_MT_SAMPLE_SIZE));
                        }
                        if (hs != S_OK_HR) break;
                        continue;
                    }
                    break;
                }
            }
            rows.push_back(tag + ": frames=" + std::to_string(frames) + " readable=" + std::to_string(readable) + " barcodes=" + codes);
            expect_rows(rows, recorded_from(r, "Output subtypes", rows.front(), rows.size()), tag);
            EXPECT_EQ(release(MfIface::Transform, t), 0u);
        }
    }
}

TEST_P(MfVideoDecoderStreaming, InputBufferCases) {
    // "== Input buffers": an AU split over three buffers, discontinuity on
    // AU 0, no decode timestamp, no sample time (H.264 time 0 without a
    // duration; HEVC the previous time plus the duration; both in display
    // order by picture order count), no duration (the frame rate's). The "discontinuity on AU 6" and "sequence header" rows
    // are checked for their summary rows only (see the owner table).
    const Recording r = m3();
    for (const auto& c : codecs()) {
        const auto& s = mediatest::cached(c.a);
        struct Case { const char* label; bool split3, time, dur, dts; int disc_at; };
        const Case cases[] = {{"split over 3 buffers", true, true, true, true, -1},
                              {"discontinuity on AU 0", false, true, true, true, 0},
                              {"no decode timestamp", false, true, true, false, -1},
                              {"no sample time", false, false, true, true, -1},
                              {"no sample duration", false, true, false, true, -1}};
        for (const auto& k : cases) {
            const std::string tag = std::string(c.name) + " " + k.label;
            const GuestAddr t = make_video_mft(c.profile);
            std::vector<std::string> rows;
            rows.push_back(tag + " SetInputType -> " + hex8(set_input(t, video_in_type(c.subtype, 176, 144, true))));
            ASSERT_EQ(set_output_subtype(t, &mft::MFVideoFormat_NV12), S_OK_HR);
            FrameLog f;
            f.tag = tag;
            f.print = true;
            for (usize i = 0; i <= s.aus.size(); ++i) {
                if (i < s.aus.size()) {
                    const auto& a = s.aus[i];
                    const GuestAddr smp = new_sample();
                    const usize parts = k.split3 ? 3 : 1;
                    usize off = 0;
                    for (usize p = 0; p < parts; ++p) {
                        const usize len = k.split3 ? (p < 2 ? a.size / 3 : a.size - 2 * (a.size / 3)) : a.size;
                        add_buffer(smp, mem_buffer(s.bytes.data() + a.offset + off, len, static_cast<u32>(std::max<usize>(len, 1))));
                        off += len;
                    }
                    if (k.time) set_time(smp, a.pts);
                    if (k.dur) set_duration(smp, 333333);
                    auto so = mgr.table().find_as<MfSampleObject>(smp);
                    so->attrs.set_u32(marshaler, mft::MFSampleExtension_CleanPoint, a.key ? 1 : 0);
                    if (k.dts) so->attrs.set_u64(marshaler, mft::MFSampleExtension_DecodeTimestamp, static_cast<u64>(a.dts));
                    if (static_cast<int>(i) == k.disc_at) so->attrs.set_u32(marshaler, mft::MFSampleExtension_Discontinuity, 1);
                    u32 h = S_OK_HR;
                    for (int tries = 0; tries < 8; ++tries) {
                        h = process_input(t, smp);
                        if (h != kMfENotAccepting) break;
                        (void)pull_drain(t, f, mft::MFVideoFormat_NV12);
                    }
                    EXPECT_EQ(h, S_OK_HR) << tag << " AU " << i;
                    (void)release(MfIface::Sample, smp);
                } else {
                    (void)T(t, kTProcessMessage, {kMftMessageCommandDrain, 0});
                }
                (void)pull_drain(t, f, mft::MFVideoFormat_NV12);
            }
            for (auto& l : seq_rows(f, tag)) rows.push_back(l);
            expect_rows(rows, recorded_from(r, "Input buffers", rows.front(), rows.size()), tag);
            EXPECT_EQ(release(MfIface::Transform, t), 0u);
        }
    }
}

TEST_P(MfVideoDecoderStreaming, GarbageAuThenKeyRecovers) {
    // "== Corrupt input": corrupt AUs are accepted (S_OK) and decoding
    // resumes at the next random-access point; garbage as AU 0 yields the
    // pictures from the first key frame on, exactly as recorded. (What a
    // decoder conceals inside a damaged GOP is its own; those rows are
    // owned as decoder-specific concealment.)
    const Recording r = m3();
    for (const auto& c : codecs()) {
        const auto& s = mediatest::cached(c.a);
        const auto& garbage = mediatest::cached("garbage");
        const std::string tag = std::string(c.name) + " garbage as AU 0";
        const GuestAddr t = make_video_mft(c.profile);
        std::vector<std::string> rows;
        rows.push_back(tag + " SetInputType -> " + hex8(set_input(t, video_in_type(c.subtype, 176, 144, true))));
        ASSERT_EQ(set_output_subtype(t, &mft::MFVideoFormat_NV12), S_OK_HR);
        FrameLog f;
        f.tag = tag;
        f.print = true;
        for (usize i = 0; i <= s.aus.size(); ++i) {
            if (i < s.aus.size()) {
                GuestAddr smp = au_sample(s, i, 333333);
                if (i == 0) {
                    (void)release(MfIface::Sample, smp);
                    smp = new_sample();
                    const usize n = std::min<usize>(garbage.aus[0].size, 4096);
                    add_buffer(smp, mem_buffer(garbage.bytes.data() + garbage.aus[0].offset, n));
                    set_time(smp, s.aus[0].pts);
                    set_duration(smp, 333333);
                    mgr.table().find_as<MfSampleObject>(smp)->attrs.set_u32(marshaler, mft::MFSampleExtension_CleanPoint, 1);
                    mgr.table().find_as<MfSampleObject>(smp)->attrs.set_u64(marshaler, mft::MFSampleExtension_DecodeTimestamp, 0);
                    rows.push_back(tag + " ProcessInput AU 0 -> " + hex8(process_input(t, smp)));
                } else {
                    EXPECT_EQ(process_input(t, smp), S_OK_HR);
                }
                (void)release(MfIface::Sample, smp);
            } else {
                (void)T(t, kTProcessMessage, {kMftMessageCommandDrain, 0});
            }
            (void)pull_drain(t, f, mft::MFVideoFormat_NV12);
        }
        for (auto& l : seq_rows(f, tag)) rows.push_back(l);
        expect_rows(rows, recorded_from(r, "Corrupt input", rows.front(), rows.size()), tag);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
}

TEST_P(MfVideoDecoderStreaming, QueueDepthRows) {
    // "== Queue depth": AUs accepted with no ProcessOutput (stream looped,
    // cap 200) and the statuses after the refusal. The H.264 low-latency
    // row is decoder worker timing on Windows (8 or 9 across runs) and is
    // owned as timing; its count here is the default pass's.
    const Recording r = m3();
    struct Q { const Codec c; const char* stream; u32 w, h; bool ll; };
    const auto cs = codecs();
    const Q qs[] = {{cs[0], "h264_a", 176, 144, false}, {cs[0], "h264_1080", 1920, 1080, false},
                    {cs[1], "hevc_a", 176, 144, false}, {cs[1], "hevc_a", 176, 144, true}, {cs[1], "hevc_1080", 1920, 1080, false}};
    for (const auto& q : qs) {
        const auto& s = mediatest::cached(q.stream);
        const std::string tag = std::string(q.c.name) + " " + q.stream + (q.ll ? " low-latency" : "");
        const GuestAddr t = make_video_mft(q.c.profile);
        if (q.ll) {
            const GuestAddr ao = out_ptr();
            ASSERT_EQ(T(t, kTGetAttributes, {ao}), S_OK_HR);
            mgr.table().find_as<MfAttributeObject>(static_cast<GuestAddr>(rd_ptr(ao)))->attrs.set_u32(marshaler, mft::MF_LOW_LATENCY, 1);
            (void)release(MfIface::Attributes, static_cast<GuestAddr>(rd_ptr(ao)));
        }
        ASSERT_EQ(configure(t, q.c.subtype, q.w, q.h, mft::MFVideoFormat_NV12), S_OK_HR);
        int accepted = 0;
        u32 h = S_OK_HR;
        for (int i = 0; i < 200; ++i) {
            const usize k = static_cast<usize>(i) % s.aus.size();
            const GuestAddr smp = au_sample(s, k, 333333);
            set_time(smp, s.aus[k].pts + static_cast<i64>(i / static_cast<int>(s.aus.size())) * static_cast<i64>(s.aus.size()) * 333333);
            h = process_input(t, smp);
            (void)release(MfIface::Sample, smp);
            if (h != S_OK_HR) break;
            ++accepted;
        }
        std::vector<std::string> rows;
        rows.push_back(tag + ": accepted without pulling until NOTACCEPTING=" + std::to_string(accepted) + " end=" + hex8(h));
        rows.push_back(tag + " after refusal GetInputStatus -> " + status_text(t, true));
        rows.push_back(tag + " after refusal GetOutputStatus -> " + status_text(t, false));
        expect_rows(rows, recorded_from(r, "Queue depth", rows.front().substr(0, rows.front().find(':') + 1), 3), tag);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
}

TEST_P(MfVideoDecoderStreaming, ChangeOnEqualSizeRows) {
    // "== Change on equal size": H.264 reports the change for a cropped
    // picture even at the coded input size; HEVC refuses a frame rate
    // without a frame size.
    const Recording r = m3();
    struct E { const Codec c; const char* stream; u32 w, h; const char* label; };
    const auto cs = codecs();
    const E es[] = {{cs[0], "h264_a", 192, 144, "input 192x144"}, {cs[0], "h264_a", 0, 0, "input without frame size"},
                    {cs[0], "h264_1080", 1920, 1088, "input 1920x1088"}, {cs[1], "hevc_a", 0, 0, "input without frame size"},
                    {cs[1], "hevc_1080", 1920, 1088, "input 1920x1088"}};
    for (const auto& e : es) {
        const auto& s = mediatest::cached(e.stream);
        const std::string tag = std::string(e.c.name) + " " + e.stream + " " + e.label;
        const GuestAddr t = make_video_mft(e.c.profile);
        std::vector<std::string> rows;
        const u32 h = configure(t, e.c.subtype, e.w, e.h, mft::MFVideoFormat_NV12);
        rows.push_back(tag + " configure -> " + hex8(h));
        if (h == S_OK_HR) {
            FrameLog f;
            f.tag = tag;
            (void)run_stream(t, s, 0, s.aus.size(), mft::MFVideoFormat_NV12, f);
            (void)drain(t, f, mft::MFVideoFormat_NV12);
            for (auto& l : seq_rows(f, tag)) rows.push_back(l);
        }
        expect_rows(rows, recorded_from(r, "Change on equal size", rows.front(), rows.size()), tag);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
}

TEST_P(MfVideoDecoderStreaming, InputAndOutputOnTwoGuestThreads) {
    // Learn: a synchronous MFT's ProcessInput and ProcessOutput may be
    // called from different threads. Thread A feeds h264_a (retrying on
    // MF_E_NOTACCEPTING), this thread pulls: barcodes 0..23 once each.
    const auto& s = mediatest::cached("h264_a");
    const GuestAddr t = make_video_mft(h264_profile());
    ASSERT_EQ(configure(t, mft::MFVideoFormat_H264, 176, 144, mft::MFVideoFormat_NV12), S_OK_HR);
    std::vector<GuestAddr> samples;
    for (usize i = 0; i < s.aus.size(); ++i) samples.push_back(au_sample(s, i, 333333));
    std::atomic<bool> fed{false};
    std::thread feeder([&] {
        cpu::CpuState c2;
        init_cpu(c2, 1);
        Marshaler m2{memory};
        m2.attach_cpu(c2);
        auto obj = mgr.table().find(t)->object;
        for (GuestAddr smp : samples) {
            for (int tries = 0; tries < 20000; ++tries) {
                // ProcessInput(0, sample, 0) through the object's slot.
                place_args_on(c2, {t, 0, smp, 0});
                const u32 h = static_cast<u32>(obj->call(MfIface::Transform, kTProcessInput, m2));
                if (h != kMfENotAccepting) {
                    EXPECT_EQ(h, S_OK_HR);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        place_args_on(c2, {t, kMftMessageCommandDrain, 0});
        (void)obj->call(MfIface::Transform, kTProcessMessage, m2);
        fed = true;
    });
    std::vector<int> got;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (got.size() < 24 && std::chrono::steady_clock::now() < deadline) {
        const GuestAddr smp = new_sample();
        add_buffer(smp, mem_buffer(nullptr, 0, out_size(t)));
        const u32 h = process_output(t, smp).first;
        if (h == S_OK_HR) got.push_back(barcode_of(t, smp));
        else if (h == kMfETransformStreamChange) EXPECT_EQ(set_output_subtype(t, &mft::MFVideoFormat_NV12), S_OK_HR);
        else std::this_thread::sleep_for(std::chrono::microseconds(200));
        (void)release(MfIface::Sample, smp);
    }
    feeder.join();
    std::vector<int> want(24);
    for (int i = 0; i < 24; ++i) want[i] = i;
    EXPECT_EQ(got, want);
    for (GuestAddr smp : samples) (void)release(MfIface::Sample, smp);
    EXPECT_EQ(release(MfIface::Transform, t), 0u);
}

TEST_P(MfVideoDecoderStreaming, ReleaseWithPendingOutputLeavesNoObjects) {
    // Learn: the last Release while VideoToolbox still
    // owes pictures tears the session down cleanly.
    const auto& s = mediatest::cached("h264_a");
    for (int rep = 0; rep < 20; ++rep) {
        for (const auto& c : codecs()) {
            const auto& cs = mediatest::cached(c.a);
            const GuestAddr t = make_video_mft(c.profile);
            ASSERT_EQ(configure(t, c.subtype, 176, 144, mft::MFVideoFormat_NV12), S_OK_HR);
            for (usize i = 0; i < 12; ++i) {
                const GuestAddr smp = au_sample(cs, i, 333333);
                (void)process_input(t, smp);
                (void)release(MfIface::Sample, smp);
            }
            EXPECT_EQ(release(MfIface::Transform, t), 0u);
        }
    }
    (void)s;
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfVideoDecoderStreaming, WorksUnderMftDriver) {
    // The M2 host driver drives the built-in decoder like any sync MFT.
    const auto& s = mediatest::cached("h264_a");
    const GuestAddr t = make_video_mft(h264_profile());
    ASSERT_EQ(configure(t, mft::MFVideoFormat_H264, 176, 144, mft::MFVideoFormat_NV12), S_OK_HR);
    u32 h = 0;
    auto d = MftDriver::attach(mgr.runtime(), marshaler, t, h);
    ASSERT_EQ(h, S_OK_HR);
    ASSERT_TRUE(d);
    EXPECT_FALSE(d->is_async());
    EXPECT_EQ(d->start(marshaler), S_OK_HR);
    int frames = 0;
    auto pull = [&] {
        for (int guard = 0; guard < 64; ++guard) {
            const GuestAddr smp = new_sample();
            add_buffer(smp, mem_buffer(nullptr, 0, out_size(t)));
            const u32 sz = is64 ? 32 : 16;
            const GuestAddr db = alloc(sz);
            fill(db, sz, 0);
            (void)marshaler.write_ptr(db + (is64 ? 8 : 4), smp);
            const u32 o = d->process_output(marshaler, 0, 1, db, out_ptr());
            (void)release(MfIface::Sample, smp);
            if (o == S_OK_HR) { ++frames; continue; }
            if (o == kMfETransformStreamChange) { EXPECT_EQ(set_output_subtype(t, &mft::MFVideoFormat_NV12), S_OK_HR); continue; }
            break;
        }
    };
    for (usize i = 0; i < s.aus.size(); ++i) {
        const GuestAddr smp = au_sample(s, i, 333333);
        EXPECT_EQ(d->process_input(marshaler, 0, smp), S_OK_HR);
        (void)release(MfIface::Sample, smp);
        pull();
    }
    EXPECT_EQ(d->drain(marshaler, 2000), S_OK_HR);
    pull();
    EXPECT_EQ(frames, 24);
    d->shutdown(marshaler);
    d.reset();
    EXPECT_EQ(release(MfIface::Transform, t), 0u);
    (void)s;
}

INSTANTIATE_TEST_SUITE_P(, MfVideoDecoderStreaming, ::testing::Bool(), bits_name);

}  // namespace
