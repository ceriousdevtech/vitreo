// The sample copier MFT and the standard quality manager, replaying
// mf_m6_session_probe{64,32}.expected sections == Sample copier and ==
// Quality. Each test runs the probe's own sequence
// (tools/oracle_probe/mf_m6_quality_sections.c) against Vitreo's objects,
// prints its rows in the probe's format, and compares the transcript with the
// recorded section line by line (an attribute dump is compared as a set:
// Windows' attribute stores enumerate in their own order).
#include "mf_session_harness.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_quality_manager.hpp"
#include "winapi/media/mf/mf_sample_copier.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

namespace ms = vitreo::winapi::mfsession;
using mfguid::MF_MT_MAJOR_TYPE;
using mfguid::MF_MT_SUBTYPE;
using mfguid::MF_MT_FRAME_SIZE;

// IMFTransform slots (mftransform.h).
enum : u32 {
    GetStreamLimits = 3, GetStreamCount, GetStreamIDs, GetInputStreamInfo, GetOutputStreamInfo, GetAttributes,
    GetInputStreamAttributes, GetOutputStreamAttributes, DeleteInputStream, AddInputStreams, GetInputAvailableType,
    GetOutputAvailableType, SetInputType, SetOutputType, GetInputCurrentType, GetOutputCurrentType, GetInputStatus,
    GetOutputStatus, SetOutputBounds, ProcessEvent, ProcessMessage, ProcessInput, ProcessOutput,
};
// MFT_MESSAGE_TYPE (mftransform.h).
enum : u32 {
    kFlush = 0, kDrain = 1, kSetD3D = 2, kDropSamples = 3, kTick = 4, kBeginStreaming = 0x10000000,
    kEndStreaming = 0x10000001, kEndOfStream = 0x10000002, kStartOfStream = 0x10000003, kMarker = 0x20000000,
};
// IMFQualityManager / IMFClockStateSink / IMFPresentationClock slots (mfidl.h).
enum : u32 { QmTopology = 3, QmClock, QmInput, QmOutput, QmEvent, QmShutdown };
enum : u32 { CsStart = 3, CsStop, CsPause, CsRestart, CsSetRate };
enum : u32 { PcSetTimeSource = 8, PcStart = 13, PcStop, PcPause };

constexpr u32 kSentinel = 0xCCCCCCCCu;
constexpr MfGuid kCopierAttr = mf_guid(0x6f7c1a10, 0x1b2c, 0x4d3e, 0x9a, 0x8b, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60);

struct Flag {
    u32 v;
    const char* n;
};
const Flag kBufFlags[] = {{0x1000000, "MFT_OUTPUT_DATA_BUFFER_INCOMPLETE"},
                          {0x100, "MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE"},
                          {0x200, "MFT_OUTPUT_DATA_BUFFER_STREAM_END"},
                          {0x300, "MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE"}};
const Flag kInStatus[] = {{1, "MFT_INPUT_STATUS_ACCEPT_DATA"}};
const Flag kOutStatus[] = {{1, "MFT_OUTPUT_STATUS_SAMPLE_READY"}};

/// mf_probe_common.h flag_text.
template <usize N>
std::string flag_text(u32 flags, const Flag (&t)[N]) {
    if (!flags) return "0";
    std::string s;
    u32 rest = flags;
    for (const auto& f : t) {
        if (f.v && (rest & f.v) == f.v) {
            s += (s.empty() ? "" : "|") + std::string(f.n);
            rest &= ~f.v;
        }
    }
    if (rest) {
        char b[16];
        std::snprintf(b, sizeof b, "0x%x", rest);
        s += (s.empty() ? "" : "|") + std::string(b);
    }
    return s;
}

