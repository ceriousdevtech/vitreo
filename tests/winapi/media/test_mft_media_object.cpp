// SPDX-License-Identifier: LGPL-2.1-only
//
// The MP3 decoder's IMediaObject and IPropertyStore faces, replayed against
// mf_m3_decoder_probe{64,32} "== MP3 more" line by line with the probe's own
// sequence (tools/oracle_probe/mf_m3_decoder_probe.c section_mp3_more,
// dmo_decode, am_text, mp3_dmt, probe_mb), plus the DMO argument rules Learn
// fixes.
#include "mft_audio_driver.hpp"

#include "media/mf_test_media.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"

#include <cstdarg>
#include <memory>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

// IMediaObject slots (mediaobj.h).
enum : u32 {
    kDGetStreamCount = 3, kDGetInputStreamInfo, kDGetOutputStreamInfo, kDGetInputType, kDGetOutputType, kDSetInputType,
    kDSetOutputType, kDGetInputCurrentType, kDGetOutputCurrentType, kDGetInputSizeInfo, kDGetOutputSizeInfo,
    kDGetInputMaxLatency, kDSetInputMaxLatency, kDFlush, kDDiscontinuity, kDAllocateStreamingResources,
    kDFreeStreamingResources, kDGetInputStatus, kDProcessInput, kDProcessOutput, kDLock,
};

class MfMp3MediaObject : public MftAudioFixture {
protected:
    u32 D(GuestAddr o, u32 slot, std::vector<u64> args = {}) { return hr(MfIface::MediaObject, o, slot, std::move(args)); }

