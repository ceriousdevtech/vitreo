// SPDX-License-Identifier: LGPL-2.1-only
//
// Decoding to system memory, timed. Disabled by default; run on
// an idle machine (no build, no ctest, no guest app; load < 4):
//
//   build/tests/vitreo_winapi_tests --gtest_also_run_disabled_tests \
//       --gtest_filter='MfDecodeBench.*/x64'
//
// Arms per stream, 15 interleaved repetitions (VITREO_BENCH_REPS), the order
// alternating, each arm 4 passes over the stream with one decoder (a drain
// between passes), medians reported:
//   ref: media/apple IVideoDecoder (VTDecompressionSession, unthrottled) and
//        the NV12 plane copy into a host buffer: the decode with no MF layer;
//   mft: MfVideoDecoderMft through IMFTransform slots 24/25 with Vitreo
//        samples over guest memory, NV12 output.
// Reported: decoded frames/s, process CPU-seconds per 1,000 frames (getrusage RUSAGE_SELF),
// and the MF-layer overhead against ref: of the two medians, and the median of the per-pair
// ratios (each pair runs back to back on the same machine state). One 300-frame arm is
// about 0.1 s of CPU and the same arm varies by +-15-25 % between repetitions (VideoToolbox
// moves between two decode rates, ~550 and ~1100 fps at 1080p H.264): five single-pass
// repetitions measured the same binary anywhere from -24 % to +26 %. The paired median is
// the gate statistic. Gate: <= 5 % fps and <= 10 % CPU-seconds at 1080p60.
//
// Audio arms (DISABLED_SystemMemoryAudio): aac_lc48 looped to 60 s, aac_51
// and mp3_44s looped; ref = media/apple IAudioDecoder (AudioConverter) per
// packet into a host buffer, mft = MfAudioDecoderMft through slots 24/25
// with Vitreo samples over guest memory, Float output. Reported per
// 1,000 packets (access units / MPEG frames); not part of the 7.2 gate.
#include "mft_audio_driver.hpp"

#include "media/codec/aac_config.hpp"
#include "media/contracts/audio_decoder.hpp"
#include "winapi/media/mft/mft_audio_profile.hpp"

#include "media/codec/yuv_convert.hpp"
#include "media/contracts/video_decoder.hpp"
#include "winapi/media/mft/mft_video_profile.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

struct Result {
    double fps{0}, cpu_per_1000{0};
};

// Repetitions per arm (interleaved); medians are reported. VITREO_BENCH_REPS
// overrides it.
const int kReps = [] {
    const char* e = std::getenv("VITREO_BENCH_REPS");
    const int n = e ? std::atoi(e) : 0;
    return n > 0 ? n : 15;
}();
// Passes over the 300-frame stream per arm (one session, a drain between
// passes), so an arm is long enough to average VideoToolbox's rate changes.
constexpr usize kLoops = 4;