std::string fmt(const char* f, ...) {
    char b[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

/// Names the probe prints (SDK header names; mf_probe_common.h guid_name).
const std::map<std::string, MfGuid>& named_guids() {
    static const std::map<std::string, MfGuid> m = {
        {"IID_IMFTransform", ms::IID_IMFTransform},
        {"IID_IMFAttributes", ms::IID_IMFAttributes},
        {"IID_IMFGetService", ms::IID_IMFGetService},
        {"IID_IMFShutdown", ms::IID_IMFShutdown},
        {"IID_IMFMediaEventGenerator", ms::IID_IMFMediaEventGenerator},
        {"IID_IMFRealTimeClient", ms::IID_IMFRealTimeClient},
        {"IID_IMFQualityAdvise", ms::IID_IMFQualityAdvise},
        {"IID_IMFQualityAdvise2", ms::IID_IMFQualityAdvise2},
        {"IID_IMFClockStateSink", ms::IID_IMFClockStateSink},
        {"IID_IMFTimer", ms::IID_IMFTimer},
        {"IID_IMFAsyncCallback", ms::IID_IMFAsyncCallback},
        {"IID_IMediaObject", MfObjectTable::iid(MfIface::MediaObject)},
        {"MF_MT_MAJOR_TYPE", MF_MT_MAJOR_TYPE},
        {"MF_MT_SUBTYPE", MF_MT_SUBTYPE},
        {"MF_MT_FRAME_SIZE", MF_MT_FRAME_SIZE},
        {"MF_MT_AUDIO_AVG_BYTES_PER_SECOND", mfguid::MF_MT_AUDIO_AVG_BYTES_PER_SECOND},
        {"MF_MT_AUDIO_BLOCK_ALIGNMENT", mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT},
        {"MF_MT_AUDIO_NUM_CHANNELS", mfguid::MF_MT_AUDIO_NUM_CHANNELS},
        {"MF_MT_AUDIO_SAMPLES_PER_SECOND", mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND},
        {"MF_MT_AUDIO_BITS_PER_SAMPLE", mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE},
        {"MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE", mft::MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE},
        {"MFMediaType_Video", mfguid::MFMediaType_Video},
        {"MFMediaType_Audio", mfguid::MFMediaType_Audio},
        {"MFVideoFormat_NV12", mft::MFVideoFormat_NV12},
        {"MFAudioFormat_PCM", mft::MFAudioFormat_PCM},
    };
    return m;
}
std::string guid_text(const MfGuid& g) {
    for (const auto& [n, v] : named_guids())
        if (v == g) return n;
    return fmt("{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", g.data1, g.data2, g.data3, g.data4[0], g.data4[1],
               g.data4[2], g.data4[3], g.data4[4], g.data4[5], g.data4[6], g.data4[7]);
}
/// The IID a recorded "QI <name>" row names: an SDK name, or the GUID text the
/// probe prints for an interface its name table lacks (IMarshal, IMFQualityManager...).
MfGuid guid_from_text(const std::string& t) {
    if (auto it = named_guids().find(t); it != named_guids().end()) return it->second;
    MfGuid g{};
    unsigned d[11] = {};
    EXPECT_EQ(std::sscanf(t.c_str(), "{%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x}", &d[0], &d[1], &d[2], &d[3], &d[4],
                          &d[5], &d[6], &d[7], &d[8], &d[9], &d[10]),
              11)
        << t;
    g.data1 = d[0];
    g.data2 = static_cast<u16>(d[1]);
    g.data3 = static_cast<u16>(d[2]);
    for (int i = 0; i < 8; ++i) g.data4[static_cast<usize>(i)] = static_cast<u8>(d[3 + i]);
    return g;
}

class MfM6CopierQualityTest : public MfSessionFixture {
protected:
    void SetUp() override {
        MfSessionFixture::SetUp();
        rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
    }

    // ---- transcript (mf_probe_common.h row formats) ----------------------------------------
    void put(const std::string& s) { lines.push_back(s); }
    void row(const std::string& n, u32 h) { put(fmt("%s -> %08x", n.c_str(), h)); }
    void rowv(const std::string& n, u32 h, u64 v) {
        if (v == kSentinel || v == 0xCCCCCCCCCCCCCCCCull) put(fmt("%s -> %08x unchanged", n.c_str(), h));
        else put(fmt("%s -> %08x %llu", n.c_str(), h, static_cast<unsigned long long>(v)));
    }
    void rowi(const std::string& n, u32 h, i64 v) {
        if (static_cast<u64>(v) == 0xCCCCCCCCCCCCCCCCull) put(fmt("%s -> %08x unchanged", n.c_str(), h));
        else put(fmt("%s -> %08x %lld", n.c_str(), h, static_cast<long long>(v)));
    }
    void rowt(const std::string& n, u32 h, const std::string& t) { put(fmt("%s -> %08x %s", n.c_str(), h, t.c_str())); }
    void rows(const std::string& n, const std::string& t) { put(n + ": " + t); }

    /// dump_attrs over a Vitreo attribute object.
    void dump_attrs(const std::string& prefix, GuestAddr cell) {
        auto a = mgr.table().find_as<MfAttributeObject>(cell);
        ASSERT_TRUE(a) << prefix;
        const auto items = a->attrs.items();
        rowv(prefix + " count", S_OK_HR, items.size());
        dumps.insert(prefix + " ");
        for (const auto& it : items) {
            std::string v;
            if (it.vt == kVtUi4) v = fmt("u32=%u", it.u32v);
            else if (it.vt == kVtUi8) v = fmt("u64=%u,%u", static_cast<u32>(it.u64v >> 32), static_cast<u32>(it.u64v));
            else if (it.vt == kVtClsid) v = "guid=" + guid_text(it.guid);
            else v = fmt("vt=%u", it.vt);
            rowt(prefix + " " + guid_text(it.key), S_OK_HR, v);
        }
    }

    /// Compares the transcript with the recorded section. @p deviations maps
    /// a recorded line to the line Vitreo prints in its place (each named in
    /// the object's header).
    void compare(const std::string& section, const std::map<std::string, std::string>& deviations = {}) {
        std::vector<std::string> want = rec.section(section);
        ASSERT_FALSE(want.empty()) << section;
        for (auto& w : want) {
            if (w.rfind("bits: ", 0) == 0) w = w.substr(6);
            if (auto it = deviations.find(w); it != deviations.end()) w = it->second;
        }
        auto dump_of = [&](const std::string& l) -> std::string {
            for (const auto& p : dumps)
                if (l.rfind(p, 0) == 0 && l.rfind(p + "count -> ", 0) != 0) return p;
            return {};
        };
        usize i = 0, j = 0, mismatches = 0;
        while (i < want.size() && j < lines.size()) {
            const std::string p = dump_of(want[i]);
            if (!p.empty()) {
                std::multiset<std::string> a, b;
                while (i < want.size() && dump_of(want[i]) == p) a.insert(want[i++]);
                while (j < lines.size() && dump_of(lines[j]) == p) b.insert(lines[j++]);
                EXPECT_EQ(a, b) << "attribute dump " << p;
                continue;
            }
            if (lines[j] != want[i] && ++mismatches <= 8) ADD_FAILURE() << "row " << i << "\n  vitreo:   " << lines[j] << "\n  recorded: " << want[i];
            ++i;
            ++j;
        }
        EXPECT_EQ(mismatches, 0u);
        EXPECT_EQ(lines.size() - j, want.size() - i) << "transcript and recording differ in length";
    }

    // ---- objects ------------------------------------------------------------------------------
    u32 T(GuestAddr t, u32 slot, std::vector<u64> args = {}) { return hr(MfIface::Transform, t, slot, std::move(args)); }
    void rel(GuestAddr cell) {
        if (cell) (void)mgr.table().release(marshaler, cell);
    }
    GuestAddr new_type() {
        auto t = std::make_shared<MfMediaTypeObject>(mgr.runtime());
        return mgr.table().create(marshaler, t, MfIface::MediaType);
    }
    std::shared_ptr<MfMediaTypeObject> type_of(GuestAddr c) { return mgr.table().find_as<MfMediaTypeObject>(c); }
    GuestAddr video_type(const MfGuid* sub, u32 w, u32 h) {
        const GuestAddr c = new_type();
        auto t = type_of(c);
        t->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        if (sub) t->attrs.set_guid(marshaler, MF_MT_SUBTYPE, *sub);
        if (w) t->attrs.set_u64(marshaler, MF_MT_FRAME_SIZE, (static_cast<u64>(w) << 32) | h);
        return c;
    }
    GuestAddr audio_type() {
        const GuestAddr c = new_type();
        auto t = type_of(c);
        t->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
        t->attrs.set_guid(marshaler, MF_MT_SUBTYPE, mft::MFAudioFormat_PCM);
        t->attrs.set_u32(marshaler, mfguid::MF_MT_AUDIO_NUM_CHANNELS, 2);
        t->attrs.set_u32(marshaler, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        t->attrs.set_u32(marshaler, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        t->attrs.set_u32(marshaler, mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        t->attrs.set_u32(marshaler, mfguid::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 192000);
        return c;
    }
    GuestAddr buffer(u32 max, u32 len, u8 fillv) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.buffers().create_memory(marshaler, max, out), S_OK_HR);
        const GuestAddr c = static_cast<GuestAddr>(rd_ptr(out));
        auto b = mgr.buffers().find(c);
        GuestAddr data = 0;
        EXPECT_EQ(b->lock(marshaler, data), S_OK_HR);
        std::vector<u8> bytes(max);
        for (u32 i = 0; i < max; ++i) bytes[i] = static_cast<u8>(fillv + i);
        if (max) EXPECT_TRUE(memory.write_bytes(data, bytes.data(), max).is_ok());
        (void)b->unlock(marshaler);
        EXPECT_EQ(b->set_current_length(len), S_OK_HR);
        return c;
    }
    std::shared_ptr<MfBufferObject> buf(GuestAddr c) { return mgr.buffers().find(c); }
    GuestAddr new_sample() {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.samples().create(marshaler, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    std::shared_ptr<MfSampleObject> smp(GuestAddr c) { return mgr.table().find_as<MfSampleObject>(c); }
    void add_buffer(GuestAddr s, GuestAddr b) { smp(s)->add_buffer(marshaler, b); }
    /// copier_input_sample.
    GuestAddr input_sample(bool with_time) {
        const GuestAddr s = new_sample();
        GuestAddr b = buffer(100, 100, 1);
        add_buffer(s, b);
        rel(b);
        b = buffer(64, 50, 101);
        add_buffer(s, b);
        rel(b);
        if (with_time) {
            smp(s)->set_sample_time(1000);
            smp(s)->set_sample_duration(333);
        }
        smp(s)->attrs.set_u32(marshaler, mft::MFSampleExtension_CleanPoint, 1);
        smp(s)->attrs.set_u32(marshaler, kCopierAttr, 7);
        return s;
    }
    struct OutBuf {
        GuestAddr at{0};
    };
    /// An MFT_OUTPUT_DATA_BUFFER (zeroed) holding @p sample.
    GuestAddr out_buffer(GuestAddr sample, u32 stream = 0) {
        const GuestAddr at = alloc(32, 8);
        fill(at, 32, 0);
        (void)marshaler.write_u32(at, stream);
        (void)marshaler.write_ptr(at + (is64 ? 8 : 4), sample);
        return at;
    }
    u32 ob_status(GuestAddr ob) { return rd32(ob + (is64 ? 16 : 8)); }
    GuestAddr ob_events(GuestAddr ob) { return static_cast<GuestAddr>(rd_ptr(ob + (is64 ? 24 : 12))); }
    GuestAddr dword_out() {
        const GuestAddr p = alloc(8);
        (void)marshaler.write_u32(p, kSentinel);
        return p;
    }

    // ---- the probe's helpers --------------------------------------------------------------------
    void stream_info(const std::string& p, GuestAddr t) {
        GuestAddr ii = alloc(24, 8), oi = alloc(12, 8);
        fill(ii, 24, 0xCC);
        fill(oi, 12, 0xCC);
        u32 h = T(t, GetInputStreamInfo, {0, ii});
        if (h == S_OK_HR)
            put(fmt("%s input info -> %08x flags=%s size=%u lookahead=%u align=%u latency=%lld", p.c_str(), h,
                    rd32(ii + 8) ? fmt("0x%x", rd32(ii + 8)).c_str() : "0", rd32(ii + 12), rd32(ii + 16), rd32(ii + 20),
                    static_cast<long long>(rd64(ii))));
        else row(p + " input info", h);
        h = T(t, GetOutputStreamInfo, {0, oi});
        if (h == S_OK_HR)
            put(fmt("%s output info -> %08x flags=%s size=%u align=%u", p.c_str(), h,
                    rd32(oi) ? fmt("0x%x", rd32(oi)).c_str() : "0", rd32(oi + 4), rd32(oi + 8)));
        else row(p + " output info", h);
        row(p + " input info(1)", T(t, GetInputStreamInfo, {1, ii}));
        row(p + " output info(1)", T(t, GetOutputStreamInfo, {1, oi}));
    }
    void status(const std::string& p, GuestAddr t) {
        GuestAddr s = dword_out();
        u32 h = T(t, GetInputStatus, {0, s});
        rowt(p + " GetInputStatus", h, h == S_OK_HR ? flag_text(rd32(s), kInStatus) : "-");
        s = dword_out();
        h = T(t, GetOutputStatus, {s});
        rowt(p + " GetOutputStatus", h, h == S_OK_HR ? flag_text(rd32(s), kOutStatus) : "-");
    }
    void current(const std::string& p, GuestAddr t) {
        GuestAddr o = out_ptr();
        row(p + " GetInputCurrentType", T(t, GetInputCurrentType, {0, o}));
        if (!untouched_ptr(o)) rel(static_cast<GuestAddr>(rd_ptr(o)));
        o = out_ptr();
        row(p + " GetOutputCurrentType", T(t, GetOutputCurrentType, {0, o}));
        if (!untouched_ptr(o)) rel(static_cast<GuestAddr>(rd_ptr(o)));
    }
    void available(const std::string& p, GuestAddr t) {
        GuestAddr o = out_ptr();
        u32 h = T(t, GetInputAvailableType, {0, 0, o});
        if (h == S_OK_HR) dump_attrs(p + " input avail[0]", static_cast<GuestAddr>(rd_ptr(o)));
        else row(p + " input avail[0]", h);
        if (h == S_OK_HR) rel(static_cast<GuestAddr>(rd_ptr(o)));
        o = out_ptr();
        h = T(t, GetOutputAvailableType, {0, 0, o});
        if (h == S_OK_HR) dump_attrs(p + " output avail[0]", static_cast<GuestAddr>(rd_ptr(o)));
        else row(p + " output avail[0]", h);
        if (h == S_OK_HR) rel(static_cast<GuestAddr>(rd_ptr(o)));
        row(p + " output avail[1]", T(t, GetOutputAvailableType, {0, 1, out_ptr()}));
        row(p + " input avail(stream 1)", T(t, GetInputAvailableType, {1, 0, out_ptr()}));
    }
    void output_rows(const std::string& p, GuestAddr out, GuestAddr given) {
        auto s = smp(out);
        const auto bufs = s->buffers();
        u32 total = 0;
        rowv(p + " buffer count", S_OK_HR, bufs.size());
        rowv(p + " total length", s->total_length(marshaler, total), total);
        auto t = s->sample_time();
        rowi(p + " time", t ? S_OK_HR : 0xC00D36C8u, t ? *t : static_cast<i64>(0xCCCCCCCCCCCCCCCCull));
        auto d = s->sample_duration();
        rowi(p + " duration", d ? S_OK_HR : 0xC00D36C9u, d ? *d : static_cast<i64>(0xCCCCCCCCCCCCCCCCull));
        rowv(p + " flags", S_OK_HR, s->sample_flags());
        auto get = [&](const MfGuid& k, const std::string& n) {
            auto v = s->attrs.get_u32(k);
            rowv(p + n, v ? S_OK_HR : 0xC00D36E6u, v ? *v : kSentinel);
        };
        get(mft::MFSampleExtension_CleanPoint, " CleanPoint");
        get(kCopierAttr, " probe attribute");
        rowv(p + " attribute count", S_OK_HR, s->attrs.count());
        if (!bufs.empty()) {
            rows(p + " buffer[0]", bufs[0] == given ? "same" : "other");
            auto b = buf(bufs[0]);
            GuestAddr data = 0;
            EXPECT_EQ(b->lock(marshaler, data), S_OK_HR);
            const u32 len = b->current_length();
            const auto bytes = read_bytes(data, len);
            (void)b->unlock(marshaler);
            u32 i = 0;
            bool match = true;
            for (; i < len && i < 150; ++i) {
                const u8 want = static_cast<u8>(i < 100 ? 1 + i : 101 + (i - 100));
                if (bytes[i] != want) {
                    match = false;
                    break;
                }
            }
            put(fmt("%s buffer[0] max=%u len=%u bytes=%s", p.c_str(), b->max_length(), len,
                    match ? "input" : fmt("differ at %u", i).c_str()));
        }
    }
    void process_output(const std::string& p, GuestAddr t, u32 max, u32 len) {
        const GuestAddr out = new_sample();
        GuestAddr b = 0;
        if (max) {
            b = buffer(max, len, 200);
            add_buffer(out, b);
        }
        smp(out)->attrs.set_u32(marshaler, mft::MFSampleExtension_Discontinuity, 1);
        smp(out)->set_sample_time(55);
        const GuestAddr ob = out_buffer(out);
        const GuestAddr st = dword_out();
        const u32 h = T(t, ProcessOutput, {0, 1, ob, st});
        const u32 sv = rd32(st);
        put(fmt("%s ProcessOutput -> %08x status=%s dwStatus=%s events=%s sample=%s", p.c_str(), h,
                sv == kSentinel ? "unchanged" : fmt("%u", sv).c_str(), flag_text(ob_status(ob), kBufFlags).c_str(),
                ob_events(ob) ? "set" : "null",
                static_cast<GuestAddr>(rd_ptr(ob + (is64 ? 8 : 4))) == out ? "same" : "other"));
        if (h == S_OK_HR) {
            output_rows(p, out, b);
            auto v = smp(out)->attrs.get_u32(mft::MFSampleExtension_Discontinuity);
            rowv(p + " stale Discontinuity", v ? S_OK_HR : 0xC00D36E6u, v ? *v : kSentinel);
        }
        rel(b);
        rel(out);
    }
    GuestAddr new_copier() {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mf_create_sample_copier(mgr, marshaler, o), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    u32 two_buffer_output(GuestAddr t, u32 max1, u32 max2, u32 len2, std::string& text) {
        const GuestAddr o = new_sample();
        const GuestAddr b1 = buffer(max1, 0, 0), b2 = buffer(max2, 0, 0);
        add_buffer(o, b1);
        add_buffer(o, b2);
        if (len2) EXPECT_EQ(buf(b2)->set_current_length(len2), S_OK_HR);
        const u32 h = T(t, ProcessOutput, {0, 1, out_buffer(o), dword_out()});
        u32 total = 0;
        (void)smp(o)->total_length(marshaler, total);
        text = fmt("-> %08x buffers=%u total=%u len0=%u len1=%u", h, static_cast<u32>(smp(o)->buffers().size()), total,
                   buf(b1)->current_length(), buf(b2)->current_length());
        rel(b1);
        rel(b2);
        rel(o);
        return h;
    }

    // ---- sections -------------------------------------------------------------------------------
    void type_row(const std::string& name, GuestAddr in, GuestAddr out) {
        const GuestAddr s = input_sample(true);
        const GuestAddr t = new_copier();
        GuestAddr ii = alloc(24, 8), oi = alloc(12, 8);
        fill(ii, 24, 0);
        fill(oi, 12, 0);
        const u32 hs = T(t, SetInputType, {0, in, 0});
        GuestAddr o = out_ptr();
        u32 hc = T(t, GetInputCurrentType, {0, o});
        if (hc == S_OK_HR) rel(static_cast<GuestAddr>(rd_ptr(o)));
        const u32 hi = T(t, GetInputStreamInfo, {0, ii});
        u32 ho = T(t, GetOutputStreamInfo, {0, oi});
        o = out_ptr();
        const u32 hav = T(t, GetOutputAvailableType, {0, 0, o});
        std::string n = "-";
        if (hav == S_OK_HR) {
            const GuestAddr c = static_cast<GuestAddr>(rd_ptr(o));
            n = std::to_string(type_of(c)->attrs.count());
            rel(c);
        }
        u32 hp = T(t, ProcessInput, {0, s, 0});
        const u32 hos = T(t, GetOutputStatus, {dword_out()});
        put(fmt("copier type %s: SetInputType -> %08x current -> %08x in size -> %08x %u out size -> %08x %u avail -> "
                "%08x count=%s ProcessInput(input only) -> %08x GetOutputStatus -> %08x",
                name.c_str(), hs, hc, hi, rd32(ii + 12), ho, rd32(oi + 4), hav, n.c_str(), hp, hos));
        const u32 hso = T(t, SetOutputType, {0, out ? out : in, 0});
        fill(oi, 12, 0);
        ho = T(t, GetOutputStreamInfo, {0, oi});
        o = out_ptr();
        hc = T(t, GetOutputCurrentType, {0, o});
        if (hc == S_OK_HR) rel(static_cast<GuestAddr>(rd_ptr(o)));
        hp = T(t, ProcessInput, {0, s, 0});
        put(fmt("copier type %s: SetOutputType -> %08x out current -> %08x out size -> %08x %u ProcessInput -> %08x",
                name.c_str(), hso, hc, ho, rd32(oi + 4), hp));
        rel(s);
        rel(t);
    }

    Recording rec;
    std::vector<std::string> lines;
    std::set<std::string> dumps;
};

TEST_P(MfM6CopierQualityTest, CopierRowsReplay) {
    const auto nv12_g = mft::MFVideoFormat_NV12;
    row("MFCreateSampleCopierMFT(NULL)", mf_create_sample_copier(mgr, marshaler, 0));
    GuestAddr o = out_ptr();
    row("MFCreateSampleCopierMFT", mf_create_sample_copier(mgr, marshaler, o));
    const GuestAddr t = static_cast<GuestAddr>(rd_ptr(o));
    for (const auto& r : rec.rows_with_prefix("copier QI ")) {
        const std::string n = r.name.substr(std::string("copier QI ").size());
        auto [h, p] = qi(MfIface::Transform, t, guid_from_text(n));
        row(r.name, h);
        if (h == S_OK_HR) rel(p);
    }
    {
        (void)T(t, 1);
        rowv("copier refcount", S_OK_HR, T(t, 2));
    }
    {
        GuestAddr a = dword_out(), b = dword_out(), c = dword_out(), d = dword_out();
        u32 h = T(t, GetStreamLimits, {a, b, c, d});
        put(fmt("copier GetStreamLimits -> %08x in=%u..%u out=%u..%u", h, rd32(a), rd32(b), rd32(c), rd32(d)));
        a = dword_out();
        b = dword_out();
        h = T(t, GetStreamCount, {a, b});
        put(fmt("copier GetStreamCount -> %08x in=%u out=%u", h, rd32(a), rd32(b)));
        row("copier GetStreamIDs", T(t, GetStreamIDs, {1, dword_out(), 1, dword_out()}));
        row("copier GetStreamLimits(NULL...)", T(t, GetStreamLimits, {0, 0, 0, 0}));
        row("copier GetStreamCount(NULL, NULL)", T(t, GetStreamCount, {0, 0}));
    }
    {
        o = out_ptr();
        const u32 h = T(t, GetAttributes, {o});
        if (h == S_OK_HR) {
            dump_attrs("copier attributes", static_cast<GuestAddr>(rd_ptr(o)));
            rel(static_cast<GuestAddr>(rd_ptr(o)));
        } else {
            row("copier GetAttributes", h);
        }
        row("copier GetInputStreamAttributes", T(t, GetInputStreamAttributes, {0, out_ptr()}));
        row("copier GetOutputStreamAttributes", T(t, GetOutputStreamAttributes, {0, out_ptr()}));
    }
    row("copier DeleteInputStream(0)", T(t, DeleteInputStream, {0}));
    row("copier AddInputStreams(1)", T(t, AddInputStreams, {1, dword_out()}));
    {
        std::vector<u64> args;
        push64(args, 0);
        push64(args, 1000);
        row("copier SetOutputBounds", T(t, SetOutputBounds, args));
    }
    row("copier ProcessEvent(0, NULL)", T(t, ProcessEvent, {0, 0}));

    stream_info("copier no type", t);
    status("copier no type", t);
    current("copier no type", t);
    available("copier no type", t);
    {
        const GuestAddr s = input_sample(true);
        row("copier ProcessInput no type", T(t, ProcessInput, {0, s, 0}));
        rel(s);
    }
    process_output("copier no type", t, 200, 0);
    {
        const GuestAddr nv12 = video_type(&nv12_g, 64, 48);
        const GuestAddr rgb = video_type(&mft::MFVideoFormat_RGB32, 64, 48);
        const GuestAddr major_only = video_type(nullptr, 0, 0);
        const GuestAddr nv12_big = video_type(&nv12_g, 128, 96);
        const GuestAddr pcm = audio_type();
        const GuestAddr empty = new_type();
        row("copier SetOutputType(nv12) before input", T(t, SetOutputType, {0, nv12, 0}));
        current("copier output first", t);
        row("copier SetOutputType(NULL) clears", T(t, SetOutputType, {0, 0, 0}));
        row("copier SetInputType(empty)", T(t, SetInputType, {0, empty, 0}));
        row("copier SetInputType(major only)", T(t, SetInputType, {0, major_only, 0}));
        current("copier after major only", t);
        row("copier SetInputType(NULL)", T(t, SetInputType, {0, 0, 0}));
        row("copier SetInputType(nv12, TEST_ONLY)", T(t, SetInputType, {0, nv12, 1}));
        current("copier after test only", t);
        row("copier SetInputType(stream 1)", T(t, SetInputType, {1, nv12, 0}));
        row("copier SetInputType(nv12)", T(t, SetInputType, {0, nv12, 0}));
        current("copier after input", t);
        available("copier after input", t);
        stream_info("copier after input", t);
        status("copier after input", t);
        row("copier SetOutputType(rgb32)", T(t, SetOutputType, {0, rgb, 0}));
        row("copier SetOutputType(nv12 128x96)", T(t, SetOutputType, {0, nv12_big, 0}));
        row("copier SetOutputType(pcm)", T(t, SetOutputType, {0, pcm, 0}));
        row("copier SetOutputType(nv12, TEST_ONLY)", T(t, SetOutputType, {0, nv12, 1}));
        current("copier after output test only", t);
        row("copier SetOutputType(nv12)", T(t, SetOutputType, {0, nv12, 0}));
        current("copier after output", t);
        for (const bool out : {true, false}) {
            o = out_ptr();
            if (T(t, out ? GetOutputCurrentType : GetInputCurrentType, {0, o}) == S_OK_HR) {
                const GuestAddr c = static_cast<GuestAddr>(rd_ptr(o));
                rows(out ? "copier output current is the set object" : "copier input current is the set object",
                     c == nv12 ? "same" : "other");
                rel(c);
            }
        }
        stream_info("copier both types", t);
        status("copier both types", t);

        process_output("copier no input", t, 200, 0);
        {
            const GuestAddr s = input_sample(true);
            row("copier ProcessInput(NULL)", T(t, ProcessInput, {0, 0, 0}));
            row("copier ProcessInput(stream 1)", T(t, ProcessInput, {1, s, 0}));
            row("copier ProcessInput", T(t, ProcessInput, {0, s, 0}));
            status("copier holding input", t);
            row("copier ProcessInput again", T(t, ProcessInput, {0, s, 0}));
            {
                row("copier ProcessOutput(count 0)", T(t, ProcessOutput, {0, 0, out_buffer(0), dword_out()}));
                const GuestAddr os = new_sample();
                const GuestAddr b = buffer(200, 0, 0);
                add_buffer(os, b);
                row("copier ProcessOutput(stream id 1)", T(t, ProcessOutput, {0, 1, out_buffer(os, 1), dword_out()}));
                row("copier ProcessOutput(flags 1)", T(t, ProcessOutput, {1, 1, out_buffer(os, 0), dword_out()}));
                rel(b);
                rel(os);
            }
            status("copier after refused outputs", t);
            row("copier ProcessInput for small buffer", T(t, ProcessInput, {0, s, 0}));
            process_output("copier small buffer", t, 100, 0);
            status("copier after small buffer", t);
            process_output("copier small buffer retry", t, 200, 0);
            row("copier ProcessInput for no buffer", T(t, ProcessInput, {0, s, 0}));
            process_output("copier no buffer", t, 0, 0);
            status("copier after no buffer", t);
            process_output("copier no buffer retry", t, 200, 0);
            row("copier ProcessInput for 200 buffer", T(t, ProcessInput, {0, s, 0}));
            process_output("copier 200 buffer", t, 200, 30);
            status("copier after output", t);
            rel(s);
        }
        {
            const GuestAddr s = input_sample(false);
            row("copier ProcessInput no time", T(t, ProcessInput, {0, s, 0}));
            process_output("copier no time", t, 200, 0);
            rel(s);
        }
        {
            const GuestAddr s = new_sample();
            smp(s)->set_sample_time(77);
            row("copier ProcessInput no buffers", T(t, ProcessInput, {0, s, 0}));
            process_output("copier no buffers", t, 200, 0);
            rel(s);
        }
        {
            const GuestAddr s = input_sample(true);
            row("copier ProcessInput for two-buffer output", T(t, ProcessInput, {0, s, 0}));
            std::string text;
            (void)two_buffer_output(t, 100, 100, 0, text);
            put("copier two-buffer output " + text);
            rel(s);
        }
        {
            const GuestAddr s = input_sample(true);
            row("copier NOTIFY_BEGIN_STREAMING", T(t, ProcessMessage, {kBeginStreaming, 0}));
            row("copier NOTIFY_START_OF_STREAM", T(t, ProcessMessage, {kStartOfStream, 0}));
            row("copier ProcessInput before flush", T(t, ProcessInput, {0, s, 0}));
            row("copier COMMAND_FLUSH", T(t, ProcessMessage, {kFlush, 0}));
            status("copier after flush", t);
            process_output("copier after flush", t, 200, 0);
            row("copier ProcessInput before drain", T(t, ProcessInput, {0, s, 0}));
            row("copier COMMAND_DRAIN", T(t, ProcessMessage, {kDrain, 0}));
            status("copier draining", t);
            process_output("copier draining", t, 200, 0);
            process_output("copier drained", t, 200, 0);
            row("copier ProcessInput after drain", T(t, ProcessInput, {0, s, 0}));
            process_output("copier after drain", t, 200, 0);
            row("copier NOTIFY_END_OF_STREAM", T(t, ProcessMessage, {kEndOfStream, 0}));
            row("copier NOTIFY_END_STREAMING", T(t, ProcessMessage, {kEndStreaming, 0}));
            row("copier COMMAND_MARKER", T(t, ProcessMessage, {kMarker, 5}));
            row("copier SET_D3D_MANAGER(0)", T(t, ProcessMessage, {kSetD3D, 0}));
            row("copier DROP_SAMPLES", T(t, ProcessMessage, {kDropSamples, 0}));
            row("copier COMMAND_TICK", T(t, ProcessMessage, {kTick, 0}));
            row("copier message 0x12345", T(t, ProcessMessage, {0x12345, 0}));
            rel(s);
        }
        {
            const GuestAddr s = input_sample(true);
            row("copier ProcessInput before retype", T(t, ProcessInput, {0, s, 0}));
            row("copier SetInputType(nv12 128x96) holding", T(t, SetInputType, {0, nv12_big, 0}));
            current("copier after retype", t);
            status("copier after retype", t);
            process_output("copier after retype", t, 200, 0);
            row("copier SetInputType(pcm)", T(t, SetInputType, {0, pcm, 0}));
            current("copier pcm input", t);
            stream_info("copier pcm input", t);
            available("copier pcm input", t);
            row("copier SetOutputType(pcm)", T(t, SetOutputType, {0, pcm, 0}));
            row("copier SetInputType(NULL) with output", T(t, SetInputType, {0, 0, 0}));
            current("copier input cleared", t);
            rel(s);
        }
        for (GuestAddr c : {nv12, rgb, major_only, nv12_big, pcm, empty}) rel(c);
    }
    // No IMFShutdown: the probe prints no "copier Shutdown" row.
    rowv("copier final release", S_OK_HR, T(t, 2));

    // copier_types_more.
    {
        const GuestAddr base = video_type(&nv12_g, 64, 48);
        auto with = [&](GuestAddr c, auto&& f) {
            f(type_of(c));
            return c;
        };
        struct Case {
            const char* name;
            GuestAddr in, out;
        };
        std::vector<Case> cases;
        cases.push_back({"empty", new_type(), base});
        cases.push_back({"video major only", video_type(nullptr, 0, 0), 0});
        cases.push_back({"audio major only", with(new_type(), [&](auto t) {
                             t->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
                         }), 0});
        cases.push_back({"nv12 no size", video_type(&nv12_g, 0, 0), 0});
        cases.push_back({"nv12 64x48", base, 0});
        cases.push_back({"nv12 64x48 sample size 999", with(video_type(&nv12_g, 64, 48), [&](auto t) {
                             t->attrs.set_u32(marshaler, mfguid::MF_MT_SAMPLE_SIZE, 999);
                         }), 0});
        cases.push_back({"nv12 no size sample size 999", with(video_type(&nv12_g, 0, 0), [&](auto t) {
                             t->attrs.set_u32(marshaler, mfguid::MF_MT_SAMPLE_SIZE, 999);
                         }), 0});
        cases.push_back({"rgb32 64x48", video_type(&mft::MFVideoFormat_RGB32, 64, 48), 0});
        cases.push_back({"rgb32 64x48 stride -512", with(video_type(&mft::MFVideoFormat_RGB32, 64, 48), [&](auto t) {
                             t->attrs.set_u32(marshaler, mfguid::MF_MT_DEFAULT_STRIDE, static_cast<u32>(-512));
                         }), 0});
        cases.push_back({"yuy2 63x47", video_type(&mft::MFVideoFormat_YUY2, 63, 47), 0});
        cases.push_back({"yv12 63x47", video_type(&mft::MFVideoFormat_YV12, 63, 47), 0});
        cases.push_back({"h264 64x48", video_type(&mft::MFVideoFormat_H264, 64, 48), 0});
        cases.push_back({"pcm", audio_type(), 0});
        cases.push_back({"pcm sample size 4", with(audio_type(), [&](auto t) {
                             t->attrs.set_u32(marshaler, mfguid::MF_MT_SAMPLE_SIZE, 4);
                         }), 0});
        cases.push_back({"pcm no block align", with(audio_type(), [&](auto t) {
                             t->attrs.erase(marshaler, mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT);
                         }), 0});
        cases.push_back({"aac bare", with(new_type(), [&](auto t) {
                             t->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
                             t->attrs.set_guid(marshaler, MF_MT_SUBTYPE, mft::MFAudioFormat_AAC);
                         }), 0});
        cases.push_back({"video no subtype 64x48", with(new_type(), [&](auto t) {
                             t->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
                             t->attrs.set_u64(marshaler, MF_MT_FRAME_SIZE, (64ull << 32) | 48);
                         }), 0});
        cases.push_back({"nv12 fixed size 999", with(new_type(), [&](auto t) {
                             t->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
                             t->attrs.set_guid(marshaler, MF_MT_SUBTYPE, nv12_g);
                             t->attrs.set_u32(marshaler, mfguid::MF_MT_SAMPLE_SIZE, 999);
                             t->attrs.set_u32(marshaler, mfguid::MF_MT_FIXED_SIZE_SAMPLES, 1);
                         }), 0});
        constexpr u32 kProgressive = 2;  // MFVideoInterlace_Progressive
        cases.push_back({"out extra interlace", base, with(video_type(&nv12_g, 64, 48), [&](auto t) {
                             t->attrs.set_u32(marshaler, mfguid::MF_MT_INTERLACE_MODE, kProgressive);
                         })});
        cases.push_back({"out extra frame rate", base, with(video_type(&nv12_g, 64, 48), [&](auto t) {
                             t->attrs.set_u64(marshaler, mfguid::MF_MT_FRAME_RATE, (30ull << 32) | 1);
                         })});
        cases.push_back({"out without frame size", base, video_type(&nv12_g, 0, 0)});
        cases.push_back({"out major only", base, video_type(nullptr, 0, 0)});
        cases.push_back({"in extra out base", with(video_type(&nv12_g, 64, 48), [&](auto t) {
                             t->attrs.set_u32(marshaler, mfguid::MF_MT_INTERLACE_MODE, kProgressive);
                         }), base});
        for (const auto& c : cases) type_row(c.name, c.in, c.out);

        const GuestAddr t2 = new_copier();
        const GuestAddr same = video_type(&nv12_g, 64, 48);
        const GuestAddr big = video_type(&nv12_g, 128, 96);
        const GuestAddr s = input_sample(true);
        (void)T(t2, SetInputType, {0, base, 0});
        (void)T(t2, SetOutputType, {0, base, 0});
        o = out_ptr();
        row("copier more input avail[1]", T(t2, GetInputAvailableType, {0, 1, o}));
        rel(static_cast<GuestAddr>(rd_ptr(o)));
        std::string text;
        row("copier more ProcessInput", T(t2, ProcessInput, {0, s, 0}));
        (void)two_buffer_output(t2, 100, 100, 0, text);
        put("copier more two 100-byte buffers " + text);
        status("copier more after two buffers", t2);
        process_output("copier more after two buffers", t2, 200, 0);
        row("copier more ProcessInput 2", T(t2, ProcessInput, {0, s, 0}));
        (void)two_buffer_output(t2, 200, 100, 10, text);
        put("copier more 200+100(len 10) buffers " + text);
        {
            const GuestAddr in = input_sample(false);
            row("copier more ProcessInput no time", T(t2, ProcessInput, {0, in, 0}));
            const GuestAddr os = new_sample();
            const GuestAddr b = buffer(200, 0, 0);
            add_buffer(os, b);
            smp(os)->set_sample_time(55);
            smp(os)->set_sample_duration(44);
            const u32 h = T(t2, ProcessOutput, {0, 1, out_buffer(os), dword_out()});
            put(fmt("copier more no time into timed -> %08x time -> %08x %lld duration -> %08x %lld", h, S_OK_HR,
                    static_cast<long long>(smp(os)->sample_time().value_or(0)), S_OK_HR,
                    static_cast<long long>(smp(os)->sample_duration().value_or(0))));
            rel(b);
            rel(os);
            rel(in);
        }
        row("copier more ProcessInput before equal retype", T(t2, ProcessInput, {0, s, 0}));
        row("copier more SetInputType(equal) holding", T(t2, SetInputType, {0, same, 0}));
        current("copier more after equal retype", t2);
        status("copier more after equal retype", t2);
        row("copier more SetInputType(128x96) holding", T(t2, SetInputType, {0, big, 0}));
        current("copier more after retype", t2);
        process_output("copier more after retype", t2, 200, 0);
        process_output("copier more after retype twice", t2, 200, 0);
        row("copier more SetOutputType(128x96)", T(t2, SetOutputType, {0, big, 0}));
        status("copier more after new output", t2);
        process_output("copier more after new output", t2, 200, 0);
        row("copier more SetOutputType(NULL)", T(t2, SetOutputType, {0, 0, 0}));
        current("copier more output cleared", t2);
        status("copier more output cleared", t2);
        row("copier more ProcessInput output cleared", T(t2, ProcessInput, {0, s, 0}));
        process_output("copier more output cleared", t2, 200, 0);
        rel(s);
        rel(same);
        rel(big);
        rel(t2);
        std::set<GuestAddr> types;
        for (const auto& c : cases) {
            types.insert(c.in);
            if (c.out) types.insert(c.out);
        }
        for (GuestAddr c : types) rel(c);
    }

    // copier_rules_more.
    {
        const GuestAddr t3 = new_copier();
        const GuestAddr base = video_type(&nv12_g, 64, 48);
        const GuestAddr h264 = video_type(&mft::MFVideoFormat_H264, 64, 48);
        const GuestAddr nosize = video_type(&nv12_g, 0, 0);
        for (u32 k : {0u, 1u, 2u, 1000u}) {
            o = out_ptr();
            const u32 h = T(t3, GetInputAvailableType, {0, k, o});
            if (h == S_OK_HR) {
                dump_attrs(fmt("copier rules input avail[%u]", k), static_cast<GuestAddr>(rd_ptr(o)));
                rel(static_cast<GuestAddr>(rd_ptr(o)));
            } else {
                row(fmt("copier rules input avail[%u]", k), h);
            }
        }
        row("copier rules SetOutputType(nv12) no input", T(t3, SetOutputType, {0, base, 0}));
        GuestAddr oi = alloc(12, 8);
        fill(oi, 12, 0);
        rowv("copier rules out size no input", T(t3, GetOutputStreamInfo, {0, oi}), rd32(oi + 4));
        row("copier rules output avail[0] output only", T(t3, GetOutputAvailableType, {0, 0, out_ptr()}));
        row("copier rules SetInputType(nv12) with output", T(t3, SetInputType, {0, base, 0}));
        current("copier rules after input with output", t3);
        {
            const GuestAddr os = new_sample();
            const GuestAddr b = buffer(200, 0, 0);
            add_buffer(os, b);
            const GuestAddr ob = out_buffer(os);
            const u32 h = T(t3, ProcessOutput, {0, 1, ob, dword_out()});
            put(fmt("copier rules ProcessOutput no sample after retype -> %08x dwStatus=%s", h,
                    flag_text(ob_status(ob), kBufFlags).c_str()));
            rel(b);
            rel(os);
        }
        row("copier rules SetOutputType(nv12)", T(t3, SetOutputType, {0, base, 0}));
        row("copier rules SetInputType(nv12) again, no sample", T(t3, SetInputType, {0, base, 0}));
        current("copier rules after equal retype no sample", t3);
        {
            const GuestAddr s = input_sample(true);
            const GuestAddr os = new_sample();
            const GuestAddr b = buffer(200, 0, 0);
            add_buffer(os, b);
            row("copier rules ProcessInput after retype", T(t3, ProcessInput, {0, s, 0}));
            const GuestAddr ob = out_buffer(os);
            const u32 h = T(t3, ProcessOutput, {0, 1, ob, dword_out()});
            put(fmt("copier rules ProcessOutput sample after retype -> %08x dwStatus=%s", h,
                    flag_text(ob_status(ob), kBufFlags).c_str()));
            row("copier rules SetOutputType(nv12) after", T(t3, SetOutputType, {0, base, 0}));
            process_output("copier rules after output", t3, 200, 0);
            rel(b);
            rel(os);
            rel(s);
        }
        row("copier rules SetInputType(h264, TEST_ONLY)", T(t3, SetInputType, {0, h264, 1}));
        row("copier rules SetInputType(no size, TEST_ONLY)", T(t3, SetInputType, {0, nosize, 1}));
        current("copier rules after failed tests", t3);
        row("copier rules SetInputType(no size)", T(t3, SetInputType, {0, nosize, 0}));
        GuestAddr ii = alloc(24, 8);
        fill(ii, 24, 0);
        fill(oi, 12, 0);
        (void)T(t3, GetInputStreamInfo, {0, ii});
        (void)T(t3, GetOutputStreamInfo, {0, oi});
        put(fmt("copier rules sizes after failed retype: in=%u out=%u", rd32(ii + 12), rd32(oi + 4)));
        current("copier rules after failed retype", t3);
        row("copier rules SetOutputType(nv12, TEST_ONLY) mismatch", T(t3, SetOutputType, {0, h264, 1}));
        row("copier rules GetInputStatus(1)", T(t3, GetInputStatus, {1, dword_out()}));
        row("copier rules GetInputCurrentType(1)", T(t3, GetInputCurrentType, {1, out_ptr()}));
        row("copier rules GetOutputCurrentType(1)", T(t3, GetOutputCurrentType, {1, out_ptr()}));
        row("copier rules GetOutputAvailableType(1, 0)", T(t3, GetOutputAvailableType, {1, 0, out_ptr()}));
        row("copier rules SetOutputType(1)", T(t3, SetOutputType, {1, base, 0}));
        row("copier rules GetInputStreamInfo(NULL)", T(t3, GetInputStreamInfo, {0, 0}));
        row("copier rules GetInputCurrentType(NULL)", T(t3, GetInputCurrentType, {0, 0}));
        row("copier rules GetInputStatus(NULL)", T(t3, GetInputStatus, {0, 0}));
        row("copier rules GetInputAvailableType(NULL)", T(t3, GetInputAvailableType, {0, 0, 0}));
        for (GuestAddr c : {base, h264, nosize, t3}) rel(c);
    }
    {
        const GuestAddr t4 = new_copier();
        const GuestAddr nv12 = video_type(&nv12_g, 64, 48);
        const GuestAddr s = input_sample(true);
        (void)T(t4, SetInputType, {0, nv12, 0});
        (void)T(t4, SetOutputType, {0, nv12, 0});
        row("copier ProcessOutput(NULL sample) no input", T(t4, ProcessOutput, {0, 1, out_buffer(0), dword_out()}));
        (void)T(t4, ProcessInput, {0, s, 0});
        row("copier ProcessOutput(NULL sample) holding input", T(t4, ProcessOutput, {0, 1, out_buffer(0), dword_out()}));
        for (GuestAddr c : {s, nv12, t4}) rel(c);
    }
    // MfSampleCopierMft's documented deviation: Windows faults on a NULL pSample.
    compare("Sample copier", {{"copier ProcessOutput(NULL sample) holding input: exception c0000005",
                               "copier ProcessOutput(NULL sample) holding input -> 80004003"}});
}

TEST_P(MfM6CopierQualityTest, QualityRowsReplay) {
    row("MFCreateStandardQualityManager(NULL)", mf_create_standard_quality_manager(mgr, marshaler, 0));
    GuestAddr o = out_ptr();
    row("MFCreateStandardQualityManager", mf_create_standard_quality_manager(mgr, marshaler, o));
    const GuestAddr q = static_cast<GuestAddr>(rd_ptr(o));
    const auto Q = [&](u32 slot, std::vector<u64> a = {}) { return hr(MfIface::QualityManager, q, slot, std::move(a)); };
    for (const auto& r : rec.rows_with_prefix("quality QI ")) {
        auto [h, p] = qi(MfIface::QualityManager, q, guid_from_text(r.name.substr(std::string("quality QI ").size())));
        row(r.name, h);
        if (h == S_OK_HR) rel(p);
    }
    (void)Q(1);
    rowv("quality refcount", S_OK_HR, Q(2));
    row("quality NotifyTopology(NULL)", Q(QmTopology, {0}));
    row("quality NotifyPresentationClock(NULL)", Q(QmClock, {0}));
    row("quality NotifyProcessInput(NULL, 0, NULL)", Q(QmInput, {0, 0, 0}));
    row("quality NotifyProcessOutput(NULL, 0, NULL)", Q(QmOutput, {0, 0, 0}));
    row("quality NotifyQualityEvent(NULL, NULL)", Q(QmEvent, {0, 0}));

    auto create = [&](u32 (*f)(MfPlatManager&, Marshaler&, GuestAddr)) {
        const GuestAddr p = out_ptr();
        EXPECT_EQ(f(mgr, marshaler, p), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(p));
    };
    auto refs = [&](MfIface f, GuestAddr c) {
        (void)hr(f, c, 1);
        return hr(f, c, 2);
    };
    auto event = [&](u32 type) {
        const GuestAddr p = out_ptr();
        EXPECT_EQ(mgr.events().create_event(marshaler, type, put_guid(MfGuid{}), S_OK_HR, 0, p), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(p));
    };
    {
        const GuestAddr topo = create(mf_create_topology);
        GuestAddr p = out_ptr();
        EXPECT_EQ(mf_create_topology_node(mgr, marshaler, 2 /*MF_TOPOLOGY_TRANSFORM_NODE*/, p), S_OK_HR);
        const GuestAddr node = static_cast<GuestAddr>(rd_ptr(p));
        const GuestAddr clock = create(mf_create_presentation_clock);
        const GuestAddr s = new_sample();
        const GuestAddr ev = event(ms::kMEQualityNotify);
        row("quality NotifyTopology(empty)", Q(QmTopology, {topo}));
        const u32 before = refs(MfIface::PresentationClock, clock);
        row("quality NotifyPresentationClock(clock without source)", Q(QmClock, {clock}));
        rowt("quality holds the clock", S_OK_HR, refs(MfIface::PresentationClock, clock) > before ? "yes" : "no");
        const GuestAddr ts = create(mf_create_system_time_source);
        EXPECT_EQ(hr(MfIface::PresentationClock, clock, PcSetTimeSource, {ts}), S_OK_HR);
        row("quality NotifyPresentationClock(clock)", Q(QmClock, {clock}));
        row("quality NotifyProcessInput(node, 0, sample)", Q(QmInput, {node, 0, s}));
        row("quality NotifyProcessInput(node, 5, sample)", Q(QmInput, {node, 5, s}));
        row("quality NotifyProcessOutput(node, 0, sample)", Q(QmOutput, {node, 0, s}));
        row("quality NotifyProcessInput(node, 0, NULL)", Q(QmInput, {node, 0, 0}));
        row("quality NotifyQualityEvent(NULL, ev)", Q(QmEvent, {0, ev}));
        row("quality NotifyQualityEvent(node, ev)", Q(QmEvent, {node, ev}));
        {
            const GuestAddr other = event(ms::kMESessionStarted);
            row("quality NotifyQualityEvent(node, MESessionStarted)", Q(QmEvent, {node, other}));
            rel(other);
        }
        row("quality NotifyTopology(NULL) after a topology", Q(QmTopology, {0}));
        row("quality NotifyPresentationClock(NULL) after a clock", Q(QmClock, {0}));
        rowt("quality released the clock", S_OK_HR, refs(MfIface::PresentationClock, clock) <= before ? "yes" : "no");
        row("quality NotifyTopology(again)", Q(QmTopology, {topo}));
        row("quality NotifyPresentationClock(again)", Q(QmClock, {clock}));
        row("quality Shutdown", Q(QmShutdown));
        rowt("quality released the clock at Shutdown", S_OK_HR,
             refs(MfIface::PresentationClock, clock) <= before ? "yes" : "no");
        row("quality Shutdown twice", Q(QmShutdown));
        row("quality NotifyTopology after Shutdown", Q(QmTopology, {topo}));
        row("quality NotifyPresentationClock after Shutdown", Q(QmClock, {clock}));
        row("quality NotifyProcessInput after Shutdown", Q(QmInput, {node, 0, s}));
        row("quality NotifyProcessOutput after Shutdown", Q(QmOutput, {node, 0, s}));
        row("quality NotifyQualityEvent after Shutdown", Q(QmEvent, {node, ev}));
        row("quality NotifyTopology(NULL) after Shutdown", Q(QmTopology, {0}));
        for (GuestAddr c : {ts, ev, s, clock, node, topo}) rel(c);
    }
    rowv("quality final release", S_OK_HR, Q(2));

    // quality_running: an MFT node, a clock started, paused and stopped.
    {
        const GuestAddr q2 = create(mf_create_standard_quality_manager);
        const auto Q2 = [&](u32 slot, std::vector<u64> a = {}) {
            return hr(MfIface::QualityManager, q2, slot, std::move(a));
        };
        const GuestAddr topo = create(mf_create_topology);
        GuestAddr p = out_ptr();
        EXPECT_EQ(mf_create_topology_node(mgr, marshaler, 2, p), S_OK_HR);
        const GuestAddr n = static_cast<GuestAddr>(rd_ptr(p));
        p = out_ptr();
        EXPECT_EQ(mf_create_topology_node(mgr, marshaler, 2, p), S_OK_HR);
        const GuestAddr stranger = static_cast<GuestAddr>(rd_ptr(p));
        const GuestAddr mft = new_copier();  // an MFT on the node (the probe's colour converter)
        EXPECT_EQ(hr(MfIface::TopologyNode, n, 33 /*SetObject*/, {mft}), S_OK_HR);
        EXPECT_EQ(hr(MfIface::Topology, topo, 34 /*AddNode*/, {n}), S_OK_HR);
        const GuestAddr clock = create(mf_create_presentation_clock);
        const GuestAddr ts = create(mf_create_system_time_source);
        EXPECT_EQ(hr(MfIface::PresentationClock, clock, PcSetTimeSource, {ts}), S_OK_HR);
        const GuestAddr s = new_sample();
        smp(s)->set_sample_time(0);
        const GuestAddr ev = event(ms::kMEQualityNotify);
        row("quality run NotifyTopology(mft node)", Q2(QmTopology, {topo}));
        row("quality run NotifyProcessInput no clock", Q2(QmInput, {n, 0, s}));
        row("quality run NotifyPresentationClock", Q2(QmClock, {clock}));
        row("quality run NotifyProcessInput stopped", Q2(QmInput, {n, 0, s}));
        std::vector<u64> start;
        push64(start, 0);
        row("quality run clock Start", hr(MfIface::PresentationClock, clock, PcStart, start));
        row("quality run NotifyProcessInput running", Q2(QmInput, {n, 0, s}));
        row("quality run NotifyProcessOutput running", Q2(QmOutput, {n, 0, s}));
        row("quality run NotifyProcessInput(stranger) running", Q2(QmInput, {stranger, 0, s}));
        row("quality run NotifyQualityEvent(mft) running", Q2(QmEvent, {mft, ev}));
        row("quality run NotifyQualityEvent(NULL, ev) running", Q2(QmEvent, {0, ev}));
        row("quality run clock Pause", hr(MfIface::PresentationClock, clock, PcPause));
        row("quality run NotifyProcessInput paused", Q2(QmInput, {n, 0, s}));
        row("quality run clock Stop", hr(MfIface::PresentationClock, clock, PcStop));
        row("quality run NotifyProcessInput stopped again", Q2(QmInput, {n, 0, s}));
        auto [qh, cs] = qi(MfIface::QualityManager, q2, ms::IID_IMFClockStateSink);
        ASSERT_EQ(qh, S_OK_HR);
        std::vector<u64> a2;
        push64(a2, 1);
        std::vector<u64> a3 = a2;
        push64(a3, 0);
        row("quality run OnClockStart direct", hr(MfIface::ClockStateSink, cs, CsStart, a3));
        row("quality run NotifyProcessInput after direct start", Q2(QmInput, {n, 0, s}));
        row("quality run OnClockStop direct", hr(MfIface::ClockStateSink, cs, CsStop, a2));
        row("quality run OnClockPause direct", hr(MfIface::ClockStateSink, cs, CsPause, a2));
        row("quality run OnClockRestart direct", hr(MfIface::ClockStateSink, cs, CsRestart, a2));
        std::vector<u64> a4 = a2;
        a4.push_back(0x40000000u);  // 2.0f
        row("quality run OnClockSetRate direct", hr(MfIface::ClockStateSink, cs, CsSetRate, a4));
        rel(cs);
        row("quality run Shutdown", Q2(QmShutdown));
        auto [qh2, cs2] = qi(MfIface::QualityManager, q2, ms::IID_IMFClockStateSink);
        ASSERT_EQ(qh2, S_OK_HR);
        row("quality run OnClockStart after Shutdown", hr(MfIface::ClockStateSink, cs2, CsStart, a3));
        rel(cs2);
        for (GuestAddr c : {ev, s, ts, clock, mft, stranger, n, topo}) rel(c);
        rowv("quality run final release", S_OK_HR, Q2(2));
    }
    compare("Quality");
}

// Guest-implemented samples on both sides: the copier reaches them only
// through their IMFSample vtables (GetBufferCount / GetBufferByIndex, the
// time getters and setters, CopyAllItems), balances every reference it
// takes, and writes the input's bytes into the output's first buffer.
TEST_P(MfM6CopierQualityTest, GuestSamplesThroughTheirVtables) {
    // IMFSample slots (mfobjects.h): IMFAttributes 3..32 (CopyAllItems 32).
    enum : u32 { CopyAllItems = 32, GetSampleFlags, SetSampleFlags, GetSampleTime, SetSampleTime, GetSampleDuration,
                 SetSampleDuration, GetBufferCount, GetBufferByIndex };
    const GuestAddr in_buf = buffer(64, 40, 9);
    const GuestAddr out_buf = buffer(128, 0, 0);
    const GuestAddr in = make_fake({ms::IID_IMFSample, ms::IID_IMFAttributes});
    const GuestAddr out = make_fake({ms::IID_IMFSample, ms::IID_IMFAttributes});
    auto one_buffer = [this](GuestAddr cell) {
        return [this, cell](Marshaler& m, const u64* a, usize) -> u32 {
            EXPECT_EQ(a[1], 0u);
            (void)mgr.table().add_ref(cell);
            return m.write_ptr(static_cast<GuestAddr>(a[2]), cell).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
    };
    auto count1 = [](Marshaler& m, const u64* a, usize) -> u32 {
        return m.write_u32(static_cast<GuestAddr>(a[1]), 1).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    GuestAddr copied_to = 0;
    i64 set_time = -1;
    u32 set_flags = kSentinel;
    bool set_duration = false;
    {
        FakeGuestObject& f = fake(in);
        f.slots[GetBufferCount] = count1;
        f.slots[GetBufferByIndex] = one_buffer(in_buf);
        f.slots[GetSampleTime] = [](Marshaler& m, const u64* a, usize) -> u32 {
            return m.write_u64(static_cast<GuestAddr>(a[1]), 1000).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[GetSampleDuration] = [](Marshaler&, const u64*, usize) -> u32 { return 0xC00D36C9u; };
        f.slots[GetSampleFlags] = [](Marshaler& m, const u64* a, usize) -> u32 {
            return m.write_u32(static_cast<GuestAddr>(a[1]), 0).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[CopyAllItems] = [&copied_to](Marshaler&, const u64* a, usize) -> u32 {
            copied_to = static_cast<GuestAddr>(a[1]);
            return S_OK_HR;
        };
    }
    {
        FakeGuestObject& f = fake(out);
        f.slots[GetBufferCount] = count1;
        f.slots[GetBufferByIndex] = one_buffer(out_buf);
        const bool x64 = is64;
        f.slots[SetSampleTime] = [&set_time, x64](Marshaler&, const u64* a, usize) -> u32 {
            set_time = x64 ? static_cast<i64>(a[1]) : static_cast<i64>((a[1] & 0xFFFFFFFFu) | (a[2] << 32));
            return S_OK_HR;
        };
        f.slots[SetSampleDuration] = [&set_duration](Marshaler&, const u64*, usize) -> u32 {
            set_duration = true;
            return S_OK_HR;
        };
        f.slots[SetSampleFlags] = [&set_flags](Marshaler&, const u64* a, usize) -> u32 {
            set_flags = static_cast<u32>(a[1]);
            return S_OK_HR;
        };
    }
    const GuestAddr t = new_copier();
    const GuestAddr nv12 = video_type(&mft::MFVideoFormat_NV12, 64, 48);
    ASSERT_EQ(T(t, SetInputType, {0, nv12, 0}), S_OK_HR);
    ASSERT_EQ(T(t, SetOutputType, {0, nv12, 0}), S_OK_HR);
    ASSERT_EQ(T(t, ProcessInput, {0, in, 0}), S_OK_HR);
    EXPECT_EQ(fake(in).refs, 2u);  // the copier holds the input
    const GuestAddr st = dword_out();
    ASSERT_EQ(T(t, ProcessOutput, {0, 1, out_buffer(out), st}), S_OK_HR);
    EXPECT_EQ(rd32(st), kSentinel);  // pdwStatus is never written
    EXPECT_EQ(fake(in).refs, 1u);    // released once copied
    EXPECT_EQ(fake(out).refs, 1u);
    EXPECT_EQ(set_time, 1000);
    EXPECT_FALSE(set_duration);  // the input has none
    EXPECT_EQ(set_flags, 0u);
    EXPECT_EQ(copied_to, out);
    auto ob = buf(out_buf);
    EXPECT_EQ(ob->current_length(), 40u);
    GuestAddr data = 0;
    ASSERT_EQ(ob->lock(marshaler, data), S_OK_HR);
    const auto bytes = read_bytes(data, 40);
    (void)ob->unlock(marshaler);
    for (u32 i = 0; i < 40; ++i) EXPECT_EQ(bytes[i], static_cast<u8>(9 + i)) << i;
    // Every buffer reference GetBufferByIndex handed out came back.
    (void)mgr.table().add_ref(in_buf);
    EXPECT_EQ(mgr.table().release(marshaler, in_buf), 1u);
    (void)mgr.table().add_ref(out_buf);
    EXPECT_EQ(mgr.table().release(marshaler, out_buf), 1u);
    for (GuestAddr c : {nv12, t, in_buf, out_buf}) rel(c);
}

INSTANTIATE_TEST_SUITE_P(Abi, MfM6CopierQualityTest, ::testing::Values(true, false),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