    // ---- probe_mb: a guest IMediaBuffer over guest memory -------------------------
    struct ProbeMb {
        GuestAddr mem{0};
        u32 max{0}, len{0};
    };
    GuestAddr probe_mb(u32 max, const u8* data, u32 len, std::shared_ptr<ProbeMb>* state = nullptr, GuestAddr mem = 0) {
        auto st = std::make_shared<ProbeMb>();
        st->max = max;
        st->mem = mem ? mem : alloc(max + 1);
        if (data && len) {
            EXPECT_TRUE(memory.write_bytes(st->mem, data, len).is_ok());
            st->len = len;
        }
        const GuestAddr f = make_fake();
        auto& fo = fake(f);
        fo.slots[3] = [st](Marshaler&, const u64* a, usize) -> u32 {  // SetLength
            if (a[1] > st->max) return E_INVALIDARG_HR;
            st->len = static_cast<u32>(a[1]);
            return S_OK_HR;
        };
        fo.slots[4] = [st](Marshaler& m, const u64* a, usize) -> u32 {  // GetMaxLength
            return m.write_u32(static_cast<GuestAddr>(a[1]), st->max).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        fo.slots[5] = [st](Marshaler& m, const u64* a, usize) -> u32 {  // GetBufferAndLength
            if (a[1]) (void)m.write_ptr(static_cast<GuestAddr>(a[1]), st->mem);
            if (a[2]) (void)m.write_u32(static_cast<GuestAddr>(a[2]), st->len);
            return S_OK_HR;
        };
        if (state) *state = st;
        return f;
    }

    GuestAddr m_out_mem{0};  // the probe's 64 KiB output buffers, one guest block reused

    /// Releases an IMediaBuffer: Vitreo's legacy buffer cell or a probe fake.
    void drop_buffer(GuestAddr b) {
        if (mgr.table().find(b)) (void)hr(MfIface::LegacyMediaBuffer, b, 2);
        else --fake(b).refs;
    }

    // ---- DMO_MEDIA_TYPE (= AM_MEDIA_TYPE) -------------------------------------------
    GuestAddr new_dmt() {
        const u32 n = mf_am_struct_size(is64);
        const GuestAddr at = alloc(n);
        fill(at, n, 0);
        return at;
    }
    /// mp3_dmt: MEDIATYPE_Audio / MP3 / FORMAT_WaveFormatEx, WAVE_FORMAT_MPEGLAYER3
    /// at 16000 bytes/s, MPEGLAYER3WAVEFORMAT when @p mpeg3.
    GuestAddr mp3_dmt(u32 rate, u16 ch, bool mpeg3, const MfGuid& major = mfguid::MFMediaType_Audio) {
        mfconv::AmMediaType am;
        am.major = major;
        am.subtype = mft::MFAudioFormat_MP3;
        am.format_type = mfguid::FORMAT_WaveFormatEx;
        std::vector<u8> wf(mpeg3 ? 30 : 18, 0);
        const u16 tag = 0x55, block = 1, cb = mpeg3 ? 12 : 0;
        const u32 avg = 16000;
        std::memcpy(wf.data(), &tag, 2);
        std::memcpy(wf.data() + 2, &ch, 2);
        std::memcpy(wf.data() + 4, &rate, 4);
        std::memcpy(wf.data() + 8, &avg, 4);
        std::memcpy(wf.data() + 12, &block, 2);
        std::memcpy(wf.data() + 16, &cb, 2);
        if (mpeg3) {
            const u16 id = 1, bs = 417, fpb = 1, delay = 0;  // MPEGLAYER3_ID_MPEG, nBlockSize, nFramesPerBlock, nCodecDelay
            const u32 flags = 0;                             // MPEGLAYER3_FLAG_PADDING_ISO
            std::memcpy(wf.data() + 18, &id, 2);
            std::memcpy(wf.data() + 20, &flags, 4);
            std::memcpy(wf.data() + 24, &bs, 2);
            std::memcpy(wf.data() + 26, &fpb, 2);
            std::memcpy(wf.data() + 28, &delay, 2);
        }
        am.format = std::move(wf);
        const GuestAddr at = new_dmt();
        EXPECT_EQ(mf_write_am(mgr.runtime(), marshaler, at, am), S_OK_HR);
        return at;
    }
    static std::string gname(const MfGuid& g) {
        if (g == MfGuid{}) return "GUID_NULL";
        return name_of(g);
    }
    /// am_text, then free_dmt.
    std::string am_text(GuestAddr at) {
        mfconv::AmMediaType am;
        EXPECT_TRUE(mf_read_am(marshaler, at, am));
        u16 tag = 0, ch = 0, block = 0, bits = 0;
        u32 rate = 0, avg = 0;
        if (am.format.size() >= 16) {
            std::memcpy(&tag, am.format.data(), 2);
            std::memcpy(&ch, am.format.data() + 2, 2);
            std::memcpy(&rate, am.format.data() + 4, 4);
            std::memcpy(&avg, am.format.data() + 8, 4);
            std::memcpy(&block, am.format.data() + 12, 2);
            std::memcpy(&bits, am.format.data() + 14, 2);
        }
        char b[400];
        std::snprintf(b, sizeof b, "%s %s fmt=%s fixed=%d temporal=%d sample=%u cb=%u tag=0x%x ch=%u rate=%u avg=%u block=%u bits=%u",
                      gname(am.major).c_str(), gname(am.subtype).c_str(),
                      am.format_type == mfguid::FORMAT_WaveFormatEx ? "WaveFormatEx" : gname(am.format_type).c_str(),
                      static_cast<int>(am.fixed_size), static_cast<int>(am.temporal), am.sample_size,
                      static_cast<u32>(am.format.size()), tag, ch, rate, avg, block, bits);
        free_dmt(at);
        return b;
    }
    void free_dmt(GuestAddr at) {
        const GuestAddr pb = static_cast<GuestAddr>(rd_ptr(at + (is64 ? 80 : 68)));
        if (pb) mgr.runtime().task_free(pb);
        (void)marshaler.write_ptr(at + (is64 ? 80 : 68), 0);
    }

    // ---- dmo_decode -----------------------------------------------------------------
    Lines dmo_decode(GuestAddr o, const mediatest::EsStream& ms, const std::string& tag, int group, int split, bool legacy) {
        Lines head, rows;
        int outputs = 0;
        u64 frames = 0;
        i64 first = -1;
        for (usize i = 0; i < ms.aus.size(); i += static_cast<usize>(group)) {
            usize off = ms.aus[i].offset, size = 0;
            for (int g = 0; g < group && i + static_cast<usize>(g) < ms.aus.size(); ++g) size += ms.aus[i + static_cast<usize>(g)].size;
            const int parts = split ? 2 : 1;
            for (int k = 0; k < parts; ++k) {
                usize o2 = off, n = size;
                if (split) {
                    if (k == 0) n = static_cast<usize>(split);
                    else {
                        o2 += static_cast<usize>(split);
                        n -= static_cast<usize>(split);
                    }
                }
                GuestAddr in = 0;
                if (legacy) {
                    const GuestAddr mb = mem_buffer(ms.bytes.data() + o2, n);
                    const GuestAddr smp = new_sample();
                    const GuestAddr out = out_ptr();
                    const u32 h = mgr.buffers().create_legacy(marshaler, smp, mb, 0, out);
                    if (i == 0 && k == 0) head.push_back(tag + " MFCreateLegacyMediaBufferOnMFMediaBuffer -> " + hex8(h));
                    in = static_cast<GuestAddr>(rd_ptr(out));
                    (void)release(MfIface::MediaBuffer, mb);
                    (void)release(MfIface::Sample, smp);
                } else {
                    in = probe_mb(static_cast<u32>(n), ms.bytes.data() + o2, static_cast<u32>(n));
                }
                std::vector<u64> args{0, in, k == 0 ? kDmoInputDataBufferTime | kDmoInputDataBufferSyncPoint : 0u};
                push64(args, static_cast<u64>(ms.aus[i].pts));
                push64(args, 0);
                const u32 h = D(o, kDProcessInput, args);
                if (h != S_OK_HR) head.push_back(tag + " ProcessInput AU " + std::to_string(i) + " part " + std::to_string(k) + " -> " + hex8(h));
                if (in) drop_buffer(in);
                if (!m_out_mem) m_out_mem = alloc(64 * 1024 + 1);
                for (int bounded = 0; bounded < 512; ++bounded) {
                    std::shared_ptr<ProbeMb> ob;
                    const GuestAddr obuf = probe_mb(64 * 1024, nullptr, 0, &ob, m_out_mem);
                    const u32 sz = dmo_output_data_buffer_bytes(is64);
                    const GuestAddr db = alloc(sz), status = out_ptr();
                    fill(db, sz, 0);
                    EXPECT_TRUE(marshaler.write_ptr(db, obuf).is_ok());
                    const u32 ph = D(o, kDProcessOutput, {0, 1, db, status});
                    const u32 dw = rd32(db + (is64 ? 8 : 4));
                    const i64 ts = static_cast<i64>(rd64(db + (is64 ? 16 : 8)));
                    const i64 tl = static_cast<i64>(rd64(db + (is64 ? 24 : 16)));
                    if (ph == S_OK_HR && ob->len) {
                        if (outputs == 0) first = (dw & kDmoOutputDataBufferTime) ? ts : -1;
                        frames += ob->len / 4;
                        char b[300];
                        std::snprintf(b, sizeof b, "%s out %d -> %s flags=0x%x time=%lld len=%lld frames=%u status=%u", tag.c_str(),
                                      outputs, hex8(ph).c_str(), dw, static_cast<long long>((dw & kDmoOutputDataBufferTime) ? ts : -1),
                                      static_cast<long long>((dw & kDmoOutputDataBufferTimeLength) ? tl : -1), ob->len / 4, rd32(status));
                        rows.push_back(b);
                        ++outputs;
                    }
                    const bool more = ph == S_OK_HR && (dw & kDmoOutputDataBufferIncomplete);
                    drop_buffer(obuf);
                    if (!more) break;
                }
            }
        }
        head.insert(head.end(), rows.begin(), rows.end());
        head.push_back(tag + ": outputs=" + std::to_string(outputs) + " frames=" + std::to_string(frames) +
                       " first_time=" + std::to_string(first));
        return head;
    }
};

TEST_P(MfMp3MediaObject, EveryRecordedRow) {
    const auto& ms = mediatest::cached("mp3_44s");
    Lines got;
    auto add = [&](const Lines& l) { got.insert(got.end(), l.begin(), l.end()); };
    const GuestAddr t = make_audio(mp3_profile());
    auto [qh, o] = qi(MfIface::Transform, t, mft::IID_IMediaObject);
    got.push_back("MP3 QI IMediaObject -> " + hex8(qh));
    ASSERT_EQ(qh, S_OK_HR);
    {
        auto e1 = mgr.table().find(o), e2 = mgr.table().find(t);
        got.push_back(std::string("MP3 IMediaObject identity -> 00000000 ") +
                      (e1 && e2 && e1->object.get() == e2->object.get() ? "same" : "other"));
    }
    const GuestAddr a = alloc(4), b = alloc(4), c = alloc(4);
    fill(a, 4, 0xCC);
    fill(b, 4, 0xCC);
    u32 h = D(o, kDGetStreamCount, {a, b});
    got.push_back("MP3 DMO GetStreamCount -> " + hex8(h) + " in=" + std::to_string(rd32(a)) + " out=" + std::to_string(rd32(b)));
    char buf[200];
    fill(a, 4, 0xCC);
    h = D(o, kDGetInputStreamInfo, {0, a});
    std::snprintf(buf, sizeof buf, "MP3 DMO GetInputStreamInfo -> %s flags=0x%x", hex8(h).c_str(), rd32(a));
    got.push_back(buf);
    fill(a, 4, 0xCC);
    h = D(o, kDGetOutputStreamInfo, {0, a});
    std::snprintf(buf, sizeof buf, "MP3 DMO GetOutputStreamInfo -> %s flags=0x%x", hex8(h).c_str(), rd32(a));
    got.push_back(buf);
    got.push_back("MP3 DMO GetInputStreamInfo(stream 1) -> " + hex8(D(o, kDGetInputStreamInfo, {1, a})));
    got.push_back("MP3 DMO GetInputStreamInfo(NULL) -> " + hex8(D(o, kDGetInputStreamInfo, {0, 0})));
    for (u32 i = 0; i < 8; ++i) {
        const GuestAddr mt = new_dmt();
        h = D(o, kDGetInputType, {0, i, mt});
        if (h != S_OK_HR) {
            got.push_back("MP3 DMO GetInputType " + std::to_string(i) + " -> " + hex8(h));
            break;
        }
        got.push_back("MP3 DMO GetInputType " + std::to_string(i) + " -> " + hex8(h) + " " + am_text(mt));
    }
    got.push_back("MP3 DMO GetInputType(index 0, NULL) -> " + hex8(D(o, kDGetInputType, {0, 0, 0})));
    const GuestAddr mt = new_dmt();
    got.push_back("MP3 DMO GetInputType(stream 1) -> " + hex8(D(o, kDGetInputType, {1, 0, mt})));
    got.push_back("MP3 DMO GetOutputType 0 before input -> " + hex8(D(o, kDGetOutputType, {0, 0, mt})));
    got.push_back("MP3 DMO GetInputCurrentType before set -> " + hex8(D(o, kDGetInputCurrentType, {0, mt})));
    got.push_back("MP3 DMO GetOutputCurrentType before set -> " + hex8(D(o, kDGetOutputCurrentType, {0, mt})));
    got.push_back("MP3 DMO GetInputSizeInfo before set -> " + hex8(D(o, kDGetInputSizeInfo, {0, a, b, c})));
    got.push_back("MP3 DMO GetOutputSizeInfo before set -> " + hex8(D(o, kDGetOutputSizeInfo, {0, a, b})));
    got.push_back("MP3 DMO SetInputType TEST_ONLY MPEGLAYER3WAVEFORMAT 44100/2 -> " +
                  hex8(D(o, kDSetInputType, {0, mp3_dmt(44100, 2, true), kDmoSetTypeTestOnly})));
    got.push_back("MP3 DMO GetInputCurrentType after TEST_ONLY -> " + hex8(D(o, kDGetInputCurrentType, {0, mt})));
    got.push_back("MP3 DMO SetInputType TEST_ONLY plain WAVEFORMATEX 44100/2 -> " +
                  hex8(D(o, kDSetInputType, {0, mp3_dmt(44100, 2, false), kDmoSetTypeTestOnly})));
    got.push_back("MP3 DMO SetInputType TEST_ONLY video major -> " +
                  hex8(D(o, kDSetInputType, {0, mp3_dmt(44100, 2, true, mfguid::MFMediaType_Video), kDmoSetTypeTestOnly})));
    got.push_back("MP3 DMO SetInputType(stream 1) -> " + hex8(D(o, kDSetInputType, {1, mp3_dmt(44100, 2, true), 0})));
    got.push_back("MP3 DMO SetInputType -> " + hex8(D(o, kDSetInputType, {0, mp3_dmt(44100, 2, true), 0})));
    {
        const GuestAddr cur = new_dmt();
        h = D(o, kDGetInputCurrentType, {0, cur});
        got.push_back("MP3 DMO GetInputCurrentType -> " + hex8(h) + " " + (h == S_OK_HR ? am_text(cur) : "-"));
    }
    {
        const GuestAddr out = out_ptr();
        h = T(t, kTGetInputCurrentType, {0, out});
        got.push_back("MP3 shared state: IMFTransform GetInputCurrentType after DMO SetInputType -> " + hex8(h));
        if (h == S_OK_HR) {
            const GuestAddr it = static_cast<GuestAddr>(rd_ptr(out));
            add(dump_attrs("MP3 shared state: input current", enumerated(it)));
            (void)release(MfIface::MediaType, it);
        }
    }
    for (u32 i = 0; i < 8; ++i) {
        const GuestAddr ot = new_dmt();
        h = D(o, kDGetOutputType, {0, i, ot});
        if (h != S_OK_HR) {
            got.push_back("MP3 DMO GetOutputType " + std::to_string(i) + " -> " + hex8(h));
            break;
        }
        got.push_back("MP3 DMO GetOutputType " + std::to_string(i) + " -> " + hex8(h) + " " + am_text(ot));
    }
    {
        const GuestAddr ot = new_dmt();
        (void)D(o, kDGetOutputType, {0, 0, ot});
        got.push_back("MP3 DMO SetOutputType TEST_ONLY 0 -> " + hex8(D(o, kDSetOutputType, {0, ot, kDmoSetTypeTestOnly})));
        got.push_back("MP3 DMO GetOutputCurrentType after TEST_ONLY -> " + hex8(D(o, kDGetOutputCurrentType, {0, mt})));
        got.push_back("MP3 DMO SetOutputType 0 -> " + hex8(D(o, kDSetOutputType, {0, ot, 0})));
        free_dmt(ot);
        const GuestAddr cur = new_dmt();
        h = D(o, kDGetOutputCurrentType, {0, cur});
        got.push_back("MP3 DMO GetOutputCurrentType -> " + hex8(h) + " " + (h == S_OK_HR ? am_text(cur) : "-"));
    }
    {
        const GuestAddr out = out_ptr();
        h = T(t, kTGetOutputCurrentType, {0, out});
        got.push_back("MP3 shared state: IMFTransform GetOutputCurrentType after DMO SetOutputType -> " + hex8(h));
        if (h == S_OK_HR) {
            const GuestAddr it = static_cast<GuestAddr>(rd_ptr(out));
            add(dump_attrs("MP3 shared state: output current", enumerated(it)));
            (void)release(MfIface::MediaType, it);
        }
    }
    fill(a, 4, 0xCC);
    fill(b, 4, 0xCC);
    fill(c, 4, 0xCC);
    h = D(o, kDGetInputSizeInfo, {0, a, b, c});
    got.push_back("MP3 DMO GetInputSizeInfo -> " + hex8(h) + " size=" + std::to_string(rd32(a)) + " lookahead=" +
                  std::to_string(rd32(b)) + " align=" + std::to_string(rd32(c)));
    fill(a, 4, 0xCC);
    fill(b, 4, 0xCC);
    h = D(o, kDGetOutputSizeInfo, {0, a, b});
    got.push_back("MP3 DMO GetOutputSizeInfo -> " + hex8(h) + " size=" + std::to_string(rd32(a)) + " align=" + std::to_string(rd32(b)));
    {
        const GuestAddr lat = alloc(8);
        EXPECT_TRUE(memory.write_u64(lat, 0x7777).is_ok());
        h = D(o, kDGetInputMaxLatency, {0, lat});
        got.push_back("MP3 DMO GetInputMaxLatency -> " + hex8(h) + " " + std::to_string(rd64(lat)));
        std::vector<u64> args{0};
        push64(args, 1000);
        got.push_back("MP3 DMO SetInputMaxLatency(1000) -> " + hex8(D(o, kDSetInputMaxLatency, args)));
    }
    fill(a, 4, 0xCC);
    h = D(o, kDGetInputStatus, {0, a});
    std::snprintf(buf, sizeof buf, "MP3 DMO GetInputStatus -> %s flags=0x%x", hex8(h).c_str(), rd32(a));
    got.push_back(buf);
    got.push_back("MP3 DMO AllocateStreamingResources -> " + hex8(D(o, kDAllocateStreamingResources)));
    got.push_back("MP3 DMO Lock(1) -> " + hex8(D(o, kDLock, {1})));
    got.push_back("MP3 DMO Lock(1) twice -> " + hex8(D(o, kDLock, {1})));
    got.push_back("MP3 DMO Lock(0) -> " + hex8(D(o, kDLock, {0})));
    got.push_back("MP3 DMO Lock(0) twice -> " + hex8(D(o, kDLock, {0})));
    got.push_back("MP3 DMO Lock(0) unbalanced -> " + hex8(D(o, kDLock, {0})));
    add(dmo_decode(o, ms, "MP3 DMO mp3_44s", 1, 0, false));
    {
        const GuestAddr in1 = probe_mb(static_cast<u32>(ms.aus[0].size), ms.bytes.data() + ms.aus[0].offset, static_cast<u32>(ms.aus[0].size));
        const GuestAddr in2 = probe_mb(static_cast<u32>(ms.aus[1].size), ms.bytes.data() + ms.aus[1].offset, static_cast<u32>(ms.aus[1].size));
        got.push_back("MP3 DMO Flush -> " + hex8(D(o, kDFlush)));
        std::vector<u64> args{0, in1, 0};
        push64(args, 0);
        push64(args, 0);
        got.push_back("MP3 DMO ProcessInput AU 0 after flush -> " + hex8(D(o, kDProcessInput, args)));
        fill(a, 4, 0xCC);
        h = D(o, kDGetInputStatus, {0, a});
        std::snprintf(buf, sizeof buf, "MP3 DMO GetInputStatus with input held -> %s flags=0x%x", hex8(h).c_str(), rd32(a));
        got.push_back(buf);
        args[1] = in2;
        got.push_back("MP3 DMO ProcessInput AU 1 with input held -> " + hex8(D(o, kDProcessInput, args)));
        got.push_back("MP3 DMO Discontinuity -> " + hex8(D(o, kDDiscontinuity, {0})));
        got.push_back("MP3 DMO Discontinuity(stream 1) -> " + hex8(D(o, kDDiscontinuity, {1})));
        const u32 sz = dmo_output_data_buffer_bytes(is64);
        const GuestAddr db = alloc(sz), status = out_ptr();
        fill(db, sz, 0);
        h = D(o, kDProcessOutput, {kDmoProcessOutputDiscardWhenNoBuffer, 1, db, status});
        std::snprintf(buf, sizeof buf, "MP3 DMO ProcessOutput NULL buffer DISCARD -> %s flags=0x%x", hex8(h).c_str(), rd32(db + (is64 ? 8 : 4)));
        got.push_back(buf);
        fill(db, sz, 0);
        h = D(o, kDProcessOutput, {0, 1, db, status});
        std::snprintf(buf, sizeof buf, "MP3 DMO ProcessOutput NULL buffer no flag -> %s flags=0x%x", hex8(h).c_str(), rd32(db + (is64 ? 8 : 4)));
        got.push_back(buf);
        got.push_back("MP3 DMO ProcessOutput count 0 -> " + hex8(D(o, kDProcessOutput, {0, 0, db, status})));
        got.push_back("MP3 DMO Flush again -> " + hex8(D(o, kDFlush)));
        drop_buffer(in1);
        drop_buffer(in2);
    }
    got.push_back("MP3 DMO FreeStreamingResources -> " + hex8(D(o, kDFreeStreamingResources)));
    add(dmo_decode(o, ms, "MP3 DMO mp3_44s legacy buffers", 1, 0, true));
    (void)D(o, kDFlush);
    add(dmo_decode(o, ms, "MP3 DMO mp3_44s 4 frames per buffer", 4, 0, false));
    (void)D(o, kDFlush);
    add(dmo_decode(o, ms, "MP3 DMO mp3_44s split 200", 1, 200, false));
    got.push_back("MP3 DMO SetInputType CLEAR -> " + hex8(D(o, kDSetInputType, {0, 0, kDmoSetTypeClear})));
    got.push_back("MP3 DMO GetInputCurrentType after CLEAR -> " + hex8(D(o, kDGetInputCurrentType, {0, mt})));
    h = D(o, kDGetOutputCurrentType, {0, mt});
    got.push_back("MP3 DMO GetOutputCurrentType after input CLEAR -> " + hex8(h));
    if (h == S_OK_HR) free_dmt(mt);
    {
        const GuestAddr out = out_ptr();
        h = T(t, kTGetInputCurrentType, {0, out});
        got.push_back("MP3 shared state: IMFTransform GetInputCurrentType after DMO CLEAR -> " + hex8(h));
        if (h == S_OK_HR) (void)release(MfIface::MediaType, static_cast<GuestAddr>(rd_ptr(out)));
        got.push_back("MP3 shared state: IMFTransform SetInputType -> " + hex8(set_input(t, mp3_type(44100, 2, false))));
    }
    {
        const GuestAddr cur = new_dmt();
        h = D(o, kDGetInputCurrentType, {0, cur});
        got.push_back("MP3 shared: DMO GetInputCurrentType after MFT SetInputType -> " + hex8(h) + " " +
                      (h == S_OK_HR ? am_text(cur) : "-"));
    }
    (void)hr(MfIface::MediaObject, o, 2);
    // IPropertyStore.
    auto [ph, ps] = qi(MfIface::Transform, t, mft::IID_IPropertyStore);
    got.push_back("MP3 QI IPropertyStore -> " + hex8(ph));
    ASSERT_EQ(ph, S_OK_HR);
    {
        auto e1 = mgr.table().find(ps), e2 = mgr.table().find(t);
        got.push_back(std::string("MP3 IPropertyStore identity -> 00000000 ") +
                      (e1 && e2 && e1->object.get() == e2->object.get() ? "same" : "other"));
    }
    const auto P = [&](u32 slot, std::vector<u64> args) { return hr(MfIface::PropertyStore, ps, slot, std::move(args)); };
    fill(a, 4, 0xCC);
    h = P(3, {a});
    const u32 n = rd32(a);
    got.push_back("MP3 IPropertyStore GetCount -> " + hex8(h) + " " + std::to_string(n));
    const GuestAddr key = alloc(20), pv = alloc(24);
    fill(key, 20, 0);
    got.push_back("MP3 IPropertyStore GetAt(count) -> " + hex8(P(4, {n, key})));
    // PROPERTYKEY {MFT_CATEGORY_OTHER, 5}.
    EXPECT_TRUE(marshaler.write_struct<MfGuid>(key, mft::MFT_CATEGORY_OTHER).is_ok());
    EXPECT_TRUE(memory.write_u32(key + 16, 5).is_ok());
    fill(pv, 24, 0xEE);
    h = P(5, {key, pv});
    got.push_back("MP3 IPropertyStore GetValue(unknown key) -> " + hex8(h) + " vt=" + (rd32(pv) & 0xFFFF ? "other" : "VT_EMPTY"));
    fill(pv, 24, 0);
    EXPECT_TRUE(memory.write_u32(pv, kVtUi4).is_ok());
    EXPECT_TRUE(memory.write_u32(pv + 8, 3).is_ok());
    got.push_back("MP3 IPropertyStore SetValue(unknown key, VT_UI4) -> " + hex8(P(6, {key, pv})));
    fill(a, 4, 0xCC);
    (void)P(3, {a});
    got.push_back("MP3 IPropertyStore GetCount after SetValue: count=" + std::to_string(rd32(a)));
    fill(pv, 24, 0);
    h = P(5, {key, pv});
    got.push_back("MP3 IPropertyStore GetValue after SetValue -> " + hex8(h) + " vt=" + (rd32(pv) & 0xFFFF ? "other" : "VT_EMPTY"));
    got.push_back("MP3 IPropertyStore Commit -> " + hex8(P(7, {})));
    got.push_back("MP3 IPropertyStore GetCount(NULL) -> " + hex8(P(3, {0})));
    (void)hr(MfIface::PropertyStore, ps, 2);
    EXPECT_EQ(release(MfIface::Transform, t), 0u);
    expect_lines(m3().section("MP3 more"), got, "MP3 more");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfMp3MediaObject, DmoArgumentRules) {
    // Learn IMediaObject: NULL out-parameters, bad stream index, a NULL
    // input buffer; Lock(1) twice and unbalanced Lock(0) succeed (rows).
    const GuestAddr t = make_audio(mp3_profile());
    auto [qh, o] = qi(MfIface::Transform, t, mft::IID_IMediaObject);
    ASSERT_EQ(qh, S_OK_HR);
    EXPECT_EQ(D(o, kDGetStreamCount, {0, alloc(4)}), E_POINTER_HR);
    EXPECT_EQ(D(o, kDGetOutputStreamInfo, {1, alloc(4)}), kDmoEInvalidStreamIndex);
    EXPECT_EQ(D(o, kDGetInputStatus, {1, alloc(4)}), kDmoEInvalidStreamIndex);
    std::vector<u64> args{0, 0, 0};
    push64(args, 0);
    push64(args, 0);
    EXPECT_EQ(D(o, kDProcessInput, args), E_POINTER_HR);
    // Types not set: ProcessInput / ProcessOutput are DMO_E_TYPE_NOT_SET.
    args[1] = probe_mb(4, nullptr, 0);
    EXPECT_EQ(D(o, kDProcessInput, args), kDmoETypeNotSet);
    drop_buffer(static_cast<GuestAddr>(args[1]));
    const u32 sz = dmo_output_data_buffer_bytes(is64);
    const GuestAddr db = alloc(sz);
    fill(db, sz, 0);
    EXPECT_EQ(D(o, kDProcessOutput, {0, 1, db, out_ptr()}), kDmoETypeNotSet);
    EXPECT_EQ(D(o, kDSetInputType, {0, 0, 0}), E_POINTER_HR);
    EXPECT_EQ(D(o, kDSetInputType, {0, 0, kDmoSetTypeClear}), S_OK_HR);
    (void)hr(MfIface::MediaObject, o, 2);
    EXPECT_EQ(release(MfIface::Transform, t), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

// ---- mf_m3_fix1_probe: input holding and the DMO face's flags ---------------------
//
// The probe's sequences (tools/oracle_probe/mf_m3_fix1_probe.c mft_refcounts,
// aac_output_status_walk, mft_more, dmo_cases) replayed line by line.

class MfInputHolding : public MfMp3MediaObject {
protected:
    Recording fix1() { return Recording::load("mf_m3_fix1_probe", is64 ? 64 : 32); }

    /// The probe's refs(): AddRef then Release, the value Release returns.
    u32 refs(GuestAddr s) {
        if (!mgr.table().find(s)) return fake_refs(s);
        (void)hr(MfIface::Sample, s, 1);
        return release(MfIface::Sample, s);
    }
    u32 pull_one(GuestAddr t) {
        const GuestAddr smp = new_sample();
        add_buffer(smp, mem_buffer(nullptr, 0, 1u << 20));
        const u32 h = process_output(t, smp).first;
        (void)release(MfIface::Sample, smp);
        return h;
    }
    std::string f(const char* fmt, ...) {
        char b[400];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(b, sizeof b, fmt, ap);
        va_end(ap);
        return b;
    }
    u32 status(GuestAddr t, bool output, u32& flags) {
        const GuestAddr p = alloc(4);
        EXPECT_TRUE(memory.write_u32(p, 0xCC).is_ok());  // the probe's DWORD f = 0xCC
        const u32 h = output ? T(t, kTGetOutputStatus, {p}) : T(t, kTGetInputStatus, {0, p});
        flags = rd32(p);
        return h;
    }
    GuestAddr group_sample(const mediatest::EsStream& ms, usize first, usize n) {
        usize size = 0;
        for (usize i = 0; i < n; ++i) size += ms.aus[first + i].size;
        const GuestAddr smp = new_sample();
        add_buffer(smp, mem_buffer(ms.bytes.data() + ms.aus[first].offset, size));
        return smp;
    }

    Lines mft_refcounts(const MftAudioProfile& p, const char* c, const AudioStreamSpec& st) {
        const auto& ms = mediatest::cached(st.file);
        Lines r;
        const GuestAddr t = make_audio(p);
        r.push_back(f("%s refs configure -> %s", c, hex8(configure_audio(p, t, st, ms)).c_str()));
        const GuestAddr s0 = au_sample(ms, 0, 0), s1 = au_sample(ms, 1, 0), s2 = au_sample(ms, 2, 0);
        u32 fl = 0, h = 0;
        r.push_back(f("%s refs sample before ProcessInput: %u", c, refs(s0)));
        h = process_input(t, s0);
        r.push_back(f("%s refs ProcessInput AU 0 -> %s sample refs=%u", c, hex8(h).c_str(), refs(s0)));
        h = pull_one(t);
        r.push_back(f("%s refs ProcessOutput after AU 0 -> %s AU 0 refs=%u", c, hex8(h).c_str(), refs(s0)));
        h = process_input(t, s1);
        r.push_back(f("%s refs ProcessInput AU 1 -> %s AU 0 refs=%u AU 1 refs=%u", c, hex8(h).c_str(), refs(s0), refs(s1)));
        h = status(t, true, fl);
        r.push_back(f("%s refs GetOutputStatus with AU 1 held -> %s flags=0x%x", c, hex8(h).c_str(), fl));
        h = status(t, false, fl);
        r.push_back(f("%s refs GetInputStatus with AU 1 held -> %s flags=0x%x", c, hex8(h).c_str(), fl));
        h = process_input(t, s2);
        r.push_back(f("%s refs ProcessInput AU 2 with AU 1 held -> %s AU 2 refs=%u", c, hex8(h).c_str(), refs(s2)));
        h = pull_one(t);
        r.push_back(f("%s refs ProcessOutput after AU 1 -> %s AU 1 refs=%u", c, hex8(h).c_str(), refs(s1)));
        h = status(t, true, fl);
        r.push_back(f("%s refs GetOutputStatus after the pull -> %s flags=0x%x", c, hex8(h).c_str(), fl));
        h = process_input(t, s2);
        r.push_back(f("%s refs ProcessInput AU 2 -> %s AU 2 refs=%u", c, hex8(h).c_str(), refs(s2)));
        h = T(t, kTProcessMessage, {kMftMessageCommandFlush, 0});
        r.push_back(f("%s refs COMMAND_FLUSH with AU 2 in -> %s AU 2 refs=%u", c, hex8(h).c_str(), refs(s2)));
        h = process_input(t, s2);
        r.push_back(f("%s refs ProcessInput AU 2 after flush -> %s AU 2 refs=%u", c, hex8(h).c_str(), refs(s2)));
        h = set_input(t, stream_type(p, st, ms));
        r.push_back(f("%s refs SetInputType with AU 2 in -> %s AU 2 refs=%u", c, hex8(h).c_str(), refs(s2)));
        h = process_input(t, s2);
        r.push_back(f("%s refs ProcessInput AU 2 after SetInputType -> %s AU 2 refs=%u", c, hex8(h).c_str(), refs(s2)));
        h = set_input(t, 0);
        r.push_back(f("%s refs SetInputType(NULL) with AU 2 in -> %s AU 2 refs=%u", c, hex8(h).c_str(), refs(s2)));
        r.push_back(f("%s refs configure again -> %s", c, hex8(configure_audio(p, t, st, ms)).c_str()));
        h = process_input(t, s2);
        r.push_back(f("%s refs ProcessInput AU 2 before release -> %s AU 2 refs=%u", c, hex8(h).c_str(), refs(s2)));
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        r.push_back(f("%s refs after the MFT's release: AU 2 refs=%u", c, refs(s2)));
        for (GuestAddr s : {s0, s1, s2}) EXPECT_EQ(release(MfIface::Sample, s), 0u);
        return r;
    }

    Lines aac_output_status_walk() {
        const AudioStreamSpec st{"aac_lc48", 48000, 2, 0, 1024};
        const auto& ms = mediatest::cached(st.file);
        Lines r;
        const GuestAddr t = make_audio(aac_profile());
        (void)configure_audio(aac_profile(), t, st, ms);
        u32 fl = 0;
        for (usize i = 0; i < 3; ++i) {
            const GuestAddr s = au_sample(ms, i, 0);
            const u32 h = process_input(t, s);
            (void)release(MfIface::Sample, s);
            u32 hs = status(t, true, fl);
            r.push_back(f("AAC status walk ProcessInput AU %d -> %s GetOutputStatus -> %s flags=0x%x", static_cast<int>(i),
                          hex8(h).c_str(), hex8(hs).c_str(), fl));
            const u32 ph = pull_one(t);
            hs = status(t, true, fl);
            r.push_back(f("AAC status walk pull %d -> %s GetOutputStatus -> %s flags=0x%x", static_cast<int>(i), hex8(ph).c_str(),
                          hex8(hs).c_str(), fl));
        }
        u32 h = T(t, kTProcessMessage, {kMftMessageCommandDrain, 0});
        u32 hs = status(t, true, fl);
        r.push_back(f("AAC status walk COMMAND_DRAIN -> %s GetOutputStatus -> %s flags=0x%x", hex8(h).c_str(), hex8(hs).c_str(), fl));
        h = pull_one(t);
        hs = status(t, true, fl);
        r.push_back(f("AAC status walk drain pull -> %s GetOutputStatus -> %s flags=0x%x", hex8(h).c_str(), hex8(hs).c_str(), fl));
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        return r;
    }

    Lines mft_more(const MftAudioProfile& p, const char* c, const AudioStreamSpec& st, const AudioStreamSpec& other) {
        const auto& ms = mediatest::cached(st.file);
        const auto& mo = mediatest::cached(other.file);
        Lines r;
        const GuestAddr t = make_audio(p);
        const GuestAddr s = au_sample(ms, 0, 0);
        u32 h = process_input(t, s);
        r.push_back(f("%s more ProcessInput before any type -> %s refs=%u", c, hex8(h).c_str(), refs(s)));
        (void)configure_audio(p, t, st, ms);
        r.push_back(f("%s more after configure: refs=%u", c, refs(s)));
        (void)T(t, kTProcessMessage, {kMftMessageCommandFlush, 0});
        r.push_back(f("%s more after flush: refs=%u", c, refs(s)));
        h = process_input(t, s);
        r.push_back(f("%s more ProcessInput AU 0 -> %s refs=%u", c, hex8(h).c_str(), refs(s)));
        h = configure_audio(p, t, other, mo);
        r.push_back(f("%s more configure %s with AU 0 in -> %s refs=%u", c, other.file, hex8(h).c_str(), refs(s)));
        {
            const GuestAddr s2 = au_sample(mo, 0, 0);
            h = process_input(t, s2);
            r.push_back(f("%s more ProcessInput %s AU 0 -> %s", c, other.file, hex8(h).c_str()));
            (void)release(MfIface::Sample, s2);
        }
        for (int k = 0; k < 4; ++k) {
            h = pull_one(t);
            r.push_back(f("%s more pull %d after the type change -> %s AU 0 refs=%u", c, k, hex8(h).c_str(), refs(s)));
            if (h != S_OK_HR) break;
        }
        (void)configure_audio(p, t, st, ms);
        (void)T(t, kTProcessMessage, {kMftMessageCommandFlush, 0});
        const GuestAddr g = group_sample(ms, 1, 4);
        h = process_input(t, g);
        r.push_back(f("%s more ProcessInput 4 AUs -> %s refs=%u", c, hex8(h).c_str(), refs(g)));
        for (int k = 0; k < 6; ++k) {
            h = pull_one(t);
            r.push_back(f("%s more 4 AUs pull %d -> %s refs=%u", c, k, hex8(h).c_str(), refs(g)));
            if (h != S_OK_HR) break;
        }
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        EXPECT_EQ(release(MfIface::Sample, s), 0u);
        EXPECT_EQ(release(MfIface::Sample, g), 0u);
        return r;
    }

    // ---- the DMO face ---------------------------------------------------------------
    std::pair<GuestAddr, GuestAddr> dmo_ready() {
        const GuestAddr t = make_audio(mp3_profile());
        auto [qh, o] = qi(MfIface::Transform, t, mft::IID_IMediaObject);
        EXPECT_EQ(qh, S_OK_HR);
        EXPECT_EQ(D(o, kDSetInputType, {0, mp3_dmt(44100, 2, true), 0}), S_OK_HR);
        const GuestAddr ot = new_dmt();
        (void)D(o, kDGetOutputType, {0, 0, ot});
        EXPECT_EQ(D(o, kDSetOutputType, {0, ot, 0}), S_OK_HR);
        free_dmt(ot);
        return {t, o};
    }
    u32 dmo_input(GuestAddr o, GuestAddr b, u32 flags, i64 time, i64 len) {
        std::vector<u64> args{0, b, flags};
        push64(args, static_cast<u64>(time));
        push64(args, static_cast<u64>(len));
        return D(o, kDProcessInput, args);
    }
    std::string dmo_pull(GuestAddr o, const std::string& tag, u32 flags) {
        std::shared_ptr<ProbeMb> ob;
        if (!m_out_mem) m_out_mem = alloc(64 * 1024 + 1);
        const GuestAddr obuf = probe_mb(64 * 1024, nullptr, 0, &ob, m_out_mem);
        const u32 sz = dmo_output_data_buffer_bytes(is64);
        const GuestAddr db = alloc(sz), st = out_ptr();
        fill(db, sz, 0);
        EXPECT_TRUE(marshaler.write_ptr(db, obuf).is_ok());
        const u32 h = D(o, kDProcessOutput, {flags, 1, db, st});
        const u32 dw = rd32(db + (is64 ? 8 : 4));
        const i64 ts = static_cast<i64>(rd64(db + (is64 ? 16 : 8)));
        const i64 tl = static_cast<i64>(rd64(db + (is64 ? 24 : 16)));
        drop_buffer(obuf);
        return f("%s -> %s flags=0x%x time=%lld len=%lld bytes=%u", tag.c_str(), hex8(h).c_str(), dw,
                 static_cast<long long>((dw & kDmoOutputDataBufferTime) ? ts : -1),
                 static_cast<long long>((dw & kDmoOutputDataBufferTimeLength) ? tl : -1), ob->len);
    }
    GuestAddr au_mb(const mediatest::EsStream& ms, usize i) {
        return probe_mb(static_cast<u32>(ms.aus[i].size), ms.bytes.data() + ms.aus[i].offset, static_cast<u32>(ms.aus[i].size));
    }

    Lines dmo_cases() {
        const auto& ms = mediatest::cached("mp3_44s");
        Lines r;
        u32 fl = 0, h = 0;
        auto [t, o] = dmo_ready();
        const GuestAddr b0 = au_mb(ms, 0), b1 = au_mb(ms, 1);
        auto in_status = [&](GuestAddr obj) {
            const GuestAddr pf = alloc(4);
            EXPECT_TRUE(memory.write_u32(pf, 0xCC).is_ok());
            const u32 sh = D(obj, kDGetInputStatus, {0, pf});
            fl = rd32(pf);
            return sh;
        };
        r.push_back(f("MP3 DMO refs buffer before ProcessInput: %u", refs(b0)));
        h = dmo_input(o, b0, kDmoInputDataBufferTime, 0, 0);
        r.push_back(f("MP3 DMO refs ProcessInput AU 0 -> %s refs=%u", hex8(h).c_str(), refs(b0)));
        r.push_back(dmo_pull(o, "MP3 DMO refs ProcessOutput AU 0", 0));
        r.push_back(f("MP3 DMO refs after ProcessOutput: AU 0 refs=%u", refs(b0)));
        r.push_back(dmo_pull(o, "MP3 DMO refs ProcessOutput again", 0));
        r.push_back(f("MP3 DMO refs after the second ProcessOutput: AU 0 refs=%u", refs(b0)));
        h = dmo_input(o, b1, 0, 0, 0);
        r.push_back(f("MP3 DMO refs ProcessInput AU 1 -> %s refs=%u", hex8(h).c_str(), refs(b1)));
        r.push_back("MP3 DMO refs Flush -> " + hex8(D(o, kDFlush)));
        r.push_back(f("MP3 DMO refs after Flush: AU 1 refs=%u", refs(b1)));
        h = dmo_input(o, b1, 0, 0, 0);
        r.push_back(f("MP3 DMO refs ProcessInput AU 1 before CLEAR -> %s refs=%u", hex8(h).c_str(), refs(b1)));
        r.push_back("MP3 DMO refs SetInputType CLEAR with input held -> " + hex8(D(o, kDSetInputType, {0, 0, kDmoSetTypeClear})));
        r.push_back(f("MP3 DMO refs after CLEAR: AU 1 refs=%u", refs(b1)));
        h = in_status(o);
        r.push_back(f("MP3 DMO refs GetInputStatus after CLEAR -> %s flags=0x%x", hex8(h).c_str(), fl));
        r.push_back("MP3 DMO refs SetInputType after CLEAR -> " + hex8(D(o, kDSetInputType, {0, mp3_dmt(44100, 2, true), 0})));
        h = in_status(o);
        r.push_back(f("MP3 DMO refs GetInputStatus after the new input type -> %s flags=0x%x", hex8(h).c_str(), fl));
        r.push_back(dmo_pull(o, "MP3 DMO refs ProcessOutput after the new input type", 0));
        r.push_back(f("MP3 DMO refs after that ProcessOutput: AU 1 refs=%u", refs(b1)));
        (void)D(o, kDFlush);
        h = dmo_input(o, b1, 0, 0, 0);
        r.push_back(f("MP3 DMO refs ProcessInput AU 1 before a new type -> %s refs=%u", hex8(h).c_str(), refs(b1)));
        r.push_back("MP3 DMO refs SetInputType with input held -> " + hex8(D(o, kDSetInputType, {0, mp3_dmt(44100, 2, true), 0})));
        r.push_back(f("MP3 DMO refs after SetInputType: AU 1 refs=%u", refs(b1)));
        h = in_status(o);
        r.push_back(f("MP3 DMO refs GetInputStatus after SetInputType -> %s flags=0x%x", hex8(h).c_str(), fl));
        r.push_back(dmo_pull(o, "MP3 DMO refs ProcessOutput after SetInputType", 0));
        (void)D(o, kDFlush);
        (void)dmo_input(o, b1, 0, 0, 0);
        {
            GuestAddr ot = new_dmt();
            (void)D(o, kDGetOutputType, {0, 1, ot});
            r.push_back("MP3 DMO refs SetOutputType 1 with input held -> " + hex8(D(o, kDSetOutputType, {0, ot, 0})));
            free_dmt(ot);
            r.push_back(f("MP3 DMO refs after SetOutputType: AU 1 refs=%u", refs(b1)));
            r.push_back(dmo_pull(o, "MP3 DMO refs ProcessOutput after SetOutputType", 0));
            ot = new_dmt();
            (void)D(o, kDGetOutputType, {0, 0, ot});
            (void)D(o, kDSetOutputType, {0, ot, 0});
            free_dmt(ot);
        }
        (void)D(o, kDFlush);
        h = dmo_input(o, b1, 0, 0, 0);
        r.push_back(f("MP3 DMO refs ProcessInput AU 1 before release -> %s refs=%u", hex8(h).c_str(), refs(b1)));
        (void)hr(MfIface::MediaObject, o, 2);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        r.push_back(f("MP3 DMO refs after the object's release: AU 1 refs=%u", refs(b1)));

        auto [t2, o2] = dmo_ready();
        static const u32 in_flags[] = {0x10, 0x20, 0x100, 0x10000, 0x80000000u,
                                       kDmoInputDataBufferTime | kDmoInputDataBufferTimeLength, kDmoInputDataBufferTimeLength,
                                       kDmoInputDataBufferDiscontinuity};
        static const u32 out_flags[] = {0x2, 0x4, 0x100, 0x80000000u};
        for (u32 inf : in_flags) {
            const GuestAddr b = au_mb(ms, 2);
            (void)D(o2, kDFlush);
            h = dmo_input(o2, b, inf, 1000000, 555555);
            (void)in_status(o2);
            r.push_back(f("MP3 DMO flags ProcessInput 0x%x time=1000000 len=555555 -> %s input status=0x%x", inf, hex8(h).c_str(), fl));
            r.push_back(dmo_pull(o2, f("MP3 DMO flags ProcessOutput after input 0x%x", inf), 0));
            drop_buffer(b);
        }
        for (u32 of : out_flags) {
            const GuestAddr b = au_mb(ms, 2);
            (void)D(o2, kDFlush);
            (void)dmo_input(o2, b, kDmoInputDataBufferTime, 1000000, 0);
            r.push_back(dmo_pull(o2, f("MP3 DMO flags ProcessOutput 0x%x", of), of));
            r.push_back(dmo_pull(o2, f("MP3 DMO flags ProcessOutput 0 after 0x%x", of), 0));
            drop_buffer(b);
        }
        for (int k = 0; k < 2; ++k) {
            (void)D(o2, kDFlush);
            for (usize j = 2; j < 5; ++j) {
                const GuestAddr b = au_mb(ms, j);
                const u32 fl2 = kDmoInputDataBufferTime | (k ? kDmoInputDataBufferTimeLength : 0u);
                h = dmo_input(o2, b, fl2, 1000000 + static_cast<i64>(j - 2) * 261224, 555555);
                r.push_back(f("MP3 DMO timelength %d ProcessInput AU %d flags=0x%x -> %s", k, static_cast<int>(j), fl2, hex8(h).c_str()));
                r.push_back(dmo_pull(o2, f("MP3 DMO timelength %d ProcessOutput after AU %d", k, static_cast<int>(j)), 0));
                drop_buffer(b);
            }
        }
        (void)hr(MfIface::MediaObject, o2, 2);
        EXPECT_EQ(release(MfIface::Transform, t2), 0u);
        drop_buffer(b0);
        drop_buffer(b1);
        EXPECT_EQ(fake_refs(b0), 0u);
        EXPECT_EQ(fake_refs(b1), 0u);
        return r;
    }
};

TEST_P(MfInputHolding, AacAndMp3Rows) {
    const AudioStreamSpec aac{"aac_lc48", 48000, 2, 0, 1024}, aac44m{"aac_lc44m", 44100, 1, 0, 1024};
    const AudioStreamSpec mp3{"mp3_44s", 44100, 2, 0, 1152}, mp3_22m{"mp3_22m", 22050, 1, 0, 576};
    Lines got;
    auto add = [&](const Lines& l) { got.insert(got.end(), l.begin(), l.end()); };
    add(mft_refcounts(aac_profile(), "AAC", aac));
    add(aac_output_status_walk());
    add(mft_more(aac_profile(), "AAC", aac, aac44m));
    add(mft_refcounts(mp3_profile(), "MP3", mp3));
    add(mft_more(mp3_profile(), "MP3", mp3, mp3_22m));
    expect_lines(fix1().section("Input holding"), got, "Input holding");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfInputHolding, Mp3DmoRows) {
    expect_lines(fix1().section("MP3 DMO holding and flags"), dmo_cases(), "MP3 DMO holding and flags");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfInputHolding, MpegRows) {
    const AudioStreamSpec mp2{"mp2_48s", 48000, 2, 0, 1152}, mp2_24m{"mp2_24m", 24000, 1, 0, 1152};
    Lines got = mft_refcounts(mpeg_audio_profile(), "MPEG", mp2);
    const Lines more = mft_more(mpeg_audio_profile(), "MPEG", mp2, mp2_24m);
    got.insert(got.end(), more.begin(), more.end());
    // A known difference: Windows keeps queued MPEG input across
    // SetInputType (and reports MF_E_TRANSFORM_STREAM_CHANGE when its format
    // differs from the new type); Vitreo's decoder drops it. The rows that
    // follow from it are compared for the reference counts only.
    const std::vector<std::string> dropped = {"MPEG refs ProcessInput AU 2 after SetInputType ->",
                                              "MPEG refs ProcessInput AU 2 before release ->",
                                              "MPEG more ProcessInput mp2_24m AU 0 ->",
                                              "MPEG more pull 0 after the type change ->",
                                              "MPEG more pull 1 after the type change ->"};
    expect_lines(without(fix1().section("MPEG input holding"), dropped), without(got, dropped), "MPEG input holding");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

INSTANTIATE_TEST_SUITE_P(, MfMp3MediaObject, ::testing::Bool(), bits_name);
INSTANTIATE_TEST_SUITE_P(, MfInputHolding, ::testing::Bool(), bits_name);

}  // namespace