double cpu_seconds() {
    rusage u{};
    getrusage(RUSAGE_SELF, &u);
    return static_cast<double>(u.ru_utime.tv_sec + u.ru_stime.tv_sec) +
           static_cast<double>(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

class MfDecodeBench : public MftAudioFixture {
protected:
    /// One ProcessOutput into @p sample through a reused
    /// MFT_OUTPUT_DATA_BUFFER (the fixture's process_output allocates from a
    /// bump region per call, which a long run exhausts).
    u32 pull_into(GuestAddr t, GuestAddr sample) {
        const u32 sz = is64 ? 32 : 16;
        if (!m_db) {
            m_db = alloc(sz);
            m_status = out_ptr();
        }
        fill(m_db, sz, 0);
        EXPECT_TRUE(marshaler.write_ptr(m_db + (is64 ? 8 : 4), sample).is_ok());
        return T(t, kTProcessOutput, {0, 1, m_db, m_status});
    }
    GuestAddr m_db{0}, m_status{0};

    Result ref(vitreo::media::VideoCodec codec, const mediatest::EsStream& s) {
        auto d = vitreo::media::create_video_decoder(codec);
        std::vector<u8> host;
        usize frames = 0;
        const double c0 = cpu_seconds();
        const auto t0 = std::chrono::steady_clock::now();
        auto take = [&](bool wait) {
            while (auto p = d->next_output(wait)) {
                const u32 w = p->image->width(), h = p->image->height();
                host.resize(vitreo::media::codec::yuv_image_bytes(vitreo::media::codec::YuvTarget::Nv12, w, h));
                EXPECT_TRUE(vitreo::media::codec::yuv_write(*p->image, w, h, vitreo::media::codec::YuvTarget::Nv12, host.data(), w, h));
                ++frames;
            }
        };
        for (usize l = 0; l < kLoops; ++l) {
            for (usize i = 0; i < s.aus.size(); ++i) {
                vitreo::media::VideoInput in;
                in.annexb = std::span<const u8>(s.bytes.data() + s.aus[i].offset, s.aus[i].size);
                in.pts = s.aus[i].pts;
                in.has_pts = true;
                in.duration = 166667;
                in.has_duration = true;
                in.index = l * s.aus.size() + i;
                EXPECT_EQ(d->decode(in), vitreo::media::DecodeStatus::Accepted);
                take(true);
            }
            d->drain();
            take(true);
        }
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        EXPECT_EQ(frames, kLoops * s.aus.size());
        return {frames / secs, (cpu_seconds() - c0) * 1000.0 / static_cast<double>(frames)};
    }
    Result mft(const MftVideoProfile& p, const MfGuid& sub, const mediatest::EsStream& s, u32 w, u32 h) {
        const GuestAddr t = make_video_mft(p);
        EXPECT_EQ(configure(t, sub, w, h, mft::MFVideoFormat_NV12), S_OK_HR);
        std::vector<GuestAddr> samples;
        for (usize i = 0; i < s.aus.size(); ++i) samples.push_back(au_sample(s, i, 166667));
        // Two output samples reused (a renderer's pool).
        GuestAddr outs[2] = {new_sample(), new_sample()};
        const u32 size = 4u << 20;
        for (GuestAddr o : outs) add_buffer(o, mem_buffer(nullptr, 0, size * 2));
        usize frames = 0, k = 0;
        auto pull = [&] {
            for (int guard = 0; guard < 64; ++guard) {
                const u32 hr_ = pull_into(t, outs[k & 1]);
                if (hr_ == S_OK_HR) { ++frames; ++k; continue; }
                if (hr_ == kMfETransformStreamChange) { EXPECT_EQ(set_output_subtype(t, &mft::MFVideoFormat_NV12), S_OK_HR); continue; }
                break;
            }
        };
        const double c0 = cpu_seconds();
        const auto t0 = std::chrono::steady_clock::now();
        for (usize l = 0; l < kLoops; ++l) {
            for (GuestAddr smp : samples) {
                u32 hr_ = process_input(t, smp);
                while (hr_ == kMfENotAccepting) {
                    pull();
                    hr_ = process_input(t, smp);
                }
                EXPECT_EQ(hr_, S_OK_HR);
                pull();
            }
            (void)T(t, kTProcessMessage, {kMftMessageCommandDrain, 0});
            pull();
        }
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        EXPECT_EQ(frames, kLoops * s.aus.size());
        for (GuestAddr smp : samples) (void)release(MfIface::Sample, smp);
        for (GuestAddr o : outs) (void)release(MfIface::Sample, o);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        return {frames / secs, (cpu_seconds() - c0) * 1000.0 / static_cast<double>(frames)};
    }
    void run(const char* name, const MftVideoProfile& p, vitreo::media::VideoCodec codec, const MfGuid& sub, u32 w, u32 h) {
        const auto& s = mediatest::cached(name);
        std::vector<Result> r, m;
        (void)ref(codec, s);  // warm-up (VT session, caches)
        // Interleaved, the order alternating (ref first on even repetitions)
        // so neither arm always runs on the clocks the other ramped up.
        std::vector<double> ratio;
        for (int rep = 0; rep < kReps; ++rep) {
            if (rep % 2 == 0) {
                r.push_back(ref(codec, s));
                m.push_back(mft(p, sub, s, w, h));
            } else {
                m.push_back(mft(p, sub, s, w, h));
                r.push_back(ref(codec, s));
            }
            ratio.push_back(m.back().cpu_per_1000 / r.back().cpu_per_1000);
        }
        std::sort(ratio.begin(), ratio.end());
        auto med = [](std::vector<Result> v, bool fps) {
            std::sort(v.begin(), v.end(), [fps](const Result& a, const Result& b) {
                return fps ? a.fps < b.fps : a.cpu_per_1000 < b.cpu_per_1000;
            });
            return fps ? v[v.size() / 2].fps : v[v.size() / 2].cpu_per_1000;
        };
        const double rf = med(r, true), mf = med(m, true), rc = med(r, false), mc = med(m, false);
        std::printf("| %s | %.1f | %.1f | %+.1f %% | %.3f | %.3f | %+.1f %% | %+.1f %% |\n", name, rf, mf, (rf - mf) / rf * 100.0,
                    rc, mc, (mc - rc) / rc * 100.0, (ratio[ratio.size() / 2] - 1.0) * 100.0);
        std::fflush(stdout);
    }
};

// ---- audio ----------------------------------------------------------------------------
struct AudioArm {
    const char* name;
    const MftAudioProfile& profile;
    AudioStreamSpec st;
    usize loops;
};

Result ref_audio(const AudioArm& a, const mediatest::EsStream& s) {
    vitreo::media::AudioDecoderConfig cfg;
    if (a.profile.family == MftAudioFamily::Aac) {
        cfg.codec = vitreo::media::AudioCodec::Aac;
        cfg.audio_specific_config = s.config;
        if (a.st.channels > 2)
            if (auto map = vitreo::media::codec::aac_channel_map(static_cast<u8>(a.st.channels))) cfg.wave_channel_mask = map->wave_mask;
    } else {
        cfg.codec = vitreo::media::AudioCodec::MpegLayer3;
        cfg.sample_rate = a.st.rate;
        cfg.channels = static_cast<u16>(a.st.channels);
    }
    std::string err;
    auto d = vitreo::media::create_audio_decoder(cfg, err);
    EXPECT_TRUE(d) << err;
    std::vector<u8> host;
    usize packets = 0;
    const double c0 = cpu_seconds();
    const auto t0 = std::chrono::steady_clock::now();
    for (usize l = 0; l < a.loops; ++l) {
        for (const auto& au : s.aus) {
            host.clear();
            u32 n = 0;
            EXPECT_TRUE(d->decode(std::span<const u8>(s.bytes.data() + au.offset, au.size), host, n));
            ++packets;
        }
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return {packets / secs, (cpu_seconds() - c0) * 1000.0 / static_cast<double>(packets)};
}

TEST_P(MfDecodeBench, DISABLED_SystemMemoryAudio) {
    if (!is64) GTEST_SKIP() << "one ABI is enough for timing";
    const AudioArm arms[] = {
        {"aac_lc48 x47 (60 s)", aac_profile(), {"aac_lc48", 48000, 2, 0, 1024}, 47},
        {"aac_51 x40", aac_profile(), {"aac_51", 48000, 6, 0, 1024}, 40},
        {"mp3_44s x60", mp3_profile(), {"mp3_44s", 44100, 2, 0, 1152}, 60},
    };
    std::printf("| stream | ref packets/s | mft packets/s | overhead | ref CPU s/1000 | mft CPU s/1000 | CPU overhead | paired CPU overhead |\n");
    std::printf("|---|---|---|---|---|---|---|---|\n");
    for (const auto& a : arms) {
        const auto& s = mediatest::cached(a.st.file);
        std::vector<Result> r, m;
        std::vector<double> ratio;
        (void)ref_audio(a, s);
        auto mft_arm = [&] {
            const GuestAddr t = make_audio(a.profile);
            EXPECT_EQ(set_input(t, stream_type(a.profile, a.st, s)), S_OK_HR);
            EXPECT_EQ(set_output_subtype(t, &mft::MFAudioFormat_Float), S_OK_HR);
            std::vector<GuestAddr> samples;
            for (usize i = 0; i < s.aus.size(); ++i) samples.push_back(au_sample(s, i, 0));
            const GuestAddr out = new_sample();
            add_buffer(out, mem_buffer(nullptr, 0, 1u << 20));
            usize packets = 0;
            const double c0 = cpu_seconds();
            const auto t0 = std::chrono::steady_clock::now();
            auto pull = [&] {
                for (int guard = 0; guard < 64 && pull_into(t, out) == S_OK_HR; ++guard) {
                }
            };
            for (usize l = 0; l < a.loops; ++l) {
                for (GuestAddr smp : samples) {
                    u32 h = process_input(t, smp);
                    while (h == kMfENotAccepting) {
                        pull();
                        h = process_input(t, smp);
                    }
                    EXPECT_EQ(h, S_OK_HR);
                    pull();
                    ++packets;
                }
            }
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            const Result res{packets / secs, (cpu_seconds() - c0) * 1000.0 / static_cast<double>(packets)};
            for (GuestAddr smp : samples) (void)release(MfIface::Sample, smp);
            (void)release(MfIface::Sample, out);
            EXPECT_EQ(release(MfIface::Transform, t), 0u);
            return res;
        };
        for (int rep = 0; rep < kReps; ++rep) {
            if (rep % 2 == 0) {
                r.push_back(ref_audio(a, s));
                m.push_back(mft_arm());
            } else {
                m.push_back(mft_arm());
                r.push_back(ref_audio(a, s));
            }
            ratio.push_back(m.back().cpu_per_1000 / r.back().cpu_per_1000);
        }
        std::sort(ratio.begin(), ratio.end());
        auto med = [](std::vector<Result> v, bool fps) {
            std::sort(v.begin(), v.end(), [fps](const Result& x, const Result& y) {
                return fps ? x.fps < y.fps : x.cpu_per_1000 < y.cpu_per_1000;
            });
            return fps ? v[v.size() / 2].fps : v[v.size() / 2].cpu_per_1000;
        };
        const double rf = med(r, true), mf = med(m, true), rc = med(r, false), mc = med(m, false);
        std::printf("| %s | %.0f | %.0f | %+.1f %% | %.4f | %.4f | %+.1f %% | %+.1f %% |\n", a.name, rf, mf, (rf - mf) / rf * 100.0,
                    rc, mc, (mc - rc) / rc * 100.0, (ratio[ratio.size() / 2] - 1.0) * 100.0);
        std::fflush(stdout);
    }
}

TEST_P(MfDecodeBench, DISABLED_SystemMemory) {
    if (!is64) GTEST_SKIP() << "one ABI is enough for timing";
    std::printf("| stream | ref fps | mft fps | fps overhead | ref CPU s/1000 | mft CPU s/1000 | CPU overhead | paired CPU overhead |\n");
    std::printf("|---|---|---|---|---|---|---|---|\n");
    run("h264_bench_1080p60", h264_profile(), vitreo::media::VideoCodec::H264, mft::MFVideoFormat_H264, 1920, 1080);
    run("hevc_bench_1080p60", hevc_profile(), vitreo::media::VideoCodec::Hevc, mft::MFVideoFormat_HEVC, 1920, 1080);
    run("hevc10_bench_1080p60", hevc_profile(), vitreo::media::VideoCodec::Hevc, mft::MFVideoFormat_HEVC, 1920, 1080);
    // h264_bench_2160p30 is not run here: 300 2160p access units and two
    // 2160p output samples do not fit the fixture's 64 MiB guest heap.
}

INSTANTIATE_TEST_SUITE_P(, MfDecodeBench, ::testing::Bool(), bits_name);

}  // namespace
